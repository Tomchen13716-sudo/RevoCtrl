#include "backend.hpp"

#ifdef RC_HAVE_CURSOR_SHAPE
#include "cursor-shape-v1-client-protocol.h"
#endif
#ifdef RC_HAVE_FRACTIONAL_SCALE
#include "fractional-scale-v1-client-protocol.h"
#endif
#ifdef RC_HAVE_VIEWPORTER
#include "viewporter-client-protocol.h"
#endif
#ifdef RC_HAVE_XDG_ACTIVATION
#include "xdg-activation-v1-client-protocol.h"
#endif
#include "xdg-shell-client-protocol.h"

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <malloc.h>
#include <mutex>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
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

#ifdef RC_HAVE_CURSOR_SHAPE
uint32_t to_wp_cursor_shape(CursorShape s) {
    switch (s) {
        case CursorShape::Default:  return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
        case CursorShape::Pointer:  return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
        case CursorShape::Text:     return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
        case CursorShape::Grab:     return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB;
        case CursorShape::Grabbing: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING;
        case CursorShape::ResizeN:  return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE;
        case CursorShape::ResizeS:  return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE;
        case CursorShape::ResizeE:  return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE;
        case CursorShape::ResizeW:  return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE;
        case CursorShape::ResizeNE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE;
        case CursorShape::ResizeNW: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE;
        case CursorShape::ResizeSE: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE;
        case CursorShape::ResizeSW: return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE;
    }
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
}
#endif

const char* to_xcursor_name(CursorShape s) {
    switch (s) {
        case CursorShape::Default:  return "left_ptr";
        case CursorShape::Pointer:  return "hand2";
        case CursorShape::Text:     return "xterm";
        case CursorShape::Grab:     return "grab";
        case CursorShape::Grabbing: return "grabbing";
        case CursorShape::ResizeN:  return "top_side";
        case CursorShape::ResizeS:  return "bottom_side";
        case CursorShape::ResizeE:  return "right_side";
        case CursorShape::ResizeW:  return "left_side";
        case CursorShape::ResizeNE: return "top_right_corner";
        case CursorShape::ResizeNW: return "top_left_corner";
        case CursorShape::ResizeSE: return "bottom_right_corner";
        case CursorShape::ResizeSW: return "bottom_left_corner";
    }
    return "left_ptr";
}

class WaylandBackend final : public WindowBackend {
public:
    explicit WaylandBackend(const WindowConfig& cfg)
        : cfg_(cfg),
          logical_w_(std::max(1, cfg.width)),
          logical_h_(std::max(1, cfg.height)),
          min_w_(std::max(1, cfg.min_width)),
          min_h_(std::max(1, cfg.min_height)) {}

    ~WaylandBackend() override { cleanup(); }

    bool init() {
        wakeup_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (wakeup_fd_ < 0) return false;

        display_ = wl_display_connect(nullptr);
        if (!display_) return false;

        xkb_ctx_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        registry_ = wl_display_get_registry(display_);
        wl_registry_add_listener(registry_, &kRegistryListener, this);
        wl_display_roundtrip(display_);

        if (!compositor_ || !shm_ || !wm_base_) {
            return false;
        }

        xdg_wm_base_add_listener(wm_base_, &kWmBaseListener, this);

        surface_ = wl_compositor_create_surface(compositor_);
        if (!surface_) return false;
        wl_surface_add_listener(surface_, &kSurfaceListener, this);

#ifdef RC_HAVE_VIEWPORTER
        if (viewporter_) {
            viewport_ = wp_viewporter_get_viewport(viewporter_, surface_);
        }
#endif
#ifdef RC_HAVE_FRACTIONAL_SCALE
        if (frac_mgr_) {
            frac_scale_ = wp_fractional_scale_manager_v1_get_fractional_scale(frac_mgr_, surface_);
            wp_fractional_scale_v1_add_listener(frac_scale_, &kFracScaleListener, this);
        }
#endif

        xdg_surface_ = xdg_wm_base_get_xdg_surface(wm_base_, surface_);
        xdg_surface_add_listener(xdg_surface_, &kXdgSurfaceListener, this);

        toplevel_ = xdg_surface_get_toplevel(xdg_surface_);
        xdg_toplevel_add_listener(toplevel_, &kToplevelListener, this);
        xdg_toplevel_set_app_id(toplevel_, cfg_.app_id.c_str());
        xdg_toplevel_set_title(toplevel_, cfg_.title.c_str());
        xdg_toplevel_set_min_size(toplevel_, min_w_, min_h_);

        if (seat_ && data_dev_mgr_) {
            data_dev_ = wl_data_device_manager_get_data_device(data_dev_mgr_, seat_);
            if (data_dev_) {
                wl_data_device_add_listener(data_dev_, &kDataDeviceListener, this);
            }
        }

        // Initial empty commit to receive first xdg_surface.configure.
        wl_surface_commit(surface_);
        wl_display_roundtrip(display_);

        needs_redraw_ = true;
        full_damage_ = true;
        return true;
    }

    void set_callbacks(WindowCallbacks cbs) override { callbacks_ = std::move(cbs); }
    WindowCallbacks& callbacks() override { return callbacks_; }

    int width() const override { return logical_w_; }
    int height() const override { return logical_h_; }
    double scale() const override { return scale_; }
    const char* backend_name() const override { return "wayland"; }

    void resize(int w, int h) override {
        w = std::max(w, min_w_);
        h = std::max(h, min_h_);
        if (w == logical_w_ && h == logical_h_) return;
        logical_w_ = w;
        logical_h_ = h;
        if (xdg_surface_) {
            xdg_surface_set_window_geometry(xdg_surface_, 0, 0, logical_w_, logical_h_);
        }
        full_damage_ = true;
        needs_redraw_ = true;
        if (callbacks_.on_resize) {
            callbacks_.on_resize(logical_w_, logical_h_, scale_);
        }
    }

    void set_min_size(int w, int h) override {
        min_w_ = std::max(1, w);
        min_h_ = std::max(1, h);
        if (toplevel_) {
            xdg_toplevel_set_min_size(toplevel_, min_w_, min_h_);
        }
    }

    void set_title(const std::string& title) override {
        if (toplevel_) {
            xdg_toplevel_set_title(toplevel_, title.c_str());
        }
    }

    void set_cursor(CursorShape shape) override {
        if (shape == cur_cursor_ && cursor_applied_) return;
        cur_cursor_ = shape;
        apply_cursor();
    }

    void start_move() override {
        if (toplevel_ && seat_ && last_button_serial_ != 0) {
            xdg_toplevel_move(toplevel_, seat_, last_button_serial_);
        }
    }

