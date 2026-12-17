#pragma once
#include "backend.hpp"
#include "text.hpp"
#include "theme.hpp"
#include <cairo/cairo.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace rc {

class WindowRoot;

struct Size {
    double w = 0.0;
    double h = 0.0;
};

struct Insets {
    double l = 0.0;
    double t = 0.0;
    double r = 0.0;
    double b = 0.0;

    Insets() = default;
    explicit Insets(double all) : l(all), t(all), r(all), b(all) {}
    Insets(double h, double v) : l(h), t(v), r(h), b(v) {}
    Insets(double left, double top, double right, double bottom)
        : l(left), t(top), r(right), b(bottom) {}
};

enum class Orientation {
    Horizontal,
    Vertical,
};

enum class Align {
    Start,
    Center,
    End,
    Stretch,
};

class Widget {
public:
    explicit Widget(const ThemePalette* pal) : pal_(pal) {}
    virtual ~Widget();

    Widget(const Widget&) = delete;
    Widget& operator=(const Widget&) = delete;

    const ThemePalette* palette() const { return pal_; }
    Widget* parent() const { return parent_; }
    WindowRoot* root() const { return root_; }
    const Rect& bounds() const { return bounds_; }

    bool visible() const { return visible_; }
    void set_visible(bool v);
    void set_visible_quiet(bool v) { visible_ = v; }

    bool enabled() const { return enabled_; }
    void set_enabled(bool e);
    bool is_effectively_enabled() const;

    double flex_grow() const { return flex_grow_; }
    void set_flex_grow(double g);

    Align align_h() const { return align_h_; }
    Align align_v() const { return align_v_; }
    void set_align_h(Align a);
    void set_align_v(Align a);

    double min_w() const { return min_w_; }
    double min_h() const { return min_h_; }
    double fixed_w() const { return fixed_w_; }
    double fixed_h() const { return fixed_h_; }
    void set_min_size(double w, double h);
    void set_fixed_size(double w, double h);

    const Insets& margin() const { return margin_; }
    void set_margin(const Insets& m);

    const std::string& tooltip() const { return tooltip_; }
    void set_tooltip(const std::string& tip) { tooltip_ = tip; }

    CursorShape cursor() const { return cursor_; }
    void set_cursor(CursorShape c) { cursor_ = c; }

    bool hovered() const { return hovered_; }
    bool pressed() const { return pressed_; }
    bool focused() const { return focused_; }

    const std::vector<std::unique_ptr<Widget>>& children() const { return children_; }

    template <typename T, typename... Args>
    T* add(Args&&... args) {
        auto u = std::make_unique<T>(std::forward<Args>(args)...);
        T* raw = u.get();
        add_child(std::move(u));
        return raw;
    }

    Widget* add_child(std::unique_ptr<Widget> child);
    bool remove_child(Widget* child);
    void clear_children();

    void invalidate();
    void invalidate_layout();

    virtual Size measure(double avail_w, double avail_h);
    virtual void layout(const Rect& rect);
    virtual void paint(cairo_t* cr, const Rect& dirty);
    virtual Widget* hit_test(double x, double y);

    virtual bool wants_wheel() const { return false; }
    virtual bool accepts_focus() const { return false; }

    virtual bool on_mouse_down(double x, double y, int button, uint32_t mods) {
        (void)x; (void)y; (void)button; (void)mods;
        return false;
    }
    virtual bool on_mouse_move(double x, double y) {
        (void)x; (void)y;
        return false;
    }
    virtual bool on_mouse_up(double x, double y, int button) {
        (void)x; (void)y; (void)button;
        return false;
    }
    virtual bool on_wheel(double x, double y, double dx, double dy) {
        (void)x; (void)y; (void)dx; (void)dy;
        return false;
    }
    virtual bool on_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) {
        (void)keysym; (void)mods; (void)utf8; (void)pressed;
        return false;
    }
    virtual void on_hover_changed(bool hover) { (void)hover; }
    virtual void on_focus_changed(bool focus) { (void)focus; }

