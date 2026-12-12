#pragma once
#include <cairo/cairo.h>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace rc {

struct Rect {
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;

    bool empty() const { return w <= 0.0 || h <= 0.0; }

    bool contains(double px, double py) const {
        return px >= x && px < x + w && py >= y && py < y + h;
    }

    Rect intersected(const Rect& o) const {
        double x1 = std::max(x, o.x);
        double y1 = std::max(y, o.y);
        double x2 = std::min(x + w, o.x + o.w);
        double y2 = std::min(y + h, o.y + o.h);
        if (x2 <= x1 || y2 <= y1) return {};
        return {x1, y1, x2 - x1, y2 - y1};
    }

    Rect united(const Rect& o) const {
        if (empty()) return o;
        if (o.empty()) return *this;
        double x1 = std::min(x, o.x);
        double y1 = std::min(y, o.y);
        double x2 = std::max(x + w, o.x + o.w);
        double y2 = std::max(y + h, o.y + o.h);
        return {x1, y1, x2 - x1, y2 - y1};
    }
};

enum class CursorShape {
    Default,
    Pointer,
    Text,
    Grab,
    Grabbing,
    ResizeN,
    ResizeS,
    ResizeE,
    ResizeW,
    ResizeNE,
    ResizeNW,
    ResizeSE,
    ResizeSW,
};

// Bitmask values match xdg_toplevel_resize_edge directly.
enum class ResizeEdge : uint32_t {
    None        = 0,
    Top         = 1,
    Bottom      = 2,
    Left        = 4,
    TopLeft     = 5,
    BottomLeft  = 6,
    Right       = 8,
    TopRight    = 9,
    BottomRight = 10,
};

enum KeyMod : uint32_t {
    ModNone  = 0,
    ModShift = 1u << 0,
    ModCtrl  = 1u << 1,
    ModAlt   = 1u << 2,
    ModSuper = 1u << 3,
};

constexpr int MouseLeft   = 1;
constexpr int MouseMiddle = 2;
constexpr int MouseRight  = 3;

// Standard XKB / X11 keysym values (identical across xkbcommon and X11/keysym.h).
namespace keysym {
constexpr uint32_t BackSpace = 0xff08;
constexpr uint32_t Tab       = 0xff09;
constexpr uint32_t Return    = 0xff0d;
constexpr uint32_t Escape    = 0xff1b;
constexpr uint32_t Home      = 0xff50;
constexpr uint32_t Left      = 0xff51;
constexpr uint32_t Up        = 0xff52;
constexpr uint32_t Right     = 0xff53;
constexpr uint32_t Down      = 0xff54;
constexpr uint32_t PageUp    = 0xff55;
constexpr uint32_t PageDown  = 0xff56;
constexpr uint32_t End       = 0xff57;
constexpr uint32_t F5        = 0xffc2;
constexpr uint32_t Delete    = 0xffff;
constexpr uint32_t KP_Enter  = 0xff8d;
} // namespace keysym

struct WindowConfig {
    std::string title = "RevoCtrl";
    std::string app_id = "app.revo.ctrl";
    int width = 460;
    int height = 740;
    int min_width = 360;
    int min_height = 480;
};

struct WindowCallbacks {
    std::function<void(cairo_t* cr, int logical_w, int logical_h, double scale)> on_draw;
    std::function<void(double x, double y)> on_pointer_move;
    std::function<void(double x, double y, int button, bool pressed, uint32_t serial)> on_pointer_button;
    std::function<void()> on_pointer_leave;
    std::function<void(double x, double y, double dx, double dy)> on_scroll;
    std::function<void(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed)> on_key;
    std::function<void(int logical_w, int logical_h, double scale)> on_resize;
    std::function<void()> on_close;
    std::function<void(bool focused)> on_focus;
};

class WindowBackend {
public:
    virtual ~WindowBackend() = default;

    virtual void set_callbacks(WindowCallbacks cbs) = 0;
    virtual WindowCallbacks& callbacks() = 0;

    virtual int width() const = 0;
    virtual int height() const = 0;
    virtual double scale() const = 0;
    virtual const char* backend_name() const = 0;

    virtual void resize(int w, int h) = 0;
    virtual void set_min_size(int w, int h) = 0;
    virtual void set_title(const std::string& title) = 0;
    virtual void set_cursor(CursorShape shape) = 0;
    virtual void start_move() = 0;
    virtual void start_resize(ResizeEdge edge) = 0;
    virtual void minimize() = 0;
    virtual void raise() = 0;

    virtual void request_redraw() = 0;
    virtual void request_redraw_rect(double x, double y, double w, double h) {
        (void)x; (void)y; (void)w; (void)h;
        request_redraw();
    }
    virtual void request_quit() = 0;

    virtual void watch_fd(int fd, std::function<void()> on_readable) = 0;
    virtual void unwatch_fd(int fd) = 0;

    virtual uint64_t add_timer(int ms, bool repeating, std::function<void()> cb) = 0;
    virtual void cancel_timer(uint64_t id) = 0;

    // Thread-safe wakeup posting a callback onto the main poll() loop.
    virtual void post_wakeup(std::function<void()> fn) = 0;

    virtual std::string get_clipboard_text() = 0;
    virtual void set_clipboard_text(const std::string& text) = 0;

    virtual int run() = 0;
};

// Creates Wayland or X11 backend honoring REVO_BACKEND=wayland|x11
// (auto: Wayland if WAYLAND_DISPLAY is set, else X11 if DISPLAY is set).
std::unique_ptr<WindowBackend> create_backend(const WindowConfig& cfg);

// Individual backend factories (used by create_backend).
std::unique_ptr<WindowBackend> create_wayland_backend(const WindowConfig& cfg);
std::unique_ptr<WindowBackend> create_x11_backend(const WindowConfig& cfg);

} // namespace rc