    void start_resize(ResizeEdge edge) override {
        if (toplevel_ && seat_ && last_button_serial_ != 0 && edge != ResizeEdge::None) {
            xdg_toplevel_resize(toplevel_, seat_, last_button_serial_, static_cast<uint32_t>(edge));
        }
    }

    void minimize() override {
        if (toplevel_) {
            xdg_toplevel_set_minimized(toplevel_);
        }
    }

    void raise() override {
#ifdef RC_HAVE_XDG_ACTIVATION
        if (!activation_mgr_ || !surface_) return;
        if (pending_activation_) {
            xdg_activation_token_v1_destroy(pending_activation_);
            pending_activation_ = nullptr;
        }
        pending_activation_ = xdg_activation_v1_get_activation_token(activation_mgr_);
        if (!pending_activation_) return;
        xdg_activation_token_v1_add_listener(pending_activation_, &kActivationTokenListener, this);
        xdg_activation_token_v1_set_app_id(pending_activation_, cfg_.app_id.c_str());
        xdg_activation_token_v1_set_surface(pending_activation_, surface_);
        if (seat_ && last_serial_ != 0) {
            xdg_activation_token_v1_set_serial(pending_activation_, last_serial_, seat_);
        }
        xdg_activation_token_v1_commit(pending_activation_);
        if (display_) wl_display_flush(display_);
#endif
    }

    void request_redraw() override {
        needs_redraw_ = true;
        full_damage_ = true;
    }

    void request_redraw_rect(double x, double y, double w, double h) override {
        needs_redraw_ = true;
        if (!full_damage_) {
            dirty_rect_ = dirty_rect_.united({x, y, w, h});
        }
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
        if (owns_selection_) return local_clipboard_;
        if (!selection_offer_ || selection_mime_.empty()) return "";

        int fds[2];
        if (::pipe2(fds, O_CLOEXEC) != 0) return "";
        wl_data_offer_receive(selection_offer_, selection_mime_.c_str(), fds[1]);
        ::close(fds[1]);
        wl_display_flush(display_);

        std::string result;
        char buf[4096];
        constexpr size_t kMaxClip = 256 * 1024;
        while (result.size() < kMaxClip) {
            pollfd pfd{fds[0], POLLIN, 0};
            int pr = ::poll(&pfd, 1, 200);
            if (pr <= 0) break;
            ssize_t n = ::read(fds[0], buf, sizeof(buf));
            if (n <= 0) break;
            result.append(buf, static_cast<size_t>(n));
        }
        ::close(fds[0]);
        return result;
    }

    void set_clipboard_text(const std::string& text) override {
        local_clipboard_ = text;
        if (!data_dev_mgr_ || !data_dev_) return;
        if (data_source_) {
            wl_data_source_destroy(data_source_);
            data_source_ = nullptr;
        }
        data_source_ = wl_data_device_manager_create_data_source(data_dev_mgr_);
        if (!data_source_) return;
        wl_data_source_add_listener(data_source_, &kDataSourceListener, this);
        wl_data_source_offer(data_source_, "text/plain;charset=utf-8");
        wl_data_source_offer(data_source_, "text/plain");
        wl_data_device_set_selection(data_dev_, data_source_, last_serial_);
        owns_selection_ = true;
    }

    int run() override {
        running_ = true;
        int wl_fd = wl_display_get_fd(display_);

        while (running_) {
            drain_wakeups();
            fire_timers();
            if (!running_) break;

            if (needs_redraw_ && configured_ && !frame_pending_) {
                render_frame();
            }

            while (wl_display_prepare_read(display_) != 0) {
                if (wl_display_dispatch_pending(display_) < 0) {
                    running_ = false;
                    break;
                }
            }
            if (!running_) {
                wl_display_cancel_read(display_);
                break;
            }

            if (wl_display_flush(display_) < 0 && errno != EAGAIN) {
                wl_display_cancel_read(display_);
                break;
            }

            // Build poll list: [0]=wl_fd, [1]=wakeup_fd, [2..]=watched_fds
            std::vector<pollfd> pfds;
            pfds.reserve(2 + watched_fds_.size());
            pfds.push_back({wl_fd, POLLIN, 0});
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
                wl_display_cancel_read(display_);
                if (errno == EINTR) continue;
                break;
            }

            if (pfds[0].revents & POLLIN) {
                if (wl_display_read_events(display_) < 0) {
                    break;
                }
                if (wl_display_dispatch_pending(display_) < 0) {
                    break;
                }
            } else {
                wl_display_cancel_read(display_);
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

            if (wl_display_get_error(display_) != 0) {
                break;
            }
        }
        return 0;
    }

private:
    struct ShmBuffer {
        WaylandBackend* owner = nullptr;
        wl_buffer* wl_buf = nullptr;
        void* data = nullptr;
        size_t size = 0;
        int phys_w = 0;
        int phys_h = 0;
        int stride = 0;
        bool busy = false;
        bool is_spare = false;

        void destroy() {
            if (wl_buf) {
                wl_buffer_destroy(wl_buf);
                wl_buf = nullptr;
            }
            if (data) {
                ::munmap(data, size);
                data = nullptr;
            }
            size = 0;
            phys_w = 0;
            phys_h = 0;
            stride = 0;
            busy = false;
        }
    };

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

    struct OutputInfo {
        uint32_t name = 0;
        wl_output* output = nullptr;
        int scale = 1;
    };