protected:
    Size clamp_size(Size s) const;
    void set_root_recursive(WindowRoot* r);

    friend class WindowRoot;

    const ThemePalette* pal_ = nullptr;
    Widget* parent_ = nullptr;
    WindowRoot* root_ = nullptr;
    std::vector<std::unique_ptr<Widget>> children_;

    Rect bounds_;
    Insets margin_;
    double flex_grow_ = 0.0;
    double min_w_ = 0.0;
    double min_h_ = 0.0;
    double fixed_w_ = -1.0;
    double fixed_h_ = -1.0;
    Align align_h_ = Align::Stretch;
    Align align_v_ = Align::Stretch;
    CursorShape cursor_ = CursorShape::Default;
    std::string tooltip_;

    bool visible_ = true;
    bool enabled_ = true;
    bool hovered_ = false;
    bool pressed_ = false;
    bool focused_ = false;
};

// ---------------- Containers ----------------

class Box : public Widget {
public:
    Box(const ThemePalette* pal, Orientation orient, double spacing = 6.0, Insets padding = {});

    void set_orientation(Orientation o);
    void set_spacing(double s);
    void set_padding(const Insets& p);
    void set_cross_align(Align a);

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    Orientation orient_;
    double spacing_;
    Insets padding_;
    Align cross_align_;
};

class WrapBox : public Widget {
public:
    WrapBox(const ThemePalette* pal, double h_gap = 6.0, double v_gap = 5.0, Insets padding = {});

    void set_gaps(double h_gap, double v_gap);
    void set_padding(const Insets& p);

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    double h_gap_;
    double v_gap_;
    Insets padding_;
};

class ResponsiveGrid : public Widget {
public:
    ResponsiveGrid(const ThemePalette* pal, int max_cols = 3, double min_col_w = 275.0,
                   double h_gap = 12.0, double v_gap = 12.0, bool hero_mode = false);

    void set_fixed_cols(int cols);
    void set_gaps(double h_gap, double v_gap);
    void set_padding(const Insets& p);
    int column_count(double width) const;

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    int max_cols_;
    int fixed_cols_ = 0;
    double min_col_w_;
    double h_gap_;
    double v_gap_;
    bool hero_mode_;
    Insets padding_;
};

class Label;

class Card : public Widget {
public:
    Card(const ThemePalette* pal, const std::string& title = "",
         const std::string& subtitle = "", HeroTint tint = HeroTint::None, bool inset = false);

    Box* header_right() const { return hdr_right_; }
    Box* body() const { return body_; }
    Label* title_label() const { return title_lbl_; }
    Label* subtitle_label() const { return sub_lbl_; }

    void set_title(const std::string& title);
    void set_subtitle(const std::string& subtitle);
    void set_tint(HeroTint tint);
    void set_hero_header_style(bool hero);
    void set_padding(const Insets& p);
    void set_spacing(double s);

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    HeroTint tint_;
    bool inset_;
    bool hero_style_ = false;
    double radius_ = 15.0;
    Box* root_box_ = nullptr;
    Box* hdr_row_ = nullptr;
    Box* hdr_titles_ = nullptr;
    Box* hdr_right_ = nullptr;
    Box* body_ = nullptr;
    Label* title_lbl_ = nullptr;
    Label* sub_lbl_ = nullptr;
};

class ScrollView : public Widget {
public:
    explicit ScrollView(const ThemePalette* pal);

    void set_content(std::unique_ptr<Widget> child);
    Widget* content() const { return content_; }

    double scroll_y() const { return scroll_y_; }
    double content_height() const { return content_h_; }
    void set_scroll_y(double y);
    void scroll_by(double dy);

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    Widget* hit_test(double x, double y) override;

