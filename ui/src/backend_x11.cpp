#include "backend.hpp"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>

#ifdef None
#undef None
#endif
#ifdef CursorShape
#undef CursorShape
#endif

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <mutex>
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace rc {

namespace {

int64_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

unsigned int to_x11_cursor_glyph(CursorShape s) {
    switch (s) {
        case CursorShape::Default:  return XC_left_ptr;
        case CursorShape::Pointer:  return XC_hand2;
        case CursorShape::Text:     return XC_xterm;
        case CursorShape::Grab:     return XC_hand1;
        case CursorShape::Grabbing: return XC_fleur;
        case CursorShape::ResizeN:  return XC_top_side;
        case CursorShape::ResizeS:  return XC_bottom_side;
        case CursorShape::ResizeE:  return XC_right_side;
        case CursorShape::ResizeW:  return XC_left_side;
        case CursorShape::ResizeNE: return XC_top_right_corner;
        case CursorShape::ResizeNW: return XC_top_left_corner;
        case CursorShape::ResizeSE: return XC_bottom_right_corner;
        case CursorShape::ResizeSW: return XC_bottom_left_corner;
    }
    return XC_left_ptr;
}

long to_net_wm_moveresize_dir(ResizeEdge e) {
    switch (e) {
        case ResizeEdge::TopLeft:     return 0;
        case ResizeEdge::Top:         return 1;
        case ResizeEdge::TopRight:    return 2;
        case ResizeEdge::Right:       return 3;
        case ResizeEdge::BottomRight: return 4;
        case ResizeEdge::Bottom:      return 5;
        case ResizeEdge::BottomLeft:  return 6;
        case ResizeEdge::Left:        return 7;
        case ResizeEdge::None:        return -1;
    }
    return -1;
}

double detect_x11_scale(Display* dpy) {
    const char* rms = XResourceManagerString(dpy);
    if (!rms) return 1.0;
    const char* p = std::strstr(rms, "Xft.dpi:");
    if (!p) return 1.0;
    p += 8;
    while (*p == ' ' || *p == '\t') ++p;
    double dpi = std::strtod(p, nullptr);
    if (dpi >= 96.0 && dpi <= 384.0) {
        return std::round((dpi / 96.0) * 4.0) / 4.0;
    }
    return 1.0;
}

class X11Backend final : public WindowBackend {
public:
    explicit X11Backend(const WindowConfig& cfg)
        : cfg_(cfg),
          logical_w_(std::max(1, cfg.width)),
          logical_h_(std::max(1, cfg.height)),
          min_w_(std::max(1, cfg.min_width)),
          min_h_(std::max(1, cfg.min_height)) {}

    ~X11Backend() override { cleanup(); }

    bool init() {
        wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wakeup_fd_ < 0) return false;

        dpy_ = XOpenDisplay(nullptr);
        if (!dpy_) return false;

        screen_ = DefaultScreen(dpy_);
        root_ = RootWindow(dpy_, screen_);
        scale_ = detect_x11_scale(dpy_);

        XVisualInfo vinfo{};
        if (XMatchVisualInfo(dpy_, screen_, 32, TrueColor, &vinfo)) {
            visual_ = vinfo.visual;
            depth_ = vinfo.depth;
            colormap_ = XCreateColormap(dpy_, root_, visual_, AllocNone);
            has_argb_ = true;
        } else {
            visual_ = DefaultVisual(dpy_, screen_);
            depth_ = DefaultDepth(dpy_, screen_);
            colormap_ = DefaultColormap(dpy_, screen_);
            has_argb_ = false;
        }

        int pw = std::max(1, static_cast<int>(std::ceil(logical_w_ * scale_)));
        int ph = std::max(1, static_cast<int>(std::ceil(logical_h_ * scale_)));
        phys_w_ = pw;
        phys_h_ = ph;

        XSetWindowAttributes swa{};
        swa.colormap = colormap_;
        swa.border_pixel = 0;
        swa.background_pixel = 0;
        swa.event_mask = ExposureMask | StructureNotifyMask |
                         KeyPressMask | KeyReleaseMask |
                         ButtonPressMask | ButtonReleaseMask |
                         PointerMotionMask | LeaveWindowMask |
                         FocusChangeMask;

        win_ = XCreateWindow(
            dpy_, root_, 0, 0,
            static_cast<unsigned int>(pw), static_cast<unsigned int>(ph),
            0, depth_, InputOutput, visual_,
            CWColormap | CWBorderPixel | CWBackPixel | CWEventMask, &swa);
        if (!win_) return false;

        atom_wm_delete_      = XInternAtom(dpy_, "WM_DELETE_WINDOW", False);
        atom_motif_hints_    = XInternAtom(dpy_, "_MOTIF_WM_HINTS", False);
        atom_net_moveresize_ = XInternAtom(dpy_, "_NET_WM_MOVERESIZE", False);
        atom_net_active_     = XInternAtom(dpy_, "_NET_ACTIVE_WINDOW", False);
        atom_net_wm_name_    = XInternAtom(dpy_, "_NET_WM_NAME", False);
        atom_utf8_           = XInternAtom(dpy_, "UTF8_STRING", False);
        atom_clipboard_      = XInternAtom(dpy_, "CLIPBOARD", False);
        atom_targets_        = XInternAtom(dpy_, "TARGETS", False);
        atom_revo_clip_      = XInternAtom(dpy_, "REVO_CTRL_CLIPBOARD", False);

        XSetWMProtocols(dpy_, win_, &atom_wm_delete_, 1);

        // WM_CLASS matches StartupWMClass=app.revo.ctrl
        XClassHint* ch = XAllocClassHint();
        if (ch) {
            std::string inst = "revo-ctrl";
            std::string cls = cfg_.app_id;
            ch->res_name = inst.data();
            ch->res_class = cls.data();
            XSetClassHint(dpy_, win_, ch);
            XFree(ch);
        }

        // Borderless CSD via _MOTIF_WM_HINTS (decorations = 0).
        struct MotifWmHints {
            unsigned long flags;
            unsigned long functions;
            unsigned long decorations;
            long input_mode;
            unsigned long status;
        };
        MotifWmHints hints{2, 0, 0, 0, 0};
        XChangeProperty(dpy_, win_, atom_motif_hints_, atom_motif_hints_, 32,
                        PropModeReplace, reinterpret_cast<const unsigned char*>(&hints), 5);

        set_title(cfg_.title);
        update_min_size_hints();

        xim_ = XOpenIM(dpy_, nullptr, nullptr, nullptr);
        if (xim_) {
            xic_ = XCreateIC(xim_,
                             XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                             XNClientWindow, win_,
                             XNFocusWindow, win_,
                             nullptr);
        }

        win_surf_ = cairo_xlib_surface_create(dpy_, win_, visual_, pw, ph);

        XMapWindow(dpy_, win_);
        XFlush(dpy_);

        needs_redraw_ = true;
        return true;
    }

    void set_callbacks(WindowCallbacks cbs) override { callbacks_ = std::move(cbs); }
    WindowCallbacks& callbacks() override { return callbacks_; }

    int width() const override { return logical_w_; }
    int height() const override { return logical_h_; }
    double scale() const override { return scale_; }
    const char* backend_name() const override { return "x11"; }

    void resize(int w, int h) override {
        w = std::max(w, min_w_);
        h = std::max(h, min_h_);
        logical_w_ = w;
        logical_h_ = h;
        int pw = std::max(1, static_cast<int>(std::ceil(logical_w_ * scale_)));
        int ph = std::max(1, static_cast<int>(std::ceil(logical_h_ * scale_)));
        XResizeWindow(dpy_, win_, static_cast<unsigned int>(pw), static_cast<unsigned int>(ph));
        XFlush(dpy_);
        needs_redraw_ = true;
        if (callbacks_.on_resize) {
            callbacks_.on_resize(logical_w_, logical_h_, scale_);
        }
    }

    void set_min_size(int w, int h) override {
        min_w_ = std::max(1, w);
        min_h_ = std::max(1, h);
        update_min_size_hints();
        XFlush(dpy_);
    }

    void set_title(const std::string& title) override {
        XStoreName(dpy_, win_, title.c_str());
        XChangeProperty(dpy_, win_, atom_net_wm_name_, atom_utf8_, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char*>(title.c_str()),
                        static_cast<int>(title.size()));
        XFlush(dpy_);
    }

    void set_cursor(CursorShape shape) override {
        if (shape == cur_cursor_) return;
        cur_cursor_ = shape;
        size_t idx = static_cast<size_t>(shape);
        if (idx >= cursors_.size()) cursors_.resize(idx + 1, 0);
        if (cursors_[idx] == 0) {
            cursors_[idx] = XCreateFontCursor(dpy_, to_x11_cursor_glyph(shape));
        }
        XDefineCursor(dpy_, win_, cursors_[idx]);
        XFlush(dpy_);
    }

    void start_move() override {
        send_wm_moveresize(8); // _NET_WM_MOVERESIZE_MOVE
    }

    void start_resize(ResizeEdge edge) override {
        long dir = to_net_wm_moveresize_dir(edge);
        if (dir >= 0) send_wm_moveresize(dir);
    }

    void minimize() override {
        XIconifyWindow(dpy_, win_, screen_);
        XFlush(dpy_);
    }

    void raise() override {
        XMapRaised(dpy_, win_);
        XEvent ev{};
        ev.xclient.type = ClientMessage;
        ev.xclient.window = win_;
        ev.xclient.message_type = atom_net_active_;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = 1; // application
        ev.xclient.data.l[1] = CurrentTime;
        ev.xclient.data.l[2] = 0;
        XSendEvent(dpy_, root_, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
        XFlush(dpy_);
    }

    void request_redraw() override {
        needs_redraw_ = true;
    }

    void request_quit() override {
        running_ = false;
    }

    void watch_fd(int fd, std::function<void()> on_readable) override {
        if (fd < 0) return;
        for (auto& w : watched_fds_) {
            if (w.fd == fd) {
                w.cb = std::move(on_readable);
                return;
            }
        }
        watched_fds_.push_back({fd, std::move(on_readable)});
    }

    void unwatch_fd(int fd) override {
        watched_fds_.erase(
            std::remove_if(watched_fds_.begin(), watched_fds_.end(),
                           [fd](const WatchedFd& w) { return w.fd == fd; }),
            watched_fds_.end());
    }

    uint64_t add_timer(int ms, bool repeating, std::function<void()> cb) override {
        uint64_t id = next_timer_id_++;
        int interval = std::max(1, ms);
        timers_.push_back({id, now_ms() + interval, interval, repeating, std::move(cb)});
        return id;
    }

    void cancel_timer(uint64_t id) override {
        if (id == 0) return;
        timers_.erase(
            std::remove_if(timers_.begin(), timers_.end(),
                           [id](const Timer& t) { return t.id == id; }),
            timers_.end());
    }

    void post_wakeup(std::function<void()> fn) override {
        if (!fn) return;
        {
            std::lock_guard<std::mutex> lock(wakeup_mu_);
            wakeup_queue_.push_back(std::move(fn));
        }
        if (wakeup_fd_ >= 0) {
            uint64_t one = 1;
            ssize_t r = ::write(wakeup_fd_, &one, sizeof(one));
            (void)r;
        }
    }

    std::string get_clipboard_text() override {
        if (XGetSelectionOwner(dpy_, atom_clipboard_) == win_) {
            return local_clipboard_;
        }
        XConvertSelection(dpy_, atom_clipboard_, atom_utf8_, atom_revo_clip_, win_, CurrentTime);
        XFlush(dpy_);

        int xfd = ConnectionNumber(dpy_);
        int64_t deadline = now_ms() + 200;
        while (now_ms() < deadline) {
            while (XPending(dpy_) > 0) {
                XEvent ev;
                XNextEvent(dpy_, &ev);
                if (ev.type == SelectionNotify) {
                    if (ev.xselection.property == 0) return "";
                    Atom actual_type = 0;
                    int actual_fmt = 0;
                    unsigned long nitems = 0, bytes_after = 0;
                    unsigned char* prop = nullptr;
                    std::string out;
                    if (XGetWindowProperty(dpy_, win_, atom_revo_clip_, 0, 65536, True,
                                           AnyPropertyType, &actual_type, &actual_fmt,
                                           &nitems, &bytes_after, &prop) == Success && prop) {
                        if (actual_fmt == 8) {
                            out.assign(reinterpret_cast<char*>(prop), nitems);
                        }
                        XFree(prop);
                    }
                    return out;
                }
                handle_event(ev);
            }
            int rem = static_cast<int>(deadline - now_ms());
            if (rem <= 0) break;
            pollfd pfd{xfd, POLLIN, 0};
            if (::poll(&pfd, 1, rem) <= 0) break;
        }
        return "";
    }

    void set_clipboard_text(const std::string& text) override {
        local_clipboard_ = text;
        XSetSelectionOwner(dpy_, atom_clipboard_, win_, CurrentTime);
        XFlush(dpy_);
    }

    int run() override {
        running_ = true;
        int xfd = ConnectionNumber(dpy_);

        if (callbacks_.on_resize) {
            callbacks_.on_resize(logical_w_, logical_h_, scale_);
        }

        while (running_) {
            drain_wakeups();
            fire_timers();
            if (!running_) break;

            while (XPending(dpy_) > 0 && running_) {
                XEvent ev;
                XNextEvent(dpy_, &ev);
                handle_event(ev);
            }
            if (!running_) break;

            if (needs_redraw_) {
                render_frame();
            }
            XFlush(dpy_);

            std::vector<pollfd> pfds;
            pfds.reserve(2 + watched_fds_.size());
            pfds.push_back({xfd, POLLIN, 0});
            pfds.push_back({wakeup_fd_, POLLIN, 0});
            std::vector<int> snap_fds;
            snap_fds.reserve(watched_fds_.size());
            for (const auto& w : watched_fds_) {
                pfds.push_back({w.fd, POLLIN, 0});
                snap_fds.push_back(w.fd);
            }

            int timeout = compute_poll_timeout();
            int pr = ::poll(pfds.data(), pfds.size(), timeout);
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }

            if (pfds[0].revents & (POLLERR | POLLHUP)) {
                break;
            }

            if (pfds[1].revents & POLLIN) {
                uint64_t val = 0;
                ssize_t r = ::read(wakeup_fd_, &val, sizeof(val));
                (void)r;
                drain_wakeups();
            }

            for (size_t i = 0; i < snap_fds.size(); ++i) {
                if (pfds[2 + i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    int target_fd = snap_fds[i];
                    std::function<void()> cb;
                    for (const auto& w : watched_fds_) {
                        if (w.fd == target_fd) {
                            cb = w.cb;
                            break;
                        }
                    }
                    if (cb) cb();
                }
            }
        }
        return 0;
    }

private:
    struct WatchedFd {
        int fd;
        std::function<void()> cb;
    };

    struct Timer {
        uint64_t id;
        int64_t next_ms;
        int interval_ms;
        bool repeating;
        std::function<void()> cb;
    };

    void cleanup() {
        if (img_surf_) { cairo_surface_destroy(img_surf_); img_surf_ = nullptr; }
        if (win_surf_) { cairo_surface_destroy(win_surf_); win_surf_ = nullptr; }
        if (dpy_) {
            for (Cursor c : cursors_) {
                if (c != 0) XFreeCursor(dpy_, c);
            }
            cursors_.clear();
            if (xic_) { XDestroyIC(xic_); xic_ = nullptr; }
            if (xim_) { XCloseIM(xim_); xim_ = nullptr; }
            if (win_) { XDestroyWindow(dpy_, win_); win_ = 0; }
            if (has_argb_ && colormap_) { XFreeColormap(dpy_, colormap_); colormap_ = 0; }
            XCloseDisplay(dpy_);
            dpy_ = nullptr;
        }
        if (wakeup_fd_ >= 0) { ::close(wakeup_fd_); wakeup_fd_ = -1; }
    }

    void update_min_size_hints() {
        XSizeHints* sh = XAllocSizeHints();
        if (!sh) return;
        sh->flags = PMinSize;
        sh->min_width = std::max(1, static_cast<int>(std::ceil(min_w_ * scale_)));
        sh->min_height = std::max(1, static_cast<int>(std::ceil(min_h_ * scale_)));
        XSetWMNormalHints(dpy_, win_, sh);
        XFree(sh);
    }

    void send_wm_moveresize(long direction) {
        XUngrabPointer(dpy_, CurrentTime);
        XEvent ev{};
        ev.xclient.type = ClientMessage;
        ev.xclient.window = win_;
        ev.xclient.message_type = atom_net_moveresize_;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = last_root_x_;
        ev.xclient.data.l[1] = last_root_y_;
        ev.xclient.data.l[2] = direction;
        ev.xclient.data.l[3] = Button1;
        ev.xclient.data.l[4] = 1;
        XSendEvent(dpy_, root_, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
        XFlush(dpy_);
    }

    void render_frame() {
        if (!win_surf_) return;
        if (!img_surf_ || img_w_ != phys_w_ || img_h_ != phys_h_) {
            if (img_surf_) {
                cairo_surface_destroy(img_surf_);
                img_surf_ = nullptr;
                ::malloc_trim(0);
            }
            img_surf_ = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, phys_w_, phys_h_);
            img_w_ = phys_w_;
            img_h_ = phys_h_;
        }

        cairo_t* cr = cairo_create(img_surf_);
        cairo_save(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(cr);
        cairo_restore(cr);

        cairo_scale(cr, scale_, scale_);
        if (callbacks_.on_draw) {
            callbacks_.on_draw(cr, logical_w_, logical_h_, scale_);
        }
        cairo_destroy(cr);

        blit_to_window();
        needs_redraw_ = false;
    }

    void blit_to_window() {
        if (!win_surf_ || !img_surf_) return;
        cairo_t* wcr = cairo_create(win_surf_);
        cairo_set_operator(wcr, CAIRO_OPERATOR_SOURCE);
        cairo_set_source_surface(wcr, img_surf_, 0, 0);
        cairo_paint(wcr);
        cairo_destroy(wcr);
        cairo_surface_flush(win_surf_);
    }

    void handle_event(XEvent& ev) {
        switch (ev.type) {
            case Expose:
                if (ev.xexpose.count == 0) {
                    if (img_surf_ && !needs_redraw_) {
                        blit_to_window();
                    } else {
                        needs_redraw_ = true;
                    }
                }
                break;

            case ConfigureNotify: {
                int nw = std::max(1, ev.xconfigure.width);
                int nh = std::max(1, ev.xconfigure.height);
                if (nw != phys_w_ || nh != phys_h_) {
                    phys_w_ = nw;
                    phys_h_ = nh;
                    logical_w_ = std::max(1, static_cast<int>(std::lround(nw / scale_)));
                    logical_h_ = std::max(1, static_cast<int>(std::lround(nh / scale_)));
                    if (win_surf_) {
                        cairo_xlib_surface_set_size(win_surf_, phys_w_, phys_h_);
                    }
                    needs_redraw_ = true;
                    if (callbacks_.on_resize) {
                        callbacks_.on_resize(logical_w_, logical_h_, scale_);
                    }
                }
                break;
            }

            case MotionNotify:
                last_root_x_ = ev.xmotion.x_root;
                last_root_y_ = ev.xmotion.y_root;
                if (callbacks_.on_pointer_move) {
                    callbacks_.on_pointer_move(ev.xmotion.x / scale_, ev.xmotion.y / scale_);
                }
                break;

            case LeaveNotify:
                if (callbacks_.on_pointer_leave) {
                    callbacks_.on_pointer_leave();
                }
                break;

            case ButtonPress:
            case ButtonRelease: {
                bool pressed = (ev.type == ButtonPress);
                double lx = ev.xbutton.x / scale_;
                double ly = ev.xbutton.y / scale_;
                last_root_x_ = ev.xbutton.x_root;
                last_root_y_ = ev.xbutton.y_root;

                if (pressed && (ev.xbutton.button == Button4 || ev.xbutton.button == Button5 ||
                                ev.xbutton.button == 6 || ev.xbutton.button == 7)) {
                    double dx = 0.0, dy = 0.0;
                    if (ev.xbutton.button == Button4) dy = -30.0;
                    else if (ev.xbutton.button == Button5) dy = 30.0;
                    else if (ev.xbutton.button == 6) dx = -30.0;
                    else if (ev.xbutton.button == 7) dx = 30.0;
                    if (callbacks_.on_scroll) callbacks_.on_scroll(lx, ly, dx, dy);
                    break;
                }

                int btn = 0;
                if (ev.xbutton.button == Button1) btn = MouseLeft;
                else if (ev.xbutton.button == Button2) btn = MouseMiddle;
                else if (ev.xbutton.button == Button3) btn = MouseRight;
                else break;

                if (callbacks_.on_pointer_button) {
                    callbacks_.on_pointer_button(lx, ly, btn, pressed, ++serial_);
                }
                break;
            }

            case KeyPress:
            case KeyRelease: {
                bool pressed = (ev.type == KeyPress);
                uint32_t mods = ModNone;
                if (ev.xkey.state & ShiftMask)   mods |= ModShift;
                if (ev.xkey.state & ControlMask) mods |= ModCtrl;
                if (ev.xkey.state & Mod1Mask)    mods |= ModAlt;
                if (ev.xkey.state & Mod4Mask)    mods |= ModSuper;

                KeySym sym = NoSymbol;
                std::string utf8;
                if (pressed) {
                    char buf[64];
                    int len = 0;
                    if (xic_) {
                        Status status = 0;
                        len = Xutf8LookupString(xic_, &ev.xkey, buf, static_cast<int>(sizeof(buf)), &sym, &status);
                        if (status != XLookupChars && status != XLookupBoth) len = 0;
                        if (status != XLookupKeySym && status != XLookupBoth) {
                            sym = XLookupKeysym(&ev.xkey, 0);
                        }
                    } else {
                        len = XLookupString(&ev.xkey, buf, static_cast<int>(sizeof(buf)), &sym, nullptr);
                    }
                    if (len > 0 && !(mods & (ModCtrl | ModAlt | ModSuper))) {
                        if (!(len == 1 && (static_cast<unsigned char>(buf[0]) < 0x20 || buf[0] == 0x7f))) {
                            utf8.assign(buf, static_cast<size_t>(len));
                        }
                    }
                } else {
                    sym = XLookupKeysym(&ev.xkey, 0);
                }
                if (sym == NoSymbol) sym = XLookupKeysym(&ev.xkey, 0);
                if (callbacks_.on_key) {
                    callbacks_.on_key(static_cast<uint32_t>(sym), mods, utf8, pressed);
                }
                break;
            }

            case FocusIn:
                if (xic_) XSetICFocus(xic_);
                if (callbacks_.on_focus) callbacks_.on_focus(true);
                break;

            case FocusOut:
                if (xic_) XUnsetICFocus(xic_);
                if (callbacks_.on_focus) callbacks_.on_focus(false);
                break;

            case ClientMessage:
                if (static_cast<Atom>(ev.xclient.data.l[0]) == atom_wm_delete_) {
                    if (callbacks_.on_close) {
                        callbacks_.on_close();
                    } else {
                        running_ = false;
                    }
                }
                break;

            case SelectionRequest:
                handle_selection_request(ev.xselectionrequest);
                break;

            default:
                break;
        }
    }

    void handle_selection_request(const XSelectionRequestEvent& req) {
        XEvent resp{};
        resp.xselection.type = SelectionNotify;
        resp.xselection.display = req.display;
        resp.xselection.requestor = req.requestor;
        resp.xselection.selection = req.selection;
        resp.xselection.target = req.target;
        resp.xselection.time = req.time;
        resp.xselection.property = 0;

        if (req.selection == atom_clipboard_) {
            Atom prop = req.property ? req.property : req.target;
            if (req.target == atom_targets_) {
                Atom targets[3] = {atom_targets_, atom_utf8_, XA_STRING};
                XChangeProperty(dpy_, req.requestor, prop, XA_ATOM, 32, PropModeReplace,
                                reinterpret_cast<const unsigned char*>(targets), 3);
                resp.xselection.property = prop;
            } else if (req.target == atom_utf8_ || req.target == XA_STRING) {
                XChangeProperty(dpy_, req.requestor, prop, req.target, 8, PropModeReplace,
                                reinterpret_cast<const unsigned char*>(local_clipboard_.data()),
                                static_cast<int>(local_clipboard_.size()));
                resp.xselection.property = prop;
            }
        }
        XSendEvent(dpy_, req.requestor, False, 0, &resp);
        XFlush(dpy_);
    }

    void drain_wakeups() {
        std::vector<std::function<void()>> batch;
        {
            std::lock_guard<std::mutex> lock(wakeup_mu_);
            batch.swap(wakeup_queue_);
        }
        for (auto& fn : batch) {
            if (fn) fn();
        }
    }

    void fire_timers() {
        int64_t now = now_ms();
        std::vector<std::pair<uint64_t, std::function<void()>>> due;
        for (auto it = timers_.begin(); it != timers_.end();) {
            if (it->next_ms <= now) {
                due.push_back({it->id, it->cb});
                if (it->repeating) {
                    it->next_ms = now + it->interval_ms;
                    ++it;
                } else {
                    it = timers_.erase(it);
                }
            } else {
                ++it;
            }
        }
        for (auto& [_, cb] : due) {
            if (cb) cb();
        }
    }

    int compute_poll_timeout() const {
        if (needs_redraw_) return 0;
        if (timers_.empty()) return -1;
        int64_t now = now_ms();
        int64_t min_wait = 60000;
        for (const auto& t : timers_) {
            int64_t d = t.next_ms - now;
            if (d <= 0) return 0;
            if (d < min_wait) min_wait = d;
        }
        return static_cast<int>(min_wait);
    }

    WindowConfig cfg_;
    WindowCallbacks callbacks_;
    int logical_w_ = 460;
    int logical_h_ = 740;
    int min_w_ = 360;
    int min_h_ = 480;
    int phys_w_ = 460;
    int phys_h_ = 740;
    double scale_ = 1.0;
    bool running_ = false;
    bool needs_redraw_ = false;

    Display* dpy_ = nullptr;
    int screen_ = 0;
    Window root_ = 0;
    Window win_ = 0;
    Visual* visual_ = nullptr;
    int depth_ = 24;
    Colormap colormap_ = 0;
    bool has_argb_ = false;
    XIM xim_ = nullptr;
    XIC xic_ = nullptr;

    Atom atom_wm_delete_ = 0;
    Atom atom_motif_hints_ = 0;
    Atom atom_net_moveresize_ = 0;
    Atom atom_net_active_ = 0;
    Atom atom_net_wm_name_ = 0;
    Atom atom_utf8_ = 0;
    Atom atom_clipboard_ = 0;
    Atom atom_targets_ = 0;
    Atom atom_revo_clip_ = 0;

    cairo_surface_t* win_surf_ = nullptr;
    cairo_surface_t* img_surf_ = nullptr;
    int img_w_ = 0;
    int img_h_ = 0;

    CursorShape cur_cursor_ = CursorShape::Default;
    std::vector<Cursor> cursors_;
    int last_root_x_ = 0;
    int last_root_y_ = 0;
    uint32_t serial_ = 0;
    std::string local_clipboard_;

    int wakeup_fd_ = -1;
    std::mutex wakeup_mu_;
    std::vector<std::function<void()>> wakeup_queue_;
    std::vector<WatchedFd> watched_fds_;
    std::vector<Timer> timers_;
    uint64_t next_timer_id_ = 1;
};

} // namespace

std::unique_ptr<WindowBackend> create_x11_backend(const WindowConfig& cfg) {
    auto b = std::make_unique<X11Backend>(cfg);
    if (!b->init()) return nullptr;
    return b;
}

} // namespace rc