    void cleanup() {
        cancel_repeat();
        if (frame_cb_) { wl_callback_destroy(frame_cb_); frame_cb_ = nullptr; }
        primary_.destroy();
        spare_.destroy();
#ifdef RC_HAVE_XDG_ACTIVATION
        if (pending_activation_) { xdg_activation_token_v1_destroy(pending_activation_); pending_activation_ = nullptr; }
#endif
        if (selection_offer_) { wl_data_offer_destroy(selection_offer_); selection_offer_ = nullptr; }
        if (data_source_) { wl_data_source_destroy(data_source_); data_source_ = nullptr; }
        if (data_dev_) { wl_data_device_destroy(data_dev_); data_dev_ = nullptr; }
#ifdef RC_HAVE_CURSOR_SHAPE
        if (cursor_shape_dev_) { wp_cursor_shape_device_v1_destroy(cursor_shape_dev_); cursor_shape_dev_ = nullptr; }
#endif
        if (cursor_theme_) { wl_cursor_theme_destroy(cursor_theme_); cursor_theme_ = nullptr; }
        if (cursor_surface_) { wl_surface_destroy(cursor_surface_); cursor_surface_ = nullptr; }
        if (pointer_) { wl_pointer_destroy(pointer_); pointer_ = nullptr; }
        if (keyboard_) { wl_keyboard_destroy(keyboard_); keyboard_ = nullptr; }
        if (xkb_state_) { xkb_state_unref(xkb_state_); xkb_state_ = nullptr; }
        if (xkb_keymap_) { xkb_keymap_unref(xkb_keymap_); xkb_keymap_ = nullptr; }
        if (xkb_ctx_) { xkb_context_unref(xkb_ctx_); xkb_ctx_ = nullptr; }
        if (toplevel_) { xdg_toplevel_destroy(toplevel_); toplevel_ = nullptr; }
        if (xdg_surface_) { xdg_surface_destroy(xdg_surface_); xdg_surface_ = nullptr; }
#ifdef RC_HAVE_FRACTIONAL_SCALE
        if (frac_scale_) { wp_fractional_scale_v1_destroy(frac_scale_); frac_scale_ = nullptr; }
#endif
#ifdef RC_HAVE_VIEWPORTER
        if (viewport_) { wp_viewport_destroy(viewport_); viewport_ = nullptr; }
#endif
        if (surface_) { wl_surface_destroy(surface_); surface_ = nullptr; }
        for (auto& o : outputs_) {
            if (o.output) wl_output_destroy(o.output);
        }
        outputs_.clear();
#ifdef RC_HAVE_XDG_ACTIVATION
        if (activation_mgr_) { xdg_activation_v1_destroy(activation_mgr_); activation_mgr_ = nullptr; }
#endif
#ifdef RC_HAVE_CURSOR_SHAPE
        if (cursor_shape_mgr_) { wp_cursor_shape_manager_v1_destroy(cursor_shape_mgr_); cursor_shape_mgr_ = nullptr; }
#endif
#ifdef RC_HAVE_FRACTIONAL_SCALE
        if (frac_mgr_) { wp_fractional_scale_manager_v1_destroy(frac_mgr_); frac_mgr_ = nullptr; }
#endif
#ifdef RC_HAVE_VIEWPORTER
        if (viewporter_) { wp_viewporter_destroy(viewporter_); viewporter_ = nullptr; }
#endif
        if (data_dev_mgr_) { wl_data_device_manager_destroy(data_dev_mgr_); data_dev_mgr_ = nullptr; }
        if (seat_) { wl_seat_destroy(seat_); seat_ = nullptr; }
        if (wm_base_) { xdg_wm_base_destroy(wm_base_); wm_base_ = nullptr; }
        if (shm_) { wl_shm_destroy(shm_); shm_ = nullptr; }
        if (compositor_) { wl_compositor_destroy(compositor_); compositor_ = nullptr; }
        if (registry_) { wl_registry_destroy(registry_); registry_ = nullptr; }
        if (display_) { wl_display_disconnect(display_); display_ = nullptr; }
        if (wakeup_fd_ >= 0) { ::close(wakeup_fd_); wakeup_fd_ = -1; }
    }

    bool alloc_shm_buffer(ShmBuffer& buf, int pw, int ph, bool is_spare) {
        buf.destroy();
        int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, pw);
        if (stride <= 0) return false;
        size_t sz = static_cast<size_t>(stride) * static_cast<size_t>(ph);

        int fd = ::memfd_create("revo-ctrl-shm", MFD_CLOEXEC);
        if (fd < 0) return false;
        if (::ftruncate(fd, static_cast<off_t>(sz)) != 0) {
            ::close(fd);
            return false;
        }
        void* mem = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (mem == MAP_FAILED) {
            ::close(fd);
            return false;
        }

        wl_shm_pool* pool = wl_shm_create_pool(shm_, fd, static_cast<int32_t>(sz));
        ::close(fd);
        if (!pool) {
            ::munmap(mem, sz);
            return false;
        }
        wl_buffer* wb = wl_shm_pool_create_buffer(pool, 0, pw, ph, stride, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        if (!wb) {
            ::munmap(mem, sz);
            return false;
        }

        buf.owner = this;
        buf.wl_buf = wb;
        buf.data = mem;
        buf.size = sz;
        buf.phys_w = pw;
        buf.phys_h = ph;
        buf.stride = stride;
        buf.busy = false;
        buf.is_spare = is_spare;
        wl_buffer_add_listener(wb, &kBufferListener, &buf);
        return true;
    }