    bool wants_wheel() const override { return true; }
    bool on_wheel(double x, double y, double dx, double dy) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_move(double x, double y) override;
    bool on_mouse_up(double x, double y, int button) override;

private:
    Rect scrollbar_track() const;
    Rect scrollbar_thumb() const;
    double max_scroll() const;

    Widget* content_ = nullptr;
    double scroll_y_ = 0.0;
    double content_h_ = 0.0;
    bool dragging_bar_ = false;
    double drag_start_y_ = 0.0;
    double drag_start_scroll_ = 0.0;
};

class Expander : public Widget {
public:
    Expander(const ThemePalette* pal, const std::string& title, bool expanded = false);

    bool expanded() const { return expanded_; }
    void set_expanded(bool exp, bool notify = false);
    void set_title(const std::string& title);
    void set_content(std::unique_ptr<Widget> child);
    Widget* content() const { return content_; }
    void set_on_toggle(std::function<void(bool)> cb) { on_toggle_ = std::move(cb); }

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    Widget* hit_test(double x, double y) override;

    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_up(double x, double y, int button) override;

private:
    std::string title_;
    bool expanded_;
    double header_h_ = 26.0;
    double spacing_ = 6.0;
    Widget* content_ = nullptr;
    std::function<void(bool)> on_toggle_;
};

class StackBox : public Widget {
public:
    explicit StackBox(const ThemePalette* pal) : Widget(pal) {}

    Widget* add_page(const std::string& id, std::unique_ptr<Widget> page);
    void clear_pages();
    bool set_active(const std::string& id);
    const std::string& active_id() const { return active_id_; }
    Widget* page(const std::string& id) const;

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    Widget* hit_test(double x, double y) override;

private:
    struct Page {
        std::string id;
        Widget* widget = nullptr;
    };
    std::vector<Page> pages_;
    std::string active_id_;
};

class Separator : public Widget {
public:
    Separator(const ThemePalette* pal, Orientation orient = Orientation::Horizontal)
        : Widget(pal), orient_(orient) {}

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    Orientation orient_;
};

// ---------------- Controls ----------------

class Label : public Widget {
public:
    Label(const ThemePalette* pal, const std::string& text = "", double font_size = 12.5,
          bool bold = false, bool mono = false, bool muted = false);

    const std::string& text() const { return text_; }
    void set_text(const std::string& t);
    void set_font_size(double px);
    void set_bold(bool b);
    void set_mono(bool m);
    void set_muted(bool m);
    void set_ellipsize(bool e);
    void set_wrap(bool w);
    void set_align(TextAlign a);
    void set_color(const Rgba& c);
    void clear_color();

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    std::string text_;
    double font_size_;
    bool bold_;
    bool mono_;
    bool muted_;
    bool ellipsize_ = true;
    bool wrap_ = false;
    TextAlign align_ = TextAlign::Left;
    bool has_color_ = false;
    Rgba color_;
};

class Pill : public Widget {
public:
    Pill(const ThemePalette* pal, const std::string& text = "", PillKind kind = PillKind::Muted);

    const std::string& text() const { return text_; }
    PillKind kind() const { return kind_; }
    void set_pill(const std::string& text, PillKind kind);
    void set_font_size(double px);

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    std::string text_;
    PillKind kind_;
    double font_size_ = 11.0;
};

enum class ButtonVariant {
    Default,
    Primary,
    Ghost,
    Chip,
    Tile,
    Swatch,
};

class Button : public Widget {
public:
    Button(const ThemePalette* pal, const std::string& label = "",
           ButtonVariant variant = ButtonVariant::Default);

    void set_label(const std::string& s);
    const std::string& label() const { return label_; }
    void set_subtitle(const std::string& s);
    void set_variant(ButtonVariant v);
    void set_active(bool a);
    bool active() const { return active_; }
    void set_toggleable(bool t) { toggleable_ = t; }
    void set_swatch_color(const Rgba& c);
    void set_custom_colors(const Rgba& bg, const Rgba& border);
    void clear_custom_colors();
    void set_on_click(std::function<void()> cb) { on_click_ = std::move(cb); }

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_up(double x, double y, int button) override;

private:
    std::string label_;
    std::string subtitle_;
    ButtonVariant variant_;
    bool active_ = false;
    bool toggleable_ = false;
    bool has_custom_colors_ = false;
    Rgba custom_bg_;
    Rgba custom_border_;
    Rgba swatch_color_{0.2, 0.83, 1.0, 1.0};
    std::function<void()> on_click_;
};

class ColorButton : public Widget {
public:
    ColorButton(const ThemePalette* pal, const std::string& hex = "#32D4FF");

    const std::string& hex() const { return hex_; }
    void set_hex(const std::string& hex, bool notify = false);
    void set_on_change(std::function<void(const std::string&)> cb) { on_change_ = std::move(cb); }

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_up(double x, double y, int button) override;

private:
    std::string hex_;
    Rgba color_;
    std::function<void(const std::string&)> on_change_;
};

class SegmentedBar : public Widget {
public:
    SegmentedBar(const ThemePalette* pal,
                 std::vector<std::pair<std::string, std::string>> options = {},
                 bool compact = false, bool homogeneous = true);

    void set_options(const std::vector<std::pair<std::string, std::string>>& options,
                     const std::string& active_id = "");
    void set_active(const std::string& id, bool notify = false);
    const std::string& active_id() const { return active_id_; }
    void set_compact(bool c);
    void set_homogeneous(bool h);
    void set_on_change(std::function<void(const std::string&)> cb) { on_change_ = std::move(cb); }

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_move(double x, double y) override;
    bool on_mouse_up(double x, double y, int button) override;
    void on_hover_changed(bool hover) override;

private:
    int index_at(double x, double y) const;

    struct Item {
        std::string id;
        std::string label;
        Rect rect;
    };
    std::vector<Item> items_;
    std::string active_id_;
    bool compact_;
    bool homogeneous_;
    int hover_idx_ = -1;
    int press_idx_ = -1;
    std::function<void(const std::string&)> on_change_;
};

class CapsuleSlider : public Widget {
public:
    CapsuleSlider(const ThemePalette* pal, const std::string& title,
                  double min_v, double max_v, double step_v = 1.0,
                  CapsuleTone tone = CapsuleTone::Accent);

    void set_range(double min_v, double max_v, double step_v = 1.0);
    // Write-only controls can start without a known value. The first click
    // at the minimum must still count as an explicit selection.
    void set_unset() { unset_ = true; value_ = min_v_; set_value_text("—"); }
    void set_value(double v, bool notify = false);
    double value() const { return value_; }
    bool is_dragging() const { return dragging_; }

    void set_title(const std::string& title);
    void set_value_text(const std::string& txt);
    void set_tone(CapsuleTone tone);
    void set_custom_gradient(const Rgba& left, const Rgba& right);
    void clear_custom_gradient();
    void set_on_change(std::function<void(double)> cb) { on_change_ = std::move(cb); }

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_move(double x, double y) override;
    bool on_mouse_up(double x, double y, int button) override;

private:
    void set_from_x(double x);

    std::string title_;
    std::string value_text_;
    double min_v_;
    double max_v_;
    double step_v_;
    double value_;
    CapsuleTone tone_;
    bool has_custom_grad_ = false;
    Rgba grad_l_;
    Rgba grad_r_;
    bool unset_ = false;
    bool dragging_ = false;
    std::function<void(double)> on_change_;
};

class SwitchToggle : public Widget {
public:
    SwitchToggle(const ThemePalette* pal, bool active = false);

    bool active() const { return active_; }
    void set_active(bool active, bool notify = false);
    void set_on_toggle(std::function<void(bool)> cb) { on_toggle_ = std::move(cb); }

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_up(double x, double y, int button) override;

private:
    bool active_;
    std::function<void(bool)> on_toggle_;
};