    void render_frame() {
#ifdef RC_HAVE_VIEWPORTER
        double eff_scale = viewport_ ? scale_ : std::max(1.0, std::round(scale_));
#else
        double eff_scale = std::max(1.0, std::round(scale_));
#endif
        int pw = std::max(1, static_cast<int>(std::ceil(logical_w_ * eff_scale)));
        int ph = std::max(1, static_cast<int>(std::ceil(logical_h_ * eff_scale)));

        ShmBuffer* target = nullptr;
        if (!primary_.busy) {
            if (!spare_.busy && spare_.wl_buf) {
                spare_.destroy();
                ::malloc_trim(0);
            }
            if (!primary_.wl_buf || primary_.phys_w != pw || primary_.phys_h != ph) {
                if (!alloc_shm_buffer(primary_, pw, ph, false)) return;
            }
            target = &primary_;
        } else if (!spare_.busy) {
            if (!spare_.wl_buf || spare_.phys_w != pw || spare_.phys_h != ph) {
                if (!alloc_shm_buffer(spare_, pw, ph, true)) return;
            }
            target = &spare_;
        } else {
            // Both buffers busy; wait for release callback.
            return;
        }

        cairo_surface_t* surf = cairo_image_surface_create_for_data(
            static_cast<unsigned char*>(target->data),
            CAIRO_FORMAT_ARGB32, pw, ph, target->stride);
        cairo_t* cr = cairo_create(surf);

        // Clear with transparent so CSD rounded corners composite cleanly.
        cairo_save(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_paint(cr);
        cairo_restore(cr);

        cairo_scale(cr, eff_scale, eff_scale);
        if (callbacks_.on_draw) {
            callbacks_.on_draw(cr, logical_w_, logical_h_, eff_scale);
        }

        cairo_surface_flush(surf);
        cairo_destroy(cr);
        cairo_surface_destroy(surf);

#ifdef RC_HAVE_VIEWPORTER
        if (viewport_) {
            wl_surface_set_buffer_scale(surface_, 1);
            wp_viewport_set_destination(viewport_, logical_w_, logical_h_);
        } else {
            wl_surface_set_buffer_scale(surface_, std::max(1, static_cast<int>(std::round(eff_scale))));
        }
#else
        wl_surface_set_buffer_scale(surface_, std::max(1, static_cast<int>(std::round(eff_scale))));
#endif

        if (xdg_surface_) {
            xdg_surface_set_window_geometry(xdg_surface_, 0, 0, logical_w_, logical_h_);
        }

        target->busy = true;
        wl_surface_attach(surface_, target->wl_buf, 0, 0);

        if (full_damage_ || dirty_rect_.empty()) {
            wl_surface_damage_buffer(surface_, 0, 0, pw, ph);
        } else {
            int dx = std::max(0, static_cast<int>(std::floor(dirty_rect_.x * eff_scale)) - 1);
            int dy = std::max(0, static_cast<int>(std::floor(dirty_rect_.y * eff_scale)) - 1);
            int dx2 = std::min(pw, static_cast<int>(std::ceil((dirty_rect_.x + dirty_rect_.w) * eff_scale)) + 1);
            int dy2 = std::min(ph, static_cast<int>(std::ceil((dirty_rect_.y + dirty_rect_.h) * eff_scale)) + 1);
            wl_surface_damage_buffer(surface_, dx, dy, std::max(1, dx2 - dx), std::max(1, dy2 - dy));
        }

        needs_redraw_ = false;
        full_damage_ = false;
        dirty_rect_ = {};

        if (frame_cb_) {
            wl_callback_destroy(frame_cb_);
            frame_cb_ = nullptr;
        }
        frame_cb_ = wl_surface_frame(surface_);
        wl_callback_add_listener(frame_cb_, &kFrameListener, this);
        frame_pending_ = true;

        wl_surface_commit(surface_);
    }

    void apply_cursor() {
        if (!pointer_ || last_enter_serial_ == 0) return;
#ifdef RC_HAVE_CURSOR_SHAPE
        if (cursor_shape_dev_) {
            wp_cursor_shape_device_v1_set_shape(
                cursor_shape_dev_, last_enter_serial_, to_wp_cursor_shape(cur_cursor_));
            cursor_applied_ = true;
            return;
        }
#endif
        // Fallback: wl_cursor_theme (loaded lazily only when compositor lacks cursor-shape-v1).
        if (!cursor_theme_ && shm_) {
            cursor_theme_ = wl_cursor_theme_load(nullptr, 24, shm_);
        }
        if (!cursor_surface_ && compositor_) {
            cursor_surface_ = wl_compositor_create_surface(compositor_);
        }
        if (!cursor_theme_ || !cursor_surface_) return;

        wl_cursor* cursor = wl_cursor_theme_get_cursor(cursor_theme_, to_xcursor_name(cur_cursor_));
        if (!cursor) cursor = wl_cursor_theme_get_cursor(cursor_theme_, "left_ptr");
        if (!cursor || cursor->image_count == 0) return;

        wl_cursor_image* img = cursor->images[0];
        wl_buffer* buf = wl_cursor_image_get_buffer(img);
        if (!buf) return;
        wl_pointer_set_cursor(pointer_, last_enter_serial_, cursor_surface_,
                              static_cast<int32_t>(img->hotspot_x),
                              static_cast<int32_t>(img->hotspot_y));
        wl_surface_attach(cursor_surface_, buf, 0, 0);
        wl_surface_damage_buffer(cursor_surface_, 0, 0,
                                 static_cast<int32_t>(img->width),
                                 static_cast<int32_t>(img->height));
        wl_surface_commit(cursor_surface_);
        cursor_applied_ = true;
    }

    void update_integer_scale() {
#ifdef RC_HAVE_FRACTIONAL_SCALE
        if (frac_scale_) return; // Fractional scale protocol takes precedence.
#endif
        int best = 1;
        for (wl_output* entered : entered_outputs_) {
            for (const auto& o : outputs_) {
                if (o.output == entered && o.scale > best) best = o.scale;
            }
        }
        if (static_cast<double>(best) != scale_) {
            scale_ = static_cast<double>(best);
            full_damage_ = true;
            needs_redraw_ = true;
            if (callbacks_.on_resize) callbacks_.on_resize(logical_w_, logical_h_, scale_);
        }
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
        if (needs_redraw_ && configured_ && !frame_pending_) return 0;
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

    void cancel_repeat() {
        if (repeat_timer_id_ != 0) {
            cancel_timer(repeat_timer_id_);
            repeat_timer_id_ = 0;
        }
        repeat_keycode_ = 0;
    }

    void dispatch_key_press(uint32_t kc) {
        if (!xkb_state_ || !callbacks_.on_key) return;
        xkb_keysym_t sym = xkb_state_key_get_one_sym(xkb_state_, kc);
        std::string utf8;
        if (!(mods_ & (ModCtrl | ModAlt | ModSuper))) {
            char buf[64];
            int n = xkb_state_key_get_utf8(xkb_state_, kc, buf, sizeof(buf));
            if (n > 0) {
                // Filter ASCII control bytes (Backspace/Enter/Tab/Esc handled via keysym).
                if (!(n == 1 && (static_cast<unsigned char>(buf[0]) < 0x20 || buf[0] == 0x7f))) {
                    utf8.assign(buf, static_cast<size_t>(n));
                }
            }
        }
        callbacks_.on_key(static_cast<uint32_t>(sym), mods_, utf8, true);
    }

    // --- Wayland listeners ---

    static void on_registry_global(void* data, wl_registry* reg, uint32_t name,
                                   const char* iface, uint32_t version) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor_ = static_cast<wl_compositor*>(
                wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 4u)));
        } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm_ = static_cast<wl_shm*>(
                wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
            self->wm_base_ = static_cast<xdg_wm_base*>(
                wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 5u)));
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0 && !self->seat_) {
            self->seat_ = static_cast<wl_seat*>(
                wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 7u)));
            wl_seat_add_listener(self->seat_, &kSeatListener, self);
#ifdef RC_HAVE_VIEWPORTER
        } else if (std::strcmp(iface, wp_viewporter_interface.name) == 0) {
            self->viewporter_ = static_cast<wp_viewporter*>(
                wl_registry_bind(reg, name, &wp_viewporter_interface, 1));
#endif
#ifdef RC_HAVE_FRACTIONAL_SCALE
        } else if (std::strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
            self->frac_mgr_ = static_cast<wp_fractional_scale_manager_v1*>(
                wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1));
#endif
#ifdef RC_HAVE_CURSOR_SHAPE
        } else if (std::strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
            self->cursor_shape_mgr_ = static_cast<wp_cursor_shape_manager_v1*>(
                wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1));