class Stepper : public Widget {
public:
    Stepper(const ThemePalette* pal, int min_v, int max_v, int step_v = 1, int value = 0);
    ~Stepper() override;

    int value() const { return value_; }
    void set_range(int min_v, int max_v, int step_v = 1);
    void set_value(int v, bool notify = false);
    void set_suffix(const std::string& suffix);
    void set_on_change(std::function<void(int)> cb) { on_change_ = std::move(cb); }

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool accepts_focus() const override { return is_effectively_enabled(); }
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_move(double x, double y) override;
    bool on_mouse_up(double x, double y, int button) override;
    bool on_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) override;
    void on_hover_changed(bool hover) override;

private:
    void step_by(int delta);
    void stop_repeat();
    int hit_zone(double x) const; // -1 = minus, 0 = middle, +1 = plus

    int min_v_;
    int max_v_;
    int step_v_;
    int value_;
    std::string suffix_;
    int hover_zone_ = 0;
    int press_zone_ = 0;
    uint64_t repeat_timer_ = 0;
    bool repeating_ = false;
    std::function<void(int)> on_change_;
};

class Dropdown : public Widget {
public:
    explicit Dropdown(const ThemePalette* pal);

    void set_items(const std::vector<std::pair<std::string, std::string>>& items);
    void set_selected(const std::string& id, bool notify = false);
    void set_selected_index(int idx, bool notify = false);
    const std::string& selected_id() const { return selected_id_; }
    int selected_index() const;
    const std::vector<std::pair<std::string, std::string>>& items() const { return items_; }
    void set_on_change(std::function<void(const std::string&)> cb) { on_change_ = std::move(cb); }

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_up(double x, double y, int button) override;

private:
    std::string selected_label() const;

    std::vector<std::pair<std::string, std::string>> items_;
    std::string selected_id_;
    std::function<void(const std::string&)> on_change_;
};

class TextInput : public Widget {
public:
    TextInput(const ThemePalette* pal, const std::string& placeholder = "");

    const std::string& text() const { return text_; }
    void set_text(const std::string& s, bool notify = false);
    void set_placeholder(const std::string& p);
    void set_width_chars(int n);
    void set_mono(bool m);
    void set_on_change(std::function<void(const std::string&)> cb) { on_change_ = std::move(cb); }
    void set_on_submit(std::function<void(const std::string&)> cb) { on_submit_ = std::move(cb); }

    void select_all();

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool accepts_focus() const override { return is_effectively_enabled(); }
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_move(double x, double y) override;
    bool on_mouse_up(double x, double y, int button) override;
    bool on_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) override;
    void on_focus_changed(bool focus) override;

private:
    void delete_selection();
    void insert_utf8(const std::string& s);
    void ensure_caret_visible(double inner_w);
    size_t caret_from_x(double x) const;

    std::string text_;
    std::string placeholder_;
    int width_chars_ = 12;
    bool mono_ = false;
    size_t caret_ = 0;
    size_t sel_anchor_ = 0;
    double scroll_x_ = 0.0;
    bool dragging_ = false;
    std::function<void(const std::string&)> on_change_;
    std::function<void(const std::string&)> on_submit_;
};

class HexTextView : public Widget {
public:
    explicit HexTextView(const ThemePalette* pal, double pref_h = 120.0);

    void set_text(const std::string& s);
    const std::string& text() const { return text_; }

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool wants_wheel() const override { return max_scroll() > 0.5; }
    bool accepts_focus() const override { return true; }
    bool on_wheel(double x, double y, double dx, double dy) override;
    bool on_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) override;

private:
    double max_scroll() const;

    std::string text_;
    std::vector<std::string> lines_;
    double pref_h_;
    double scroll_y_ = 0.0;
    double line_h_ = 15.0;
};

// ---------------- Window Chrome & Shared Overlays ----------------