#endif
#ifdef RC_HAVE_XDG_ACTIVATION
        } else if (std::strcmp(iface, xdg_activation_v1_interface.name) == 0) {
            self->activation_mgr_ = static_cast<xdg_activation_v1*>(
                wl_registry_bind(reg, name, &xdg_activation_v1_interface, 1));
#endif
        } else if (std::strcmp(iface, wl_data_device_manager_interface.name) == 0) {
            self->data_dev_mgr_ = static_cast<wl_data_device_manager*>(
                wl_registry_bind(reg, name, &wl_data_device_manager_interface, std::min(version, 3u)));
        } else if (std::strcmp(iface, wl_output_interface.name) == 0) {
            auto* out = static_cast<wl_output*>(
                wl_registry_bind(reg, name, &wl_output_interface, std::min(version, 4u)));
            self->outputs_.push_back({name, out, 1});
            wl_output_add_listener(out, &kOutputListener, self);
        }
    }

    static void on_registry_remove(void* data, wl_registry*, uint32_t name) {
        auto* self = static_cast<WaylandBackend*>(data);
        for (auto it = self->outputs_.begin(); it != self->outputs_.end(); ++it) {
            if (it->name == name) {
                self->entered_outputs_.erase(
                    std::remove(self->entered_outputs_.begin(), self->entered_outputs_.end(), it->output),
                    self->entered_outputs_.end());
                if (it->output) wl_output_destroy(it->output);
                self->outputs_.erase(it);
                break;
            }
        }
    }

    static void on_wm_ping(void*, xdg_wm_base* base, uint32_t serial) {
        xdg_wm_base_pong(base, serial);
    }

    static void on_surface_enter(void* data, wl_surface*, wl_output* output) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (std::find(self->entered_outputs_.begin(), self->entered_outputs_.end(), output) ==
            self->entered_outputs_.end()) {
            self->entered_outputs_.push_back(output);
        }
        self->update_integer_scale();
    }

    static void on_surface_leave(void* data, wl_surface*, wl_output* output) {
        auto* self = static_cast<WaylandBackend*>(data);
        self->entered_outputs_.erase(
            std::remove(self->entered_outputs_.begin(), self->entered_outputs_.end(), output),
            self->entered_outputs_.end());
        self->update_integer_scale();
    }

    static void on_output_geometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t,
                                   int32_t, const char*, const char*, int32_t) {}
    static void on_output_mode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {}
    static void on_output_done(void* data, wl_output*) {
        static_cast<WaylandBackend*>(data)->update_integer_scale();
    }
    static void on_output_scale(void* data, wl_output* out, int32_t factor) {
        auto* self = static_cast<WaylandBackend*>(data);
        for (auto& o : self->outputs_) {
            if (o.output == out) {
                o.scale = std::max(1, static_cast<int>(factor));
                break;
            }
        }
    }
    static void on_output_name(void*, wl_output*, const char*) {}
    static void on_output_desc(void*, wl_output*, const char*) {}

#ifdef RC_HAVE_FRACTIONAL_SCALE
    static void on_frac_preferred_scale(void* data, wp_fractional_scale_v1*, uint32_t scale120) {
        auto* self = static_cast<WaylandBackend*>(data);
        double next = std::max(0.5, static_cast<double>(scale120) / 120.0);
        if (std::abs(next - self->scale_) > 1e-4) {
            self->scale_ = next;
            self->full_damage_ = true;
            self->needs_redraw_ = true;
            if (self->callbacks_.on_resize) {
                self->callbacks_.on_resize(self->logical_w_, self->logical_h_, self->scale_);
            }
        }
    }
#endif

    static void on_xdg_surface_configure(void* data, xdg_surface* xs, uint32_t serial) {
        auto* self = static_cast<WaylandBackend*>(data);
        xdg_surface_ack_configure(xs, serial);
        bool first = !self->configured_;
        self->configured_ = true;
        bool resized = false;
        if (self->pending_w_ > 0 && self->pending_h_ > 0) {
            int nw = std::max(self->min_w_, self->pending_w_);
            int nh = std::max(self->min_h_, self->pending_h_);
            if (nw != self->logical_w_ || nh != self->logical_h_) {
                self->logical_w_ = nw;
                self->logical_h_ = nh;
                resized = true;
            }
            self->pending_w_ = 0;
            self->pending_h_ = 0;
        }
        if ((first || resized) && self->callbacks_.on_resize) {
            self->callbacks_.on_resize(self->logical_w_, self->logical_h_, self->scale_);
        }
        self->full_damage_ = true;
        self->needs_redraw_ = true;
    }

    static void on_toplevel_configure(void* data, xdg_toplevel*, int32_t w, int32_t h, wl_array* states) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (w > 0 && h > 0) {
            self->pending_w_ = w;
            self->pending_h_ = h;
        }
        bool activated = false;
        if (states) {
            auto* st = static_cast<uint32_t*>(states->data);
            size_t cnt = states->size / sizeof(uint32_t);
            for (size_t i = 0; i < cnt; ++i) {
                if (st[i] == XDG_TOPLEVEL_STATE_ACTIVATED) activated = true;
            }
        }
        if (activated != self->focused_) {
            self->focused_ = activated;
            if (self->callbacks_.on_focus) self->callbacks_.on_focus(activated);
        }
    }

    static void on_toplevel_close(void* data, xdg_toplevel*) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (self->callbacks_.on_close) {
            self->callbacks_.on_close();
        } else {
            self->running_ = false;
        }
    }

    static void on_toplevel_bounds(void*, xdg_toplevel*, int32_t, int32_t) {}
    static void on_toplevel_wm_caps(void*, xdg_toplevel*, wl_array*) {}

    static void on_buffer_release(void* data, wl_buffer*) {
        auto* buf = static_cast<ShmBuffer*>(data);
        buf->busy = false;
        // Free temporary second buffer immediately when released to hold 1-buffer RSS steady-state.
        if (buf->is_spare) {
            buf->destroy();
            ::malloc_trim(0);
        } else if (buf->owner && !buf->owner->spare_.busy && buf->owner->spare_.wl_buf) {
            buf->owner->spare_.destroy();
            ::malloc_trim(0);
        }
    }

    static void on_frame_done(void* data, wl_callback* cb, uint32_t) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (self->frame_cb_ == cb) {
            wl_callback_destroy(cb);
            self->frame_cb_ = nullptr;
        }
        self->frame_pending_ = false;
    }

    static void on_seat_caps(void* data, wl_seat* seat, uint32_t caps) {
        auto* self = static_cast<WaylandBackend*>(data);
        if ((caps & WL_SEAT_CAPABILITY_POINTER) && !self->pointer_) {
            self->pointer_ = wl_seat_get_pointer(seat);
            wl_pointer_add_listener(self->pointer_, &kPointerListener, self);
#ifdef RC_HAVE_CURSOR_SHAPE
            if (self->cursor_shape_mgr_ && !self->cursor_shape_dev_) {
                self->cursor_shape_dev_ =
                    wp_cursor_shape_manager_v1_get_pointer(self->cursor_shape_mgr_, self->pointer_);
            }
#endif
        } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && self->pointer_) {
#ifdef RC_HAVE_CURSOR_SHAPE
            if (self->cursor_shape_dev_) {
                wp_cursor_shape_device_v1_destroy(self->cursor_shape_dev_);
                self->cursor_shape_dev_ = nullptr;
            }
#endif
            wl_pointer_destroy(self->pointer_);
            self->pointer_ = nullptr;
        }

        if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !self->keyboard_) {
            self->keyboard_ = wl_seat_get_keyboard(seat);
            wl_keyboard_add_listener(self->keyboard_, &kKeyboardListener, self);
        } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && self->keyboard_) {
            self->cancel_repeat();
            wl_keyboard_destroy(self->keyboard_);
            self->keyboard_ = nullptr;
        }
    }

    static void on_seat_name(void*, wl_seat*, const char*) {}

    static void on_pointer_enter(void* data, wl_pointer*, uint32_t serial, wl_surface*,
                                 wl_fixed_t sx, wl_fixed_t sy) {
        auto* self = static_cast<WaylandBackend*>(data);
        self->last_enter_serial_ = serial;
        self->last_serial_ = serial;
        self->pointer_x_ = wl_fixed_to_double(sx);
        self->pointer_y_ = wl_fixed_to_double(sy);
        self->cursor_applied_ = false;
        self->apply_cursor();
        if (self->callbacks_.on_pointer_move) {
            self->callbacks_.on_pointer_move(self->pointer_x_, self->pointer_y_);
        }
    }

    static void on_pointer_leave(void* data, wl_pointer*, uint32_t, wl_surface*) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (self->callbacks_.on_pointer_leave) {
            self->callbacks_.on_pointer_leave();
        }
    }

    static void on_pointer_motion(void* data, wl_pointer*, uint32_t, wl_fixed_t sx, wl_fixed_t sy) {
        auto* self = static_cast<WaylandBackend*>(data);
        self->pointer_x_ = wl_fixed_to_double(sx);
        self->pointer_y_ = wl_fixed_to_double(sy);
        if (self->callbacks_.on_pointer_move) {
            self->callbacks_.on_pointer_move(self->pointer_x_, self->pointer_y_);
        }
    }

    static void on_pointer_button(void* data, wl_pointer*, uint32_t serial, uint32_t,
                                  uint32_t button, uint32_t state) {
        auto* self = static_cast<WaylandBackend*>(data);
        self->last_serial_ = serial;
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            self->last_button_serial_ = serial;
        }
        int btn = 0;
        if (button == BTN_LEFT) btn = MouseLeft;
        else if (button == BTN_MIDDLE) btn = MouseMiddle;
        else if (button == BTN_RIGHT) btn = MouseRight;
        else return;

        if (self->callbacks_.on_pointer_button) {
            self->callbacks_.on_pointer_button(
                self->pointer_x_, self->pointer_y_, btn,
                state == WL_POINTER_BUTTON_STATE_PRESSED, serial);
        }
    }

    static void on_pointer_axis(void* data, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
        auto* self = static_cast<WaylandBackend*>(data);
        double v = wl_fixed_to_double(value);
        if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
            self->scroll_dy_ += v;
            self->scroll_pending_ = true;
        } else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
            self->scroll_dx_ += v;
            self->scroll_pending_ = true;
        }
    }

    static void on_pointer_frame(void* data, wl_pointer*) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (self->scroll_pending_) {
            double dx = self->scroll_dx_;
            double dy = self->scroll_dy_;
            self->scroll_dx_ = 0.0;
            self->scroll_dy_ = 0.0;
            self->scroll_pending_ = false;
            if (self->callbacks_.on_scroll) {
                self->callbacks_.on_scroll(self->pointer_x_, self->pointer_y_, dx, dy);
            }
        }
    }

    static void on_pointer_axis_source(void*, wl_pointer*, uint32_t) {}
    static void on_pointer_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {}
    static void on_pointer_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}
    static void on_pointer_axis_value120(void*, wl_pointer*, uint32_t, int32_t) {}
    static void on_pointer_axis_rel_dir(void*, wl_pointer*, uint32_t, uint32_t) {}

    static void on_kb_keymap(void* data, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || !self->xkb_ctx_) {
            ::close(fd);
            return;
        }
        char* map = static_cast<char*>(::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
        ::close(fd);
        if (map == MAP_FAILED) return;

        xkb_keymap* km = xkb_keymap_new_from_string(
            self->xkb_ctx_, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        ::munmap(map, size);
        if (!km) return;

        xkb_state* st = xkb_state_new(km);
        if (!st) {
            xkb_keymap_unref(km);
            return;
        }
        if (self->xkb_state_) xkb_state_unref(self->xkb_state_);
        if (self->xkb_keymap_) xkb_keymap_unref(self->xkb_keymap_);
        self->xkb_keymap_ = km;
        self->xkb_state_ = st;
    }

    static void on_kb_enter(void* data, wl_keyboard*, uint32_t serial, wl_surface*, wl_array*) {
        auto* self = static_cast<WaylandBackend*>(data);
        self->last_serial_ = serial;
    }

    static void on_kb_leave(void* data, wl_keyboard*, uint32_t, wl_surface*) {
        static_cast<WaylandBackend*>(data)->cancel_repeat();
    }

    static void on_kb_key(void* data, wl_keyboard*, uint32_t serial, uint32_t,
                          uint32_t key, uint32_t state) {
        auto* self = static_cast<WaylandBackend*>(data);
        self->last_serial_ = serial;
        if (!self->xkb_state_) return;

        uint32_t kc = key + 8;
        bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
        if (pressed) {
            self->dispatch_key_press(kc);
            self->cancel_repeat();
            if (self->xkb_keymap_ && xkb_keymap_key_repeats(self->xkb_keymap_, kc) &&
                self->repeat_rate_ > 0) {
                self->repeat_keycode_ = kc;
                int delay = std::max(50, self->repeat_delay_);
                int period = std::max(15, 1000 / self->repeat_rate_);
                self->repeat_timer_id_ = self->add_timer(delay, false, [self, kc, period]() {
                    if (self->repeat_keycode_ != kc) return;
                    self->dispatch_key_press(kc);
                    self->repeat_timer_id_ = self->add_timer(period, true, [self, kc]() {
                        if (self->repeat_keycode_ != kc) return;
                        self->dispatch_key_press(kc);
                    });
                });
            }
        } else {
            if (self->repeat_keycode_ == kc) {
                self->cancel_repeat();
            }
            if (self->callbacks_.on_key) {
                xkb_keysym_t sym = xkb_state_key_get_one_sym(self->xkb_state_, kc);
                self->callbacks_.on_key(static_cast<uint32_t>(sym), self->mods_, "", false);
            }
        }
    }

    static void on_kb_modifiers(void* data, wl_keyboard*, uint32_t, uint32_t depressed,
                                uint32_t latched, uint32_t locked, uint32_t group) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (!self->xkb_state_) return;
        xkb_state_update_mask(self->xkb_state_, depressed, latched, locked, 0, 0, group);
        uint32_t m = ModNone;
        if (xkb_state_mod_name_is_active(self->xkb_state_, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0)
            m |= ModShift;
        if (xkb_state_mod_name_is_active(self->xkb_state_, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0)
            m |= ModCtrl;
        if (xkb_state_mod_name_is_active(self->xkb_state_, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0)
            m |= ModAlt;
        if (xkb_state_mod_name_is_active(self->xkb_state_, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0)
            m |= ModSuper;
        self->mods_ = m;
    }

    static void on_kb_repeat_info(void* data, wl_keyboard*, int32_t rate, int32_t delay) {
        auto* self = static_cast<WaylandBackend*>(data);
        self->repeat_rate_ = rate;
        self->repeat_delay_ = delay;
    }

#ifdef RC_HAVE_XDG_ACTIVATION
    static void on_activation_done(void* data, xdg_activation_token_v1* tok, const char* token) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (self->activation_mgr_ && self->surface_ && token && *token) {
            xdg_activation_v1_activate(self->activation_mgr_, token, self->surface_);
        }
        if (self->pending_activation_ == tok) {
            self->pending_activation_ = nullptr;
        }
        xdg_activation_token_v1_destroy(tok);
    }
#endif

    // Clipboard data device listeners
    static void on_offer_mime(void* data, wl_data_offer*, const char* mime) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (!mime) return;
        if (std::strcmp(mime, "text/plain;charset=utf-8") == 0) {
            self->pending_offer_mime_ = mime;
        } else if (std::strcmp(mime, "text/plain") == 0 && self->pending_offer_mime_.empty()) {
            self->pending_offer_mime_ = mime;
        }
    }
    static void on_offer_source_actions(void*, wl_data_offer*, uint32_t) {}
    static void on_offer_action(void*, wl_data_offer*, uint32_t) {}

    static void on_data_offer(void* data, wl_data_device*, wl_data_offer* offer) {
        auto* self = static_cast<WaylandBackend*>(data);
        self->pending_offer_mime_.clear();
        wl_data_offer_add_listener(offer, &kDataOfferListener, self);
    }
    static void on_data_enter(void*, wl_data_device*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer*) {}
    static void on_data_leave(void*, wl_data_device*) {}
    static void on_data_motion(void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {}
    static void on_data_drop(void*, wl_data_device*) {}
    static void on_data_selection(void* data, wl_data_device*, wl_data_offer* offer) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (self->selection_offer_ && self->selection_offer_ != offer) {
            wl_data_offer_destroy(self->selection_offer_);
        }
        self->selection_offer_ = offer;
        self->selection_mime_ = offer ? self->pending_offer_mime_ : "";
        self->pending_offer_mime_.clear();
        if (offer) self->owns_selection_ = false;
    }

    static void on_source_target(void*, wl_data_source*, const char*) {}
    static void on_source_send(void* data, wl_data_source*, const char*, int32_t fd) {
        auto* self = static_cast<WaylandBackend*>(data);
        const char* p = self->local_clipboard_.data();
        size_t rem = self->local_clipboard_.size();
        while (rem > 0) {
            ssize_t n = ::write(fd, p, rem);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            p += n;
            rem -= static_cast<size_t>(n);
        }
        ::close(fd);
    }
    static void on_source_cancelled(void* data, wl_data_source* src) {
        auto* self = static_cast<WaylandBackend*>(data);
        if (self->data_source_ == src) {
            wl_data_source_destroy(src);
            self->data_source_ = nullptr;
            self->owns_selection_ = false;
        }
    }
    static void on_source_dnd_drop(void*, wl_data_source*) {}
    static void on_source_dnd_finished(void*, wl_data_source*) {}
    static void on_source_action(void*, wl_data_source*, uint32_t) {}

    static inline const wl_registry_listener kRegistryListener = {
        on_registry_global, on_registry_remove
    };
    static inline const xdg_wm_base_listener kWmBaseListener = {
        on_wm_ping
    };
    static inline const wl_surface_listener kSurfaceListener = {
        .enter = on_surface_enter,
        .leave = on_surface_leave,
#ifdef WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
        .preferred_buffer_scale = nullptr,
        .preferred_buffer_transform = nullptr,
#endif
    };
    static inline const wl_output_listener kOutputListener = {
        on_output_geometry, on_output_mode, on_output_done,
        on_output_scale, on_output_name, on_output_desc
    };
#ifdef RC_HAVE_FRACTIONAL_SCALE
    static inline const wp_fractional_scale_v1_listener kFracScaleListener = {
        on_frac_preferred_scale
    };
#endif
    static inline const xdg_surface_listener kXdgSurfaceListener = {
        on_xdg_surface_configure
    };
    static inline const xdg_toplevel_listener kToplevelListener = {
        .configure = on_toplevel_configure,
        .close = on_toplevel_close,
#ifdef XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION
        .configure_bounds = on_toplevel_bounds,
#endif
#ifdef XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION
        .wm_capabilities = on_toplevel_wm_caps,
#endif
    };
    static inline const wl_buffer_listener kBufferListener = {
        on_buffer_release
    };
    static inline const wl_callback_listener kFrameListener = {
        on_frame_done
    };
    static inline const wl_seat_listener kSeatListener = {
        on_seat_caps, on_seat_name
    };
    static inline const wl_pointer_listener kPointerListener = {
        .enter = on_pointer_enter,
        .leave = on_pointer_leave,
        .motion = on_pointer_motion,
        .button = on_pointer_button,
        .axis = on_pointer_axis,
        .frame = on_pointer_frame,
#ifdef WL_POINTER_AXIS_SOURCE_SINCE_VERSION
        .axis_source = on_pointer_axis_source,
#endif
#ifdef WL_POINTER_AXIS_STOP_SINCE_VERSION
        .axis_stop = on_pointer_axis_stop,
#endif
#ifdef WL_POINTER_AXIS_DISCRETE_SINCE_VERSION
        .axis_discrete = on_pointer_axis_discrete,
#endif
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
        .axis_value120 = on_pointer_axis_value120,
#endif
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
        .axis_relative_direction = on_pointer_axis_rel_dir,
#endif
    };
    static inline const wl_keyboard_listener kKeyboardListener = {
        on_kb_keymap, on_kb_enter, on_kb_leave, on_kb_key, on_kb_modifiers, on_kb_repeat_info
    };
#ifdef RC_HAVE_XDG_ACTIVATION
    static inline const xdg_activation_token_v1_listener kActivationTokenListener = {
        on_activation_done
    };
#endif
    static inline const wl_data_offer_listener kDataOfferListener = {
        on_offer_mime, on_offer_source_actions, on_offer_action
    };
    static inline const wl_data_device_listener kDataDeviceListener = {
        on_data_offer, on_data_enter, on_data_leave,
        on_data_motion, on_data_drop, on_data_selection
    };
    static inline const wl_data_source_listener kDataSourceListener = {
        on_source_target, on_source_send, on_source_cancelled,
        on_source_dnd_drop, on_source_dnd_finished, on_source_action
    };

    WindowConfig cfg_;
    WindowCallbacks callbacks_;
    int logical_w_ = 460;
    int logical_h_ = 740;
    int min_w_ = 360;
    int min_h_ = 480;
    int pending_w_ = 0;
    int pending_h_ = 0;
    double scale_ = 1.0;
    bool configured_ = false;
    bool focused_ = false;
    bool running_ = false;
    bool needs_redraw_ = false;
    bool full_damage_ = true;
    bool frame_pending_ = false;
    Rect dirty_rect_;

    wl_display* display_ = nullptr;
    wl_registry* registry_ = nullptr;
    wl_compositor* compositor_ = nullptr;
    wl_shm* shm_ = nullptr;
    xdg_wm_base* wm_base_ = nullptr;
    wl_seat* seat_ = nullptr;
#ifdef RC_HAVE_VIEWPORTER
    wp_viewporter* viewporter_ = nullptr;
#endif
#ifdef RC_HAVE_FRACTIONAL_SCALE
    wp_fractional_scale_manager_v1* frac_mgr_ = nullptr;
#endif
#ifdef RC_HAVE_CURSOR_SHAPE
    wp_cursor_shape_manager_v1* cursor_shape_mgr_ = nullptr;
#endif
#ifdef RC_HAVE_XDG_ACTIVATION
    xdg_activation_v1* activation_mgr_ = nullptr;
#endif
    wl_data_device_manager* data_dev_mgr_ = nullptr;

    wl_surface* surface_ = nullptr;
#ifdef RC_HAVE_VIEWPORTER
    wp_viewport* viewport_ = nullptr;
#endif
#ifdef RC_HAVE_FRACTIONAL_SCALE
    wp_fractional_scale_v1* frac_scale_ = nullptr;
#endif
    xdg_surface* xdg_surface_ = nullptr;
    xdg_toplevel* toplevel_ = nullptr;
    wl_callback* frame_cb_ = nullptr;
#ifdef RC_HAVE_XDG_ACTIVATION
    xdg_activation_token_v1* pending_activation_ = nullptr;
#endif

    wl_pointer* pointer_ = nullptr;
#ifdef RC_HAVE_CURSOR_SHAPE
    wp_cursor_shape_device_v1* cursor_shape_dev_ = nullptr;
#endif
    wl_cursor_theme* cursor_theme_ = nullptr;
    wl_surface* cursor_surface_ = nullptr;
    CursorShape cur_cursor_ = CursorShape::Default;
    bool cursor_applied_ = false;

    wl_keyboard* keyboard_ = nullptr;
    xkb_context* xkb_ctx_ = nullptr;
    xkb_keymap* xkb_keymap_ = nullptr;
    xkb_state* xkb_state_ = nullptr;
    uint32_t mods_ = ModNone;
    int32_t repeat_rate_ = 25;
    int32_t repeat_delay_ = 500;
    uint32_t repeat_keycode_ = 0;
    uint64_t repeat_timer_id_ = 0;

    wl_data_device* data_dev_ = nullptr;
    wl_data_offer* selection_offer_ = nullptr;
    wl_data_source* data_source_ = nullptr;
    std::string pending_offer_mime_;
    std::string selection_mime_;
    std::string local_clipboard_;
    bool owns_selection_ = false;

    double pointer_x_ = 0.0;
    double pointer_y_ = 0.0;
    double scroll_dx_ = 0.0;
    double scroll_dy_ = 0.0;
    bool scroll_pending_ = false;
    uint32_t last_enter_serial_ = 0;
    uint32_t last_button_serial_ = 0;
    uint32_t last_serial_ = 0;

    ShmBuffer primary_;
    ShmBuffer spare_;

    std::vector<OutputInfo> outputs_;
    std::vector<wl_output*> entered_outputs_;

    int wakeup_fd_ = -1;
    std::mutex wakeup_mu_;
    std::vector<std::function<void()>> wakeup_queue_;
    std::vector<WatchedFd> watched_fds_;
    std::vector<Timer> timers_;
    uint64_t next_timer_id_ = 1;
};

} // namespace

std::unique_ptr<WindowBackend> create_wayland_backend(const WindowConfig& cfg) {
    auto b = std::make_unique<WaylandBackend>(cfg);
    if (!b->init()) return nullptr;
    return b;
}

std::unique_ptr<WindowBackend> create_backend(const WindowConfig& cfg) {
    const char* forced = std::getenv("REVO_BACKEND");
    if (forced && *forced) {
        if (std::strcmp(forced, "wayland") == 0) {
            return create_wayland_backend(cfg);
        }
        if (std::strcmp(forced, "x11") == 0) {
            return create_x11_backend(cfg);
        }
    }

    const char* wl = std::getenv("WAYLAND_DISPLAY");
    if (wl && *wl) {
        if (auto b = create_wayland_backend(cfg)) return b;
    }

    const char* disp = std::getenv("DISPLAY");
    if (disp && *disp) {
        if (auto b = create_x11_backend(cfg)) return b;
    }

    return nullptr;
}

} // namespace rc