class HeaderBar : public Widget {
public:
    explicit HeaderBar(const ThemePalette* pal);

    Pill* status_pill() const { return status_pill_; }
    SegmentedBar* mode_seg() const { return mode_seg_; }
    Button* btn_min() const { return btn_min_; }
    Button* btn_theme() const { return btn_theme_; }
    Button* btn_lang() const { return btn_lang_; }
    Button* btn_close() const { return btn_close_; }

    Size measure(double avail_w, double avail_h) override;
    void layout(const Rect& rect) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;

private:
    Label* title_lbl_ = nullptr;
    Pill* status_pill_ = nullptr;
    SegmentedBar* mode_seg_ = nullptr;
    Button* btn_min_ = nullptr;
    Button* btn_theme_ = nullptr;
    Button* btn_lang_ = nullptr;
    Button* btn_close_ = nullptr;
};

class DropdownOverlay : public Widget {
public:
    explicit DropdownOverlay(const ThemePalette* pal);

    void open(const Rect& anchor,
              const std::vector<std::pair<std::string, std::string>>& items,
              const std::string& selected_id,
              std::function<void(const std::string&)> on_select);
    void close();
    bool is_open() const { return visible(); }

    void layout_in_window(double win_w, double win_h);
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool wants_wheel() const override { return true; }
    bool on_wheel(double x, double y, double dx, double dy) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_move(double x, double y) override;
    bool on_mouse_up(double x, double y, int button) override;
    bool on_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) override;

private:
    int item_at(double x, double y) const;
    double max_scroll() const;

    Rect anchor_;
    std::vector<std::pair<std::string, std::string>> items_;
    std::string selected_id_;
    std::function<void(const std::string&)> on_select_;
    double item_h_ = 28.0;
    double pad_ = 4.0;
    double scroll_y_ = 0.0;
    int hover_idx_ = -1;
};

class ColorPopup : public Widget {
public:
    explicit ColorPopup(const ThemePalette* pal);

    void open(const Rect& anchor, const std::string& hex,
              std::function<void(const std::string&)> on_change);
    void close();
    bool is_open() const { return visible(); }

    void layout_in_window(double win_w, double win_h);
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) override;

private:
    void set_rgb_from_hex(const std::string& hex, bool notify);
    void sync_from_rgb(bool notify);

    Rect anchor_;
    Box* root_box_ = nullptr;
    Widget* preview_swatch_ = nullptr;
    TextInput* hex_input_ = nullptr;
    CapsuleSlider* slider_r_ = nullptr;
    CapsuleSlider* slider_g_ = nullptr;
    CapsuleSlider* slider_b_ = nullptr;
    bool syncing_ = false;
    std::string current_hex_ = "#32D4FF";
    std::function<void(const std::string&)> on_change_;
};

class PboCorePopup : public Widget {
public:
    explicit PboCorePopup(const ThemePalette* pal);

    void open(const Rect& anchor, int core_idx, int value,
              std::function<void(int)> on_change);
    void close();
    bool is_open() const { return visible(); }

    void layout_in_window(double win_w, double win_h);
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) override;

private:
    Rect anchor_;
    Box* root_box_ = nullptr;
    Label* title_lbl_ = nullptr;
    Stepper* stepper_ = nullptr;
    std::function<void(int)> on_change_;
};

class ToastOverlay : public Widget {
public:
    explicit ToastOverlay(const ThemePalette* pal);

    void show(const std::string& msg, bool is_error);
    void hide();

    void layout_in_window(double win_w, double win_h);
    void paint(cairo_t* cr, const Rect& dirty) override;
    Widget* hit_test(double, double) override { return nullptr; }

private:
    std::string text_;
    bool error_ = false;
};

class WindowRoot {
public:
    WindowRoot(const ThemePalette* pal, WindowBackend* backend = nullptr);
    ~WindowRoot();

    WindowRoot(const WindowRoot&) = delete;
    WindowRoot& operator=(const WindowRoot&) = delete;

    WindowBackend* backend() const { return backend_; }
    const ThemePalette* palette() const { return pal_; }
    HeaderBar* header() const { return header_; }

    void set_content(std::unique_ptr<Widget> content);
    Widget* content() const { return content_slot_->children().empty() ? nullptr : content_slot_->children().front().get(); }

    void set_key_handler(std::function<bool(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed)> cb) {
        on_global_key_ = std::move(cb);
    }

    void show_dropdown(Widget* anchor,
                       const std::vector<std::pair<std::string, std::string>>& items,
                       const std::string& selected_id,
                       std::function<void(const std::string&)> on_select);
    void show_context_menu(const Rect& anchor_rect,
                           const std::vector<std::pair<std::string, std::string>>& items,
                           const std::string& selected_id,
                           std::function<void(const std::string&)> on_select);
    void show_color_popup(Widget* anchor, const std::string& hex,
                          std::function<void(const std::string&)> on_change);
    void show_pbo_popup(Widget* anchor, int core_idx, int value,
                        std::function<void(int)> on_change);
    void close_popups();

    void show_toast(const std::string& msg, bool is_error = false, int duration_ms = 3600);
    void hide_toast();

    void invalidate_rect(const Rect& r);
    void invalidate_layout();
    void relayout_now();
    void paint_now(cairo_t* cr, int w, int h);

    void set_focus(Widget* w);
    Widget* focused() const { return focused_; }
    void detach_widget(Widget* w);

    // Event handlers (hooked into WindowBackend, also callable directly in tests)
    void handle_draw(cairo_t* cr, int w, int h, double scale);
    void handle_resize(int w, int h, double scale);
    void handle_pointer_move(double x, double y);
    void handle_pointer_button(double x, double y, int button, bool pressed, uint32_t serial);
    void handle_pointer_leave();
    void handle_scroll(double x, double y, double dx, double dy);
    void handle_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed);
    void handle_focus(bool focused);

private:
    ResizeEdge detect_resize_edge(double x, double y) const;
    CursorShape cursor_for_edge(ResizeEdge edge) const;
    Widget* active_popup() const;
    Widget* hit_test_tree(double x, double y) const;
    void update_hover(double x, double y);

    bool destroying_ = false;
    const ThemePalette* pal_ = nullptr;
    WindowBackend* backend_ = nullptr;

    Widget* hovered_ = nullptr;
    Widget* captured_ = nullptr;
    Widget* focused_ = nullptr;

    std::unique_ptr<Box> root_box_;
    HeaderBar* header_ = nullptr;
    Box* content_slot_ = nullptr;

    std::unique_ptr<DropdownOverlay> dropdown_overlay_;
    std::unique_ptr<ColorPopup> color_popup_;
    std::unique_ptr<PboCorePopup> pbo_popup_;
    std::unique_ptr<ToastOverlay> toast_overlay_;

    double width_ = 460.0;
    double height_ = 740.0;
    bool needs_layout_ = true;
    uint64_t toast_timer_ = 0;
    std::function<bool(uint32_t, uint32_t, const std::string&, bool)> on_global_key_;
};

// Convenience helper matching GTK4 make_kv_row ergonomics
template <typename T>
T* add_kv_row(Box* parent, const ThemePalette* pal, const std::string& key_text,
              std::unique_ptr<T> right_widget, Box** out_row = nullptr) {
    auto* row = parent->add<Box>(pal, Orientation::Horizontal, 10.0);
    row->set_cross_align(Align::Center);
    if (out_row) *out_row = row;
    auto* lbl = row->add<Label>(pal, key_text, 11.5, false, false, true);
    lbl->set_flex_grow(1.0);
    lbl->set_ellipsize(true);
    T* raw = right_widget.get();
    if (right_widget) {
        row->add_child(std::move(right_widget));
    }
    return raw;
}

} // namespace rc
