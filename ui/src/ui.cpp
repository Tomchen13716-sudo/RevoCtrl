#include "ui.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace rc {

namespace {

size_t utf8_prev(const std::string& s, size_t pos) {
    if (pos == 0) return 0;
    size_t p = std::min(pos, s.size());
    --p;
    while (p > 0 && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) {
        --p;
    }
    return p;
}

size_t utf8_next(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    size_t p = pos + 1;
    while (p < s.size() && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) {
        ++p;
    }
    return p;
}

bool is_printable_utf8(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7F) return false;
    }
    return true;
}

double align_offset(double space, double size, Align a) {
    if (space <= size) return 0.0;
    switch (a) {
    case Align::Center: return (space - size) * 0.5;
    case Align::End:    return space - size;
    case Align::Start:
    case Align::Stretch:
    default:            return 0.0;
    }
}

Rect clamp_popup_rect(const Rect& anchor, double pw, double ph, double win_w, double win_h) {
    constexpr double pad = 8.0;
    double x = anchor.x;
    double y = anchor.y + anchor.h + 4.0;
    if (y + ph > win_h - pad && anchor.y - 4.0 - ph >= pad) {
        y = anchor.y - 4.0 - ph;
    }
    if (x + pw > win_w - pad) x = win_w - pad - pw;
    if (x < pad) x = pad;
    if (y + ph > win_h - pad) y = std::max(pad, win_h - pad - ph);
    return {x, y, std::min(pw, std::max(40.0, win_w - 2 * pad)), std::min(ph, std::max(40.0, win_h - 2 * pad))};
}

class ColorPreviewBox : public Widget {
public:
    explicit ColorPreviewBox(const ThemePalette* pal) : Widget(pal) {
        set_fixed_size(26.0, 26.0);
    }
    void set_color(const Rgba& c) {
        color_ = c;
        invalidate();
    }
    Size measure(double, double) override { return clamp_size({26.0, 26.0}); }
    void paint(cairo_t* cr, const Rect&) override {
        fill_rounded(cr, bounds_, 7.0, color_);
        stroke_rounded(cr, bounds_, 7.0, 1.5, pal_->popup_border);
    }
private:
    Rgba color_{0.2, 0.83, 1.0, 1.0};
};

} // namespace

// ---------------- Widget Base ----------------

Widget::~Widget() {
    if (root_) {
        root_->detach_widget(this);
    }
}

void Widget::set_visible(bool v) {
    if (visible_ == v) return;
    visible_ = v;
    invalidate_layout();
}

void Widget::set_enabled(bool e) {
    if (enabled_ == e) return;
    enabled_ = e;
    invalidate();
}

bool Widget::is_effectively_enabled() const {
    for (const Widget* w = this; w; w = w->parent_) {
        if (!w->enabled_ || !w->visible_) return false;
    }
    return true;
}

void Widget::set_flex_grow(double g) {
    if (flex_grow_ == g) return;
    flex_grow_ = g;
    invalidate_layout();
}

void Widget::set_align_h(Align a) {
    if (align_h_ == a) return;
    align_h_ = a;
    invalidate_layout();
}

void Widget::set_align_v(Align a) {
    if (align_v_ == a) return;
    align_v_ = a;
    invalidate_layout();
}

void Widget::set_min_size(double w, double h) {
    min_w_ = w;
    min_h_ = h;
    invalidate_layout();
}

void Widget::set_fixed_size(double w, double h) {
    fixed_w_ = w;
    fixed_h_ = h;
    invalidate_layout();
}

void Widget::set_margin(const Insets& m) {
    margin_ = m;
    invalidate_layout();
}

void Widget::set_root_recursive(WindowRoot* r) {
    root_ = r;
    for (auto& ch : children_) {
        if (ch) ch->set_root_recursive(r);
    }
}

Widget* Widget::add_child(std::unique_ptr<Widget> child) {
    if (!child) return nullptr;
    Widget* raw = child.get();
    raw->parent_ = this;
    raw->set_root_recursive(root_);
    children_.push_back(std::move(child));
    invalidate_layout();
    return raw;
}

bool Widget::remove_child(Widget* child) {
    for (auto it = children_.begin(); it != children_.end(); ++it) {
        if (it->get() == child) {
            children_.erase(it);
            invalidate_layout();
            return true;
        }
    }
    return false;
}

void Widget::clear_children() {
    if (children_.empty()) return;
    children_.clear();
    invalidate_layout();
}

void Widget::invalidate() {
    if (root_ && !bounds_.empty()) {
        root_->invalidate_rect(bounds_);
    } else if (root_) {
        root_->invalidate_layout();
    }
}

void Widget::invalidate_layout() {
    if (root_) {
        root_->invalidate_layout();
    }
}

Size Widget::clamp_size(Size s) const {
    double w = fixed_w_ >= 0.0 ? fixed_w_ : std::max(min_w_, s.w);
    double h = fixed_h_ >= 0.0 ? fixed_h_ : std::max(min_h_, s.h);
    return {w, h};
}

Size Widget::measure(double avail_w, double avail_h) {
    (void)avail_w;
    (void)avail_h;
    return clamp_size({0.0, 0.0});
}

void Widget::layout(const Rect& rect) {
    bounds_ = rect;
}

void Widget::paint(cairo_t* cr, const Rect& dirty) {
    for (auto& ch : children_) {
        if (!ch || !ch->visible()) continue;
        if (!dirty.empty() && ch->bounds().intersected(dirty).empty()) continue;
        ch->paint(cr, dirty);
    }
}

Widget* Widget::hit_test(double x, double y) {
    if (!visible_ || !bounds_.contains(x, y)) return nullptr;
    for (auto it = children_.rbegin(); it != children_.rend(); ++it) {
        if (!(*it)) continue;
        if (Widget* hit = (*it)->hit_test(x, y)) {
            return hit;
        }
    }
    return this;
}

// ---------------- Box ----------------

Box::Box(const ThemePalette* pal, Orientation orient, double spacing, Insets padding)
    : Widget(pal),
      orient_(orient),
      spacing_(spacing),
      padding_(padding),
      cross_align_(orient == Orientation::Horizontal ? Align::Center : Align::Stretch) {}

void Box::set_orientation(Orientation o) {
    orient_ = o;
    invalidate_layout();
}

void Box::set_spacing(double s) {
    spacing_ = s;
    invalidate_layout();
}

void Box::set_padding(const Insets& p) {
    padding_ = p;
    invalidate_layout();
}

void Box::set_cross_align(Align a) {
    cross_align_ = a;
    invalidate_layout();
}

Size Box::measure(double avail_w, double avail_h) {
    double iw = std::max(0.0, avail_w - padding_.l - padding_.r);
    double ih = std::max(0.0, avail_h - padding_.t - padding_.b);

    std::vector<Widget*> vis;
    vis.reserve(children_.size());
    for (auto& ch : children_) {
        if (ch && ch->visible()) vis.push_back(ch.get());
    }
    if (vis.empty()) {
        return clamp_size({padding_.l + padding_.r, padding_.t + padding_.b});
    }

    if (orient_ == Orientation::Horizontal) {
        double gaps = spacing_ * static_cast<double>(vis.size() - 1);
        double fixed_w = 0.0;
        double flex_sum = 0.0;
        double max_h = 0.0;
        std::vector<Size> sizes(vis.size());

        for (size_t i = 0; i < vis.size(); ++i) {
            const auto& m = vis[i]->margin();
            if (vis[i]->flex_grow() <= 0.0) {
                sizes[i] = vis[i]->measure(std::max(0.0, iw - m.l - m.r), std::max(0.0, ih - m.t - m.b));
                fixed_w += sizes[i].w + m.l + m.r;
                max_h = std::max(max_h, sizes[i].h + m.t + m.b);
            } else {
                flex_sum += vis[i]->flex_grow();
                fixed_w += m.l + m.r;
            }
        }
        double rem = std::max(0.0, iw - fixed_w - gaps);
        double total_w = fixed_w + gaps;
        if (flex_sum > 0.0) {
            for (size_t i = 0; i < vis.size(); ++i) {
                if (vis[i]->flex_grow() <= 0.0) continue;
                const auto& m = vis[i]->margin();
                double share = rem * (vis[i]->flex_grow() / flex_sum);
                sizes[i] = vis[i]->measure(std::max(0.0, share), std::max(0.0, ih - m.t - m.b));
                total_w += sizes[i].w;
                max_h = std::max(max_h, sizes[i].h + m.t + m.b);
            }
        }
        return clamp_size({total_w + padding_.l + padding_.r, max_h + padding_.t + padding_.b});
    }

    // Vertical
    double gaps = spacing_ * static_cast<double>(vis.size() - 1);
    double max_w = 0.0;
    double total_h = gaps;
    for (Widget* ch : vis) {
        const auto& m = ch->margin();
        Size s = ch->measure(std::max(0.0, iw - m.l - m.r), ih);
        max_w = std::max(max_w, s.w + m.l + m.r);
        total_h += s.h + m.t + m.b;
    }
    return clamp_size({max_w + padding_.l + padding_.r, total_h + padding_.t + padding_.b});
}

void Box::layout(const Rect& rect) {
    bounds_ = rect;
    double ix = rect.x + padding_.l;
    double iy = rect.y + padding_.t;
    double iw = std::max(0.0, rect.w - padding_.l - padding_.r);
    double ih = std::max(0.0, rect.h - padding_.t - padding_.b);

    std::vector<Widget*> vis;
    vis.reserve(children_.size());
    for (auto& ch : children_) {
        if (ch && ch->visible()) vis.push_back(ch.get());
    }
    if (vis.empty()) return;

    double gaps = spacing_ * static_cast<double>(vis.size() - 1);

    if (orient_ == Orientation::Horizontal) {
        std::vector<Size> sizes(vis.size());
        double fixed_sum = 0.0;
        double flex_sum = 0.0;
        for (size_t i = 0; i < vis.size(); ++i) {
            const auto& m = vis[i]->margin();
            if (vis[i]->flex_grow() <= 0.0) {
                sizes[i] = vis[i]->measure(std::max(0.0, iw - m.l - m.r), std::max(0.0, ih - m.t - m.b));
                fixed_sum += sizes[i].w + m.l + m.r;
            } else {
                flex_sum += vis[i]->flex_grow();
                fixed_sum += m.l + m.r;
            }
        }
        double rem = std::max(0.0, iw - fixed_sum - gaps);
        double x = ix;
        for (size_t i = 0; i < vis.size(); ++i) {
            Widget* ch = vis[i];
            const auto& m = ch->margin();
            double cw = (ch->flex_grow() > 0.0 && flex_sum > 0.0)
                ? (rem * (ch->flex_grow() / flex_sum))
                : sizes[i].w;
            if (ch->flex_grow() > 0.0) {
                sizes[i] = ch->measure(std::max(0.0, cw), std::max(0.0, ih - m.t - m.b));
            }
            Align va = (ch->align_v() != Align::Stretch) ? ch->align_v() : cross_align_;
            double avail_ch = std::max(0.0, ih - m.t - m.b);
            double ch_h = (va == Align::Stretch && ch->fixed_h() < 0.0) ? avail_ch : std::min(avail_ch, sizes[i].h);
            double cy = iy + m.t + align_offset(avail_ch, ch_h, va);
            ch->layout({x + m.l, cy, std::max(0.0, cw), std::max(0.0, ch_h)});
            x += m.l + cw + m.r + spacing_;
        }
        return;
    }

    // Vertical
    std::vector<Size> sizes(vis.size());
    double fixed_sum = 0.0;
    double flex_sum = 0.0;
    for (size_t i = 0; i < vis.size(); ++i) {
        const auto& m = vis[i]->margin();
        if (vis[i]->flex_grow() <= 0.0) {
            sizes[i] = vis[i]->measure(std::max(0.0, iw - m.l - m.r), std::max(0.0, ih - m.t - m.b));
            fixed_sum += sizes[i].h + m.t + m.b;
        } else {
            flex_sum += vis[i]->flex_grow();
            fixed_sum += m.t + m.b;
        }
    }
    double rem = std::max(0.0, ih - fixed_sum - gaps);
    double y = iy;
    for (size_t i = 0; i < vis.size(); ++i) {
        Widget* ch = vis[i];
        const auto& m = ch->margin();
        double ch_h = (ch->flex_grow() > 0.0 && flex_sum > 0.0)
            ? (rem * (ch->flex_grow() / flex_sum))
            : sizes[i].h;
        Align ha = (ch->align_h() != Align::Stretch) ? ch->align_h() : cross_align_;
        double avail_cw = std::max(0.0, iw - m.l - m.r);
        double cw = (ha == Align::Stretch && ch->fixed_w() < 0.0) ? avail_cw : std::min(avail_cw, sizes[i].w);
        if (ch->flex_grow() > 0.0 && ha != Align::Stretch && ch->fixed_w() < 0.0) {
            cw = avail_cw;
        }
        double cx = ix + m.l + align_offset(avail_cw, cw, ha);
        ch->layout({cx, y + m.t, std::max(0.0, cw), std::max(0.0, ch_h)});
        y += m.t + ch_h + m.b + spacing_;
    }
}

void Box::paint(cairo_t* cr, const Rect& dirty) {
    Widget::paint(cr, dirty);
}

// ---------------- WrapBox ----------------

WrapBox::WrapBox(const ThemePalette* pal, double h_gap, double v_gap, Insets padding)
    : Widget(pal), h_gap_(h_gap), v_gap_(v_gap), padding_(padding) {}

void WrapBox::set_gaps(double h_gap, double v_gap) {
    h_gap_ = h_gap;
    v_gap_ = v_gap;
    invalidate_layout();
}

void WrapBox::set_padding(const Insets& p) {
    padding_ = p;
    invalidate_layout();
}

Size WrapBox::measure(double avail_w, double avail_h) {
    double iw = std::max(1.0, avail_w - padding_.l - padding_.r);
    double ih = std::max(0.0, avail_h - padding_.t - padding_.b);
    double x = 0.0;
    double y = 0.0;
    double row_h = 0.0;
    double max_x = 0.0;

    for (auto& ch : children_) {
        if (!ch || !ch->visible()) continue;
        Size s = ch->measure(iw, ih);
        double cw = std::min(s.w, iw);
        if (cw != s.w) s = ch->measure(cw, ih);
        if (x > 0.0 && x + cw > iw) {
            max_x = std::max(max_x, x - h_gap_);
            y += row_h + v_gap_;
            x = 0.0;
            row_h = 0.0;
        }
        x += cw + h_gap_;
        row_h = std::max(row_h, s.h);
    }
    if (x > 0.0) max_x = std::max(max_x, x - h_gap_);
    return clamp_size({max_x + padding_.l + padding_.r, y + row_h + padding_.t + padding_.b});
}

void WrapBox::layout(const Rect& rect) {
    bounds_ = rect;
    double ix = rect.x + padding_.l;
    double iy = rect.y + padding_.t;
    double iw = std::max(1.0, rect.w - padding_.l - padding_.r);

    struct Item { Widget* w; double cw; double ch; };
    std::vector<Item> row;
    double x = 0.0;
    double y = iy;
    double row_h = 0.0;

    auto flush = [&]() {
        double rx = ix;
        for (const auto& it : row) {
            double cy = y + std::max(0.0, (row_h - it.ch) * 0.5);
            it.w->layout({rx, cy, it.cw, it.ch});
            rx += it.cw + h_gap_;
        }
        if (!row.empty()) y += row_h + v_gap_;
        row.clear();
        x = 0.0;
        row_h = 0.0;
    };

    for (auto& ch : children_) {
        if (!ch || !ch->visible()) continue;
        Size s = ch->measure(iw, rect.h);
        double cw = std::min(s.w, iw);
        if (cw != s.w) s = ch->measure(cw, rect.h);
        if (x > 0.0 && x + cw > iw) flush();
        row.push_back({ch.get(), cw, s.h});
        x += cw + h_gap_;
        row_h = std::max(row_h, s.h);
    }
    flush();
}

void WrapBox::paint(cairo_t* cr, const Rect& dirty) {
    Widget::paint(cr, dirty);
}

// ---------------- ResponsiveGrid ----------------

ResponsiveGrid::ResponsiveGrid(const ThemePalette* pal, int max_cols, double min_col_w,
                               double h_gap, double v_gap, bool hero_mode)
    : Widget(pal),
      max_cols_(std::max(1, max_cols)),
      min_col_w_(std::max(10.0, min_col_w)),
      h_gap_(h_gap),
      v_gap_(v_gap),
      hero_mode_(hero_mode) {}

void ResponsiveGrid::set_fixed_cols(int cols) {
    fixed_cols_ = std::max(0, cols);
    invalidate_layout();
}

void ResponsiveGrid::set_gaps(double h_gap, double v_gap) {
    h_gap_ = h_gap;
    v_gap_ = v_gap;
    invalidate_layout();
}

void ResponsiveGrid::set_padding(const Insets& p) {
    padding_ = p;
    invalidate_layout();
}

int ResponsiveGrid::column_count(double width) const {
    if (fixed_cols_ > 0) return fixed_cols_;
    if (width <= 0.0) return max_cols_;
    if (hero_mode_ && max_cols_ == 4) {
        if (width >= 4.0 * min_col_w_ + 3.0 * h_gap_) return 4;
        if (width >= 2.0 * min_col_w_ + h_gap_) return 2;
        return 1;
    }
    int c = static_cast<int>((width + h_gap_) / std::max(1.0, min_col_w_ + h_gap_));
    return std::clamp(c, 1, max_cols_);
}

Size ResponsiveGrid::measure(double avail_w, double avail_h) {
    double iw = std::max(1.0, avail_w - padding_.l - padding_.r);
    std::vector<Widget*> kids;
    for (auto& ch : children_) {
        if (ch && ch->visible()) kids.push_back(ch.get());
    }
    if (kids.empty()) return clamp_size({padding_.l + padding_.r, padding_.t + padding_.b});

    int cols = column_count(iw);
    double cw = std::max(1.0, (iw - (cols - 1) * h_gap_) / cols);
    int rows = (static_cast<int>(kids.size()) + cols - 1) / cols;
    double total_h = 0.0;
    for (int r = 0; r < rows; ++r) {
        double rh = 0.0;
        for (int c = 0; c < cols; ++c) {
            size_t idx = static_cast<size_t>(r * cols + c);
            if (idx >= kids.size()) break;
            Size s = kids[idx]->measure(cw, avail_h);
            rh = std::max(rh, s.h);
        }
        if (r > 0) total_h += v_gap_;
        total_h += rh;
    }
    return clamp_size({avail_w, total_h + padding_.t + padding_.b});
}

void ResponsiveGrid::layout(const Rect& rect) {
    bounds_ = rect;
    double ix = rect.x + padding_.l;
    double iy = rect.y + padding_.t;
    double iw = std::max(1.0, rect.w - padding_.l - padding_.r);

    std::vector<Widget*> kids;
    for (auto& ch : children_) {
        if (ch && ch->visible()) kids.push_back(ch.get());
    }
    if (kids.empty()) return;

    int cols = column_count(iw);
    double cw = std::max(1.0, (iw - (cols - 1) * h_gap_) / cols);
    int rows = (static_cast<int>(kids.size()) + cols - 1) / cols;
    double y = iy;
    for (int r = 0; r < rows; ++r) {
        double rh = 0.0;
        for (int c = 0; c < cols; ++c) {
            size_t idx = static_cast<size_t>(r * cols + c);
            if (idx >= kids.size()) break;
            rh = std::max(rh, kids[idx]->measure(cw, rect.h).h);
        }
        double x = ix;
        for (int c = 0; c < cols; ++c) {
            size_t idx = static_cast<size_t>(r * cols + c);
            if (idx >= kids.size()) break;
            kids[idx]->layout({x, y, cw, rh});
            x += cw + h_gap_;
        }
        y += rh + v_gap_;
    }
}

void ResponsiveGrid::paint(cairo_t* cr, const Rect& dirty) {
    Widget::paint(cr, dirty);
}

// ---------------- Card ----------------

Card::Card(const ThemePalette* pal, const std::string& title,
           const std::string& subtitle, HeroTint tint, bool inset)
    : Widget(pal), tint_(tint), inset_(inset), radius_(inset ? 12.0 : 15.0) {
    Insets pad = inset ? Insets(9.0, 6.0, 9.0, 6.0)
                       : (tint != HeroTint::None ? Insets(11.0, 9.0, 11.0, 9.0)
                                                 : Insets(12.0, 10.0, 12.0, 10.0));
    root_box_ = add<Box>(pal, Orientation::Vertical, inset ? 6.0 : 8.0, pad);

    hdr_row_ = root_box_->add<Box>(pal, Orientation::Horizontal, 8.0);
    hdr_row_->set_cross_align(Align::Center);
    hdr_titles_ = hdr_row_->add<Box>(pal, Orientation::Vertical, 2.0);
    hdr_titles_->set_flex_grow(1.0);

    title_lbl_ = hdr_titles_->add<Label>(pal, title, 13.5, true, false, false);
    title_lbl_->set_visible(!title.empty());

    sub_lbl_ = hdr_titles_->add<Label>(pal, subtitle, 11.0, false, false, true);
    sub_lbl_->set_visible(!subtitle.empty());

    hdr_right_ = hdr_row_->add<Box>(pal, Orientation::Horizontal, 6.0);
    hdr_right_->set_cross_align(Align::Center);

    body_ = root_box_->add<Box>(pal, Orientation::Vertical, 8.0);
    body_->set_flex_grow(1.0);
}

void Card::set_title(const std::string& title) {
    title_lbl_->set_text(title);
    title_lbl_->set_visible(!title.empty());
}

void Card::set_subtitle(const std::string& subtitle) {
    sub_lbl_->set_text(subtitle);
    sub_lbl_->set_visible(!subtitle.empty());
}

void Card::set_tint(HeroTint tint) {
    tint_ = tint;
    invalidate();
}

void Card::set_hero_header_style(bool hero) {
    hero_style_ = hero;
    if (hero) {
        title_lbl_->set_font_size(10.5);
        title_lbl_->set_bold(true);
        title_lbl_->set_muted(true);
    } else {
        title_lbl_->set_font_size(13.5);
        title_lbl_->set_bold(true);
        title_lbl_->set_muted(false);
    }
}

void Card::set_padding(const Insets& p) {
    root_box_->set_padding(p);
}

void Card::set_spacing(double s) {
    root_box_->set_spacing(s);
    body_->set_spacing(s);
}

Size Card::measure(double avail_w, double avail_h) {
    bool has_right = false;
    for (auto& ch : hdr_right_->children()) {
        if (ch && ch->visible()) { has_right = true; break; }
    }
    bool show_hdr = title_lbl_->visible() || sub_lbl_->visible() || has_right;
    hdr_row_->set_visible_quiet(show_hdr);
    hdr_titles_->set_visible_quiet(title_lbl_->visible() || sub_lbl_->visible());
    hdr_right_->set_visible_quiet(has_right);
    return clamp_size(root_box_->measure(avail_w, avail_h));
}

void Card::layout(const Rect& rect) {
    bounds_ = rect;
    root_box_->layout(rect);
}

void Card::paint(cairo_t* cr, const Rect& dirty) {
    draw_card(cr, *pal_, bounds_, tint_, inset_, radius_);
    Widget::paint(cr, dirty);
}

// ---------------- ScrollView ----------------

ScrollView::ScrollView(const ThemePalette* pal) : Widget(pal) {
    set_flex_grow(1.0);
}

void ScrollView::set_content(std::unique_ptr<Widget> child) {
    clear_children();
    content_ = add_child(std::move(child));
    scroll_y_ = 0.0;
    invalidate_layout();
}

double ScrollView::max_scroll() const {
    return std::max(0.0, content_h_ - bounds_.h);
}

void ScrollView::set_scroll_y(double y) {
    double clamped = std::clamp(y, 0.0, max_scroll());
    if (std::abs(clamped - scroll_y_) < 0.1) return;
    scroll_y_ = clamped;
    if (content_ && !bounds_.empty()) {
        content_->layout({bounds_.x, bounds_.y - scroll_y_, bounds_.w, std::max(bounds_.h, content_h_)});
    }
    invalidate();
}

void ScrollView::scroll_by(double dy) {
    set_scroll_y(scroll_y_ + dy);
}

Size ScrollView::measure(double avail_w, double avail_h) {
    if (!content_ || !content_->visible()) {
        content_h_ = 0.0;
        return clamp_size({0.0, 0.0});
    }
    Size cs = content_->measure(avail_w, 1e6);
    content_h_ = cs.h;
    return clamp_size({std::min(avail_w, cs.w), std::min(avail_h, cs.h)});
}

void ScrollView::layout(const Rect& rect) {
    bounds_ = rect;
    if (!content_ || !content_->visible()) {
        content_h_ = 0.0;
        scroll_y_ = 0.0;
        return;
    }
    Size cs = content_->measure(rect.w, 1e6);
    content_h_ = cs.h;
    scroll_y_ = std::clamp(scroll_y_, 0.0, max_scroll());
    content_->layout({rect.x, rect.y - scroll_y_, rect.w, std::max(rect.h, content_h_)});
}

Rect ScrollView::scrollbar_track() const {
    return {bounds_.x + bounds_.w - 9.0, bounds_.y + 4.0, 6.0, std::max(0.0, bounds_.h - 8.0)};
}

Rect ScrollView::scrollbar_thumb() const {
    double ms = max_scroll();
    if (ms <= 0.5 || bounds_.h <= 0.0 || content_h_ <= 0.0) return {};
    Rect tr = scrollbar_track();
    double th = std::clamp(tr.h * (bounds_.h / content_h_), 24.0, tr.h);
    double ty = tr.y + (scroll_y_ / ms) * std::max(0.0, tr.h - th);
    return {tr.x, ty, tr.w, th};
}

void ScrollView::paint(cairo_t* cr, const Rect& dirty) {
    if (bounds_.empty()) return;
    cairo_save(cr);
    cairo_rectangle(cr, bounds_.x, bounds_.y, bounds_.w, bounds_.h);
    cairo_clip(cr);

    Rect child_dirty = dirty.empty() ? bounds_ : bounds_.intersected(dirty);
    if (content_ && content_->visible() && !child_dirty.empty()) {
        content_->paint(cr, child_dirty);
    }

    Rect thumb = scrollbar_thumb();
    if (!thumb.empty()) {
        Rgba col = (dragging_bar_ || hovered_) ? pal_->scrollbar_hover : pal_->scrollbar;
        fill_rounded(cr, thumb, 3.0, col);
    }
    cairo_restore(cr);
}

Widget* ScrollView::hit_test(double x, double y) {
    if (!visible_ || !bounds_.contains(x, y)) return nullptr;
    Rect thumb = scrollbar_thumb();
    if (!thumb.empty() && x >= thumb.x - 4.0) {
        return this;
    }
    if (content_) {
        if (Widget* hit = content_->hit_test(x, y)) {
            return hit;
        }
    }
    return this;
}

bool ScrollView::on_wheel(double, double, double, double dy) {
    if (max_scroll() <= 0.5) return false;
    double step = dy * 12.0;
    if (std::abs(dy) >= 0.5 && std::abs(step) < 60.0) {
        step = (dy > 0.0) ? 60.0 : -60.0;
    }
    scroll_by(step);
    return true;
}

bool ScrollView::on_mouse_down(double x, double y, int button, uint32_t) {
    if (button != MouseLeft) return false;
    Rect thumb = scrollbar_thumb();
    if (!thumb.empty() && x >= thumb.x - 4.0) {
        if (y >= thumb.y && y <= thumb.y + thumb.h) {
            dragging_bar_ = true;
            drag_start_y_ = y;
            drag_start_scroll_ = scroll_y_;
        } else {
            Rect tr = scrollbar_track();
            double ratio = (y - tr.y - thumb.h * 0.5) / std::max(1.0, tr.h - thumb.h);
            set_scroll_y(ratio * max_scroll());
        }
        invalidate();
        return true;
    }
    return false;
}

bool ScrollView::on_mouse_move(double, double y) {
    if (!dragging_bar_) return false;
    Rect tr = scrollbar_track();
    Rect thumb = scrollbar_thumb();
    double span = std::max(1.0, tr.h - thumb.h);
    double ds = (y - drag_start_y_) / span * max_scroll();
    set_scroll_y(drag_start_scroll_ + ds);
    return true;
}

bool ScrollView::on_mouse_up(double, double, int button) {
    if (button == MouseLeft && dragging_bar_) {
        dragging_bar_ = false;
        invalidate();
        return true;
    }
    return false;
}

// ---------------- Expander ----------------

Expander::Expander(const ThemePalette* pal, const std::string& title, bool expanded)
    : Widget(pal), title_(title), expanded_(expanded) {
    set_cursor(CursorShape::Pointer);
}

void Expander::set_expanded(bool exp, bool notify) {
    if (expanded_ == exp) return;
    expanded_ = exp;
    if (notify && on_toggle_) on_toggle_(expanded_);
    invalidate_layout();
}

void Expander::set_title(const std::string& title) {
    if (title_ == title) return;
    title_ = title;
    invalidate();
}

void Expander::set_content(std::unique_ptr<Widget> child) {
    clear_children();
    content_ = add_child(std::move(child));
}

Size Expander::measure(double avail_w, double avail_h) {
    TextMetrics tm = TextEngine::instance().measure(title_, 11.5, true, false);
    double w = tm.width + 24.0;
    double h = header_h_;
    if (expanded_ && content_ && content_->visible()) {
        Size cs = content_->measure(avail_w, std::max(0.0, avail_h - header_h_ - spacing_));
        w = std::max(w, cs.w);
        h += spacing_ + cs.h;
    }
    return clamp_size({w, h});
}

void Expander::layout(const Rect& rect) {
    bounds_ = rect;
    if (expanded_ && content_ && content_->visible()) {
        content_->layout({rect.x, rect.y + header_h_ + spacing_, rect.w,
                          std::max(0.0, rect.h - header_h_ - spacing_)});
    } else if (content_) {
        content_->layout({rect.x, rect.y + header_h_, 0.0, 0.0});
    }
}

void Expander::paint(cairo_t* cr, const Rect& dirty) {
    Rect hdr{bounds_.x, bounds_.y, bounds_.w, header_h_};
    if (hovered_) {
        fill_rounded(cr, hdr, 8.0, with_alpha(pal_->ctrl_bg, pal_->ctrl_bg.a * 0.9));
    }
    Rgba fg = with_alpha(pal_->text_primary_rgba, 0.84);
    double cx = hdr.x + 10.0;
    double cy = hdr.y + hdr.h * 0.5;
    cairo_set_source_rgba(cr, fg.r, fg.g, fg.b, fg.a);
    cairo_set_line_width(cr, 1.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    if (expanded_) {
        cairo_move_to(cr, cx - 3.5, cy - 2.0);
        cairo_line_to(cr, cx, cy + 2.0);
        cairo_line_to(cr, cx + 3.5, cy - 2.0);
    } else {
        cairo_move_to(cr, cx - 2.0, cy - 3.5);
        cairo_line_to(cr, cx + 2.0, cy);
        cairo_line_to(cr, cx - 2.0, cy + 3.5);
    }
    cairo_stroke(cr);

    auto& te = TextEngine::instance();
    TextMetrics tm = te.measure(title_, 11.5, true, false);
    te.draw(cr, hdr.x + 20.0, hdr.y + (hdr.h - tm.height) * 0.5, title_,
            11.5, true, false, fg, std::max(1.0, hdr.w - 24.0), true, TextAlign::Left);

    if (expanded_ && content_ && content_->visible()) {
        if (dirty.empty() || !content_->bounds().intersected(dirty).empty()) {
            content_->paint(cr, dirty);
        }
    }
}

Widget* Expander::hit_test(double x, double y) {
    if (!visible_ || !bounds_.contains(x, y)) return nullptr;
    if (y < bounds_.y + header_h_) return this;
    if (expanded_ && content_ && content_->visible()) {
        if (Widget* hit = content_->hit_test(x, y)) return hit;
    }
    return nullptr;
}

bool Expander::on_mouse_down(double, double y, int button, uint32_t) {
    if (button == MouseLeft && y < bounds_.y + header_h_) {
        pressed_ = true;
        invalidate();
        return true;
    }
    return false;
}

bool Expander::on_mouse_up(double x, double y, int button) {
    if (button == MouseLeft && pressed_) {
        pressed_ = false;
        if (bounds_.contains(x, y) && y < bounds_.y + header_h_) {
            set_expanded(!expanded_, true);
        } else {
            invalidate();
        }
        return true;
    }
    return false;
}

// ---------------- StackBox ----------------

Widget* StackBox::add_page(const std::string& id, std::unique_ptr<Widget> page) {
    Widget* raw = add_child(std::move(page));
    pages_.push_back({id, raw});
    if (active_id_.empty()) active_id_ = id;
    invalidate_layout();
    return raw;
}

void StackBox::clear_pages() {
    pages_.clear();
    active_id_.clear();
    clear_children();
}

bool StackBox::set_active(const std::string& id) {
    if (active_id_ == id) return true;
    for (const auto& p : pages_) {
        if (p.id == id) {
            active_id_ = id;
            invalidate_layout();
            return true;
        }
    }
    return false;
}

Widget* StackBox::page(const std::string& id) const {
    for (const auto& p : pages_) {
        if (p.id == id) return p.widget;
    }
    return nullptr;
}

Size StackBox::measure(double avail_w, double avail_h) {
    Widget* active = page(active_id_);
    if (!active || !active->visible()) return clamp_size({0.0, 0.0});
    return clamp_size(active->measure(avail_w, avail_h));
}

void StackBox::layout(const Rect& rect) {
    bounds_ = rect;
    for (const auto& p : pages_) {
        if (!p.widget) continue;
        if (p.id == active_id_ && p.widget->visible()) {
            p.widget->layout(rect);
        } else {
            p.widget->layout({rect.x, rect.y, 0.0, 0.0});
        }
    }
}

void StackBox::paint(cairo_t* cr, const Rect& dirty) {
    Widget* active = page(active_id_);
    if (active && active->visible()) {
        active->paint(cr, dirty);
    }
}

Widget* StackBox::hit_test(double x, double y) {
    if (!visible_ || !bounds_.contains(x, y)) return nullptr;
    Widget* active = page(active_id_);
    if (active && active->visible()) {
        return active->hit_test(x, y);
    }
    return nullptr;
}

// ---------------- Separator ----------------

Size Separator::measure(double, double) {
    return clamp_size(orient_ == Orientation::Horizontal ? Size{20.0, 1.0} : Size{1.0, 20.0});
}

void Separator::paint(cairo_t* cr, const Rect&) {
    cairo_set_source_rgba(cr, pal_->divider.r, pal_->divider.g, pal_->divider.b, pal_->divider.a);
    cairo_rectangle(cr, bounds_.x, bounds_.y, bounds_.w, bounds_.h);
    cairo_fill(cr);
}

// ---------------- Label ----------------

Label::Label(const ThemePalette* pal, const std::string& text, double font_size,
             bool bold, bool mono, bool muted)
    : Widget(pal), text_(text), font_size_(font_size), bold_(bold), mono_(mono), muted_(muted) {}

void Label::set_text(const std::string& t) {
    if (text_ == t) return;
    text_ = t;
    if ((fixed_w_ >= 0.0 || (flex_grow_ > 0.0 && !wrap_)) && !bounds_.empty()) {
        invalidate();
    } else {
        invalidate_layout();
    }
}

void Label::set_font_size(double px) {
    if (font_size_ == px) return;
    font_size_ = px;
    invalidate_layout();
}

void Label::set_bold(bool b) {
    if (bold_ == b) return;
    bold_ = b;
    invalidate_layout();
}

void Label::set_mono(bool m) {
    if (mono_ == m) return;
    mono_ = m;
    invalidate_layout();
}

void Label::set_muted(bool m) {
    if (muted_ == m) return;
    muted_ = m;
    invalidate();
}

void Label::set_ellipsize(bool e) {
    if (ellipsize_ == e) return;
    ellipsize_ = e;
    invalidate_layout();
}

void Label::set_wrap(bool w) {
    if (wrap_ == w) return;
    wrap_ = w;
    invalidate_layout();
}

void Label::set_align(TextAlign a) {
    if (align_ == a) return;
    align_ = a;
    invalidate();
}

void Label::set_color(const Rgba& c) {
    has_color_ = true;
    color_ = c;
    invalidate();
}

void Label::clear_color() {
    has_color_ = false;
    invalidate();
}

Size Label::measure(double avail_w, double) {
    auto& te = TextEngine::instance();
    if (wrap_ && avail_w > 10.0) {
        auto lines = te.wrap_lines(text_, font_size_, bold_, mono_, avail_w);
        TextMetrics line_tm = te.measure("Ag", font_size_, bold_, mono_);
        double lh = std::max(line_tm.height, font_size_ * 1.3);
        double mw = 0.0;
        for (const auto& ln : lines) {
            mw = std::max(mw, te.measure(ln, font_size_, bold_, mono_).width);
        }
        return clamp_size({std::min(avail_w, mw), std::max(lh, lh * lines.size())});
    }
    TextMetrics tm = te.measure(text_, font_size_, bold_, mono_);
    double w = ellipsize_ && avail_w > 0.0 ? std::min(tm.width, avail_w) : tm.width;
    return clamp_size({w, std::max(tm.height, font_size_ * 1.25)});
}

void Label::paint(cairo_t* cr, const Rect&) {
    if (text_.empty()) return;
    Rgba fg = has_color_ ? color_ : (muted_ ? pal_->text_muted_rgba : pal_->text_primary_rgba);
    if (!is_effectively_enabled()) fg.a *= 0.45;
    auto& te = TextEngine::instance();

    if (wrap_) {
        auto lines = te.wrap_lines(text_, font_size_, bold_, mono_, std::max(10.0, bounds_.w));
        TextMetrics tm = te.measure("Ag", font_size_, bold_, mono_);
        double lh = std::max(tm.height, font_size_ * 1.3);
        double y = bounds_.y;
        for (const auto& ln : lines) {
            te.draw(cr, bounds_.x, y, ln, font_size_, bold_, mono_, fg,
                    bounds_.w, false, align_);
            y += lh;
        }
        return;
    }

    TextMetrics tm = te.measure(text_, font_size_, bold_, mono_);
    double y = bounds_.y + (bounds_.h - tm.height) * 0.5;
    te.draw(cr, bounds_.x, y, text_, font_size_, bold_, mono_, fg,
            ellipsize_ ? bounds_.w : 0.0, ellipsize_, align_);
}

// ---------------- Pill ----------------

Pill::Pill(const ThemePalette* pal, const std::string& text, PillKind kind)
    : Widget(pal), text_(text), kind_(kind) {}

void Pill::set_pill(const std::string& text, PillKind kind) {
    bool text_changed = (text_ != text);
    bool kind_changed = (kind_ != kind);
    if (!text_changed && !kind_changed) return;
    text_ = text;
    kind_ = kind;
    if (text_changed) invalidate_layout();
    else invalidate();
}

void Pill::set_font_size(double px) {
    font_size_ = px;
    invalidate_layout();
}

Size Pill::measure(double, double) {
    TextMetrics tm = TextEngine::instance().measure(text_, font_size_, true, false);
    return clamp_size({tm.width + 18.0, std::max(21.0, tm.height + 6.0)});
}

void Pill::paint(cairo_t* cr, const Rect&) {
    draw_pill(cr, *pal_, bounds_, text_, kind_, font_size_);
}

// ---------------- Button ----------------

Button::Button(const ThemePalette* pal, const std::string& label, ButtonVariant variant)
    : Widget(pal), label_(label), variant_(variant) {
    set_cursor(CursorShape::Pointer);
}

void Button::set_label(const std::string& s) {
    if (label_ == s) return;
    label_ = s;
    invalidate_layout();
}

void Button::set_subtitle(const std::string& s) {
    if (subtitle_ == s) return;
    subtitle_ = s;
    invalidate_layout();
}

void Button::set_variant(ButtonVariant v) {
    if (variant_ == v) return;
    variant_ = v;
    invalidate_layout();
}

void Button::set_active(bool a) {
    if (active_ == a) return;
    active_ = a;
    invalidate();
}

void Button::set_swatch_color(const Rgba& c) {
    swatch_color_ = c;
    invalidate();
}

void Button::set_custom_colors(const Rgba& bg, const Rgba& border) {
    has_custom_colors_ = true;
    custom_bg_ = bg;
    custom_border_ = border;
    invalidate();
}

void Button::clear_custom_colors() {
    has_custom_colors_ = false;
    invalidate();
}

Size Button::measure(double, double) {
    if (variant_ == ButtonVariant::Swatch) {
        return clamp_size({20.0, 20.0});
    }
    auto& te = TextEngine::instance();
    if (variant_ == ButtonVariant::Tile) {
        TextMetrics t1 = te.measure(label_, 9.5, true, false);
        TextMetrics t2 = te.measure(subtitle_, 10.5, true, true);
        return clamp_size({std::max({36.0, t1.width + 10.0, t2.width + 10.0}),
                           subtitle_.empty() ? 28.0 : 34.0});
    }
    double fs = (variant_ == ButtonVariant::Chip) ? 11.5 : 12.0;
    TextMetrics tm = te.measure(label_, fs, true, false);
    double h = (variant_ == ButtonVariant::Chip) ? 24.0 : 26.0;
    double pad_h = (variant_ == ButtonVariant::Chip) ? 18.0 : 22.0;
    return clamp_size({tm.width + pad_h, std::max(h, tm.height + 8.0)});
}

void Button::paint(cairo_t* cr, const Rect&) {
    bool en = is_effectively_enabled();
    double alpha = en ? 1.0 : 0.42;

    if (variant_ == ButtonVariant::Swatch) {
        double cx = bounds_.x + bounds_.w * 0.5;
        double cy = bounds_.y + bounds_.h * 0.5;
        double r = std::min(bounds_.w, bounds_.h) * 0.5 - 1.5;
        cairo_arc(cr, cx, cy, r, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, swatch_color_.r, swatch_color_.g, swatch_color_.b, alpha);
        cairo_fill(cr);

        Rgba ring = active_
            ? (pal_->dark ? Rgba{1.0, 1.0, 1.0, 1.0} : parse_hex_color("#1D1D1F"))
            : (hovered_ ? (pal_->dark ? Rgba{1.0, 1.0, 1.0, 0.90} : parse_hex_color("#1D1D1F", 0.75))
                        : (pal_->dark ? Rgba{1.0, 1.0, 1.0, 0.28} : Rgba{0.0, 0.0, 0.0, 0.22}));
        cairo_arc(cr, cx, cy, r, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, ring.r, ring.g, ring.b, ring.a * alpha);
        cairo_set_line_width(cr, active_ ? 2.2 : 1.5);
        cairo_stroke(cr);
        return;
    }

    auto& te = TextEngine::instance();

    if (variant_ == ButtonVariant::Tile) {
        bool sel = active_;
        Rgba bg = (sel && !has_custom_colors_)
            ? with_alpha(pal_->accent_rgba, pal_->dark ? 0.34 : 0.22)
            : (has_custom_colors_ ? custom_bg_ : pal_->ctrl_bg);
        Rgba br = (sel && !has_custom_colors_)
            ? pal_->accent_rgba
            : (has_custom_colors_ ? custom_border_ : pal_->ctrl_border);
        if (en && hovered_) {
            bg = mix_color(bg, pal_->dark ? Rgba{1, 1, 1, 1} : Rgba{0, 0, 0, 1}, 0.08);
            if (!sel) br = pal_->dark ? Rgba{1, 1, 1, 0.30} : pal_->accent_rgba;
        }
        fill_rounded(cr, bounds_, 8.0, with_alpha(bg, bg.a * alpha));
        stroke_rounded(cr, bounds_, 8.0, sel ? 2.0 : 1.0, with_alpha(br, br.a * alpha));
        if (sel) {
            cairo_arc(cr, bounds_.x + bounds_.w - 5.5, bounds_.y + 5.5, 2.3, 0, 2.0 * M_PI);
            Rgba dot = with_alpha(pal_->accent_rgba, alpha);
            cairo_set_source_rgba(cr, dot.r, dot.g, dot.b, dot.a);
            cairo_fill(cr);
        }
        if (!subtitle_.empty()) {
            TextMetrics t1 = te.measure(label_, 9.0, true, false);
            TextMetrics t2 = te.measure(subtitle_, 10.5, true, true);
            double total_h = t1.height + t2.height + 1.0;
            double y0 = bounds_.y + (bounds_.h - total_h) * 0.5;
            te.draw(cr, bounds_.x + 2.0, y0, label_, 9.0, true, false,
                    with_alpha(pal_->text_primary_rgba, 0.72 * alpha), bounds_.w - 4.0, true, TextAlign::Center);
            te.draw(cr, bounds_.x + 2.0, y0 + t1.height + 1.0, subtitle_, 10.5, true, true,
                    with_alpha(pal_->text_primary_rgba, alpha), bounds_.w - 4.0, true, TextAlign::Center);
        } else {
            TextMetrics t1 = te.measure(label_, 10.5, true, false);
            te.draw(cr, bounds_.x + 4.0, bounds_.y + (bounds_.h - t1.height) * 0.5, label_,
                    10.5, true, false, with_alpha(pal_->text_primary_rgba, alpha),
                    bounds_.w - 8.0, true, TextAlign::Center);
        }
        return;
    }

    double radius = bounds_.h * 0.5;
    bool accent_fill = (variant_ == ButtonVariant::Primary) || (variant_ == ButtonVariant::Chip && active_);

    if (accent_fill) {
        Rgba top = pal_->accent_grad_top;
        Rgba bot = pal_->accent_rgba;
        if (en && hovered_) {
            top = mix_color(top, {1, 1, 1, 1}, 0.08);
            bot = mix_color(bot, {1, 1, 1, 1}, 0.08);
        }
        if (en && pressed_) {
            top = shade_color(top, 0.90);
            bot = shade_color(bot, 0.90);
        }
        fill_rounded_grad_v(cr, bounds_, radius, with_alpha(top, alpha), with_alpha(bot, alpha));
        stroke_rounded(cr, bounds_, radius, 1.0, with_alpha(mix_color(pal_->accent_rgba, {1, 1, 1, 1}, 0.35), 0.45 * alpha));
        Rgba fg{1.0, 1.0, 1.0, alpha};
        double fs = (variant_ == ButtonVariant::Chip) ? 11.5 : 12.0;
        TextMetrics tm = te.measure(label_, fs, true, false);
        te.draw(cr, bounds_.x + 8.0, bounds_.y + (bounds_.h - tm.height) * 0.5, label_, fs, true, false,
                fg, std::max(1.0, bounds_.w - 16.0), true, TextAlign::Center);
        return;
    }

    Rgba bg = (variant_ == ButtonVariant::Ghost)
        ? (hovered_ && en ? pal_->ctrl_bg : Rgba{0, 0, 0, 0})
        : (hovered_ && en ? pal_->ctrl_hover : pal_->ctrl_bg);
    Rgba br = (variant_ == ButtonVariant::Ghost && !hovered_) ? Rgba{0, 0, 0, 0} : pal_->ctrl_border;
    if (pressed_ && en) bg = mix_color(bg, pal_->accent_rgba, 0.16);
    if (bg.a > 0.0) fill_rounded(cr, bounds_, radius, with_alpha(bg, bg.a * alpha));
    if (br.a > 0.0) stroke_rounded(cr, bounds_, radius, 1.0, with_alpha(br, br.a * alpha));

    Rgba fg = (variant_ == ButtonVariant::Ghost && !hovered_)
        ? with_alpha(pal_->text_muted_rgba, alpha)
        : with_alpha(pal_->text_primary_rgba, alpha);
    double fs = (variant_ == ButtonVariant::Chip) ? 11.5 : 12.0;
    TextMetrics tm = te.measure(label_, fs, true, false);
    te.draw(cr, bounds_.x + 8.0, bounds_.y + (bounds_.h - tm.height) * 0.5, label_, fs, true, false,
            fg, std::max(1.0, bounds_.w - 16.0), true, TextAlign::Center);
}

bool Button::on_mouse_down(double, double, int button, uint32_t) {
    if (!is_effectively_enabled() || button != MouseLeft) return false;
    pressed_ = true;
    invalidate();
    return true;
}

bool Button::on_mouse_up(double x, double y, int button) {
    if (button != MouseLeft || !pressed_) return false;
    pressed_ = false;
    bool inside = bounds_.contains(x, y);
    if (inside && is_effectively_enabled()) {
        if (toggleable_) active_ = !active_;
        if (on_click_) on_click_();
    }
    invalidate();
    return true;
}

// ---------------- ColorButton ----------------

ColorButton::ColorButton(const ThemePalette* pal, const std::string& hex)
    : Widget(pal), hex_(hex), color_(parse_hex_color(hex)) {
    set_cursor(CursorShape::Pointer);
    set_fixed_size(22.0, 22.0);
}

void ColorButton::set_hex(const std::string& hex, bool notify) {
    Rgba c = parse_hex_color(hex);
    std::string norm = format_hex_color(c);
    if (hex_ == norm) return;
    hex_ = norm;
    color_ = c;
    if (notify && on_change_) on_change_(hex_);
    invalidate();
}

Size ColorButton::measure(double, double) {
    return clamp_size({22.0, 22.0});
}

void ColorButton::paint(cairo_t* cr, const Rect&) {
    double alpha = is_effectively_enabled() ? 1.0 : 0.42;
    double cx = bounds_.x + bounds_.w * 0.5;
    double cy = bounds_.y + bounds_.h * 0.5;
    double outer_r = std::min(bounds_.w, bounds_.h) * 0.5 - 0.5;

    cairo_arc(cr, cx, cy, outer_r, 0, 2.0 * M_PI);
    Rgba outer_bg = hovered_ ? pal_->ctrl_hover : pal_->ctrl_bg;
    cairo_set_source_rgba(cr, outer_bg.r, outer_bg.g, outer_bg.b, outer_bg.a * alpha);
    cairo_fill_preserve(cr);
    Rgba br = hovered_
        ? (pal_->dark ? Rgba{1, 1, 1, 0.9} : parse_hex_color("#1D1D1F"))
        : (pal_->dark ? Rgba{1, 1, 1, 0.24} : Rgba{0, 0, 0, 0.20});
    cairo_set_source_rgba(cr, br.r, br.g, br.b, br.a * alpha);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);

    cairo_arc(cr, cx, cy, std::max(4.0, outer_r - 3.0), 0, 2.0 * M_PI);
    cairo_set_source_rgba(cr, color_.r, color_.g, color_.b, alpha);
    cairo_fill(cr);
}

bool ColorButton::on_mouse_down(double, double, int button, uint32_t) {
    if (!is_effectively_enabled() || button != MouseLeft) return false;
    pressed_ = true;
    invalidate();
    return true;
}

bool ColorButton::on_mouse_up(double x, double y, int button) {
    if (button != MouseLeft || !pressed_) return false;
    pressed_ = false;
    if (bounds_.contains(x, y) && is_effectively_enabled() && root_) {
        root_->show_color_popup(this, hex_, [this](const std::string& h) {
            set_hex(h, true);
        });
    }
    invalidate();
    return true;
}

// ---------------- SegmentedBar ----------------

SegmentedBar::SegmentedBar(const ThemePalette* pal,
                           std::vector<std::pair<std::string, std::string>> options,
                           bool compact, bool homogeneous)
    : Widget(pal), compact_(compact), homogeneous_(homogeneous) {
    set_cursor(CursorShape::Pointer);
    set_options(options, options.empty() ? "" : options.front().first);
}

void SegmentedBar::set_options(const std::vector<std::pair<std::string, std::string>>& options,
                               const std::string& active_id) {
    bool same = (items_.size() == options.size());
    if (same) {
        for (size_t i = 0; i < options.size(); ++i) {
            if (items_[i].id != options[i].first || items_[i].label != options[i].second) {
                same = false;
                break;
            }
        }
    }
    if (!same) {
        items_.clear();
        for (const auto& [id, lbl] : options) {
            items_.push_back({id, lbl, {}});
        }
        hover_idx_ = -1;
        press_idx_ = -1;
        invalidate_layout();
    }
    set_active(active_id, false);
}

void SegmentedBar::set_active(const std::string& id, bool notify) {
    if (active_id_ == id) return;
    active_id_ = id;
    if (notify && on_change_) on_change_(active_id_);
    invalidate();
}

void SegmentedBar::set_compact(bool c) {
    if (compact_ == c) return;
    compact_ = c;
    invalidate_layout();
}

void SegmentedBar::set_homogeneous(bool h) {
    if (homogeneous_ == h) return;
    homogeneous_ = h;
    invalidate_layout();
}

Size SegmentedBar::measure(double, double) {
    double fs = compact_ ? 11.0 : 11.5;
    double pad_x = compact_ ? 16.0 : 20.0;
    double h = compact_ ? 24.0 : 26.0;
    if (items_.empty()) return clamp_size({40.0, h});

    auto& te = TextEngine::instance();
    double max_item_w = 0.0;
    double sum_w = 0.0;
    for (const auto& it : items_) {
        double iw = te.measure(it.label, fs, true, false).width + pad_x;
        max_item_w = std::max(max_item_w, iw);
        sum_w += iw;
    }
    double inner_w = homogeneous_ ? max_item_w * items_.size() : sum_w;
    double gaps = 2.0 * std::max<size_t>(0, items_.size() - 1);
    return clamp_size({inner_w + gaps + 4.0, h});
}

void SegmentedBar::layout(const Rect& rect) {
    bounds_ = rect;
    if (items_.empty()) return;
    double pad = 2.0;
    double gap = 2.0;
    double iw = std::max(0.0, rect.w - 2.0 * pad - gap * (items_.size() - 1));
    double ih = std::max(0.0, rect.h - 2.0 * pad);
    double x = rect.x + pad;

    if (homogeneous_) {
        double each_w = iw / static_cast<double>(items_.size());
        for (auto& it : items_) {
            it.rect = {x, rect.y + pad, each_w, ih};
            x += each_w + gap;
        }
        return;
    }

    auto& te = TextEngine::instance();
    double fs = compact_ ? 11.0 : 11.5;
    std::vector<double> widths(items_.size());
    double total = 0.0;
    for (size_t i = 0; i < items_.size(); ++i) {
        widths[i] = te.measure(items_[i].label, fs, true, false).width + (compact_ ? 16.0 : 20.0);
        total += widths[i];
    }
    double scale = (total > 0.0) ? (iw / total) : 1.0;
    for (size_t i = 0; i < items_.size(); ++i) {
        double w = widths[i] * scale;
        items_[i].rect = {x, rect.y + pad, w, ih};
        x += w + gap;
    }
}

void SegmentedBar::paint(cairo_t* cr, const Rect&) {
    double alpha = is_effectively_enabled() ? 1.0 : 0.42;
    double rad = bounds_.h * 0.5;
    fill_rounded(cr, bounds_, rad, with_alpha(pal_->seg_bg, pal_->seg_bg.a * alpha));
    stroke_rounded(cr, bounds_, rad, 1.0, with_alpha(pal_->seg_border, pal_->seg_border.a * alpha));

    auto& te = TextEngine::instance();
    double fs = compact_ ? 11.0 : 11.5;

    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        const auto& it = items_[i];
        bool act = (it.id == active_id_);
        bool hov = (i == hover_idx_);
        double irad = it.rect.h * 0.5;

        if (act) {
            fill_rounded_grad_v(cr, it.rect, irad,
                                with_alpha(pal_->accent_grad_top, alpha),
                                with_alpha(pal_->accent_rgba, alpha));
        } else if (hov && is_effectively_enabled()) {
            fill_rounded(cr, it.rect, irad, with_alpha(pal_->ctrl_hover, pal_->ctrl_hover.a * 0.65 * alpha));
        }

        Rgba fg = act ? Rgba{1.0, 1.0, 1.0, alpha}
                      : (hov ? with_alpha(pal_->text_primary_rgba, alpha)
                             : with_alpha(pal_->text_muted_rgba, alpha));
        TextMetrics tm = te.measure(it.label, fs, true, false);
        te.draw(cr, it.rect.x + 4.0, it.rect.y + (it.rect.h - tm.height) * 0.5,
                it.label, fs, true, false, fg,
                std::max(1.0, it.rect.w - 8.0), true, TextAlign::Center);
    }
}

int SegmentedBar::index_at(double x, double y) const {
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        if (items_[i].rect.contains(x, y)) return i;
    }
    return -1;
}

bool SegmentedBar::on_mouse_down(double x, double y, int button, uint32_t) {
    if (!is_effectively_enabled() || button != MouseLeft) return false;
    press_idx_ = index_at(x, y);
    return press_idx_ >= 0;
}

bool SegmentedBar::on_mouse_move(double x, double y) {
    int idx = index_at(x, y);
    if (idx != hover_idx_) {
        hover_idx_ = idx;
        invalidate();
    }
    return false;
}

bool SegmentedBar::on_mouse_up(double x, double y, int button) {
    if (button != MouseLeft || press_idx_ < 0) return false;
    int idx = index_at(x, y);
    int pi = press_idx_;
    press_idx_ = -1;
    if (idx == pi && idx >= 0 && idx < static_cast<int>(items_.size()) && is_effectively_enabled()) {
        set_active(items_[idx].id, true);
    }
    return true;
}

void SegmentedBar::on_hover_changed(bool hover) {
    if (!hover && hover_idx_ != -1) {
        hover_idx_ = -1;
        invalidate();
    }
}

// ---------------- CapsuleSlider ----------------

CapsuleSlider::CapsuleSlider(const ThemePalette* pal, const std::string& title,
                             double min_v, double max_v, double step_v, CapsuleTone tone)
    : Widget(pal),
      title_(title),
      min_v_(min_v),
      max_v_(std::max(min_v + 1e-6, max_v)),
      step_v_(std::max(1e-6, step_v)),
      value_(min_v),
      tone_(tone) {
    set_cursor(CursorShape::Pointer);
}

void CapsuleSlider::set_range(double min_v, double max_v, double step_v) {
    min_v_ = min_v;
    max_v_ = std::max(min_v + 1e-6, max_v);
    step_v_ = std::max(1e-6, step_v);
    value_ = std::clamp(value_, min_v_, max_v_);
    invalidate();
}

void CapsuleSlider::set_value(double v, bool notify) {
    double snapped = min_v_ + std::round((v - min_v_) / step_v_) * step_v_;
    snapped = std::clamp(snapped, min_v_, max_v_);
    if (!unset_ && std::abs(snapped - value_) < 1e-9) return;
    unset_ = false;
    value_ = snapped;
    if (notify && on_change_) on_change_(value_);
    invalidate();
}

void CapsuleSlider::set_title(const std::string& title) {
    if (title_ == title) return;
    title_ = title;
    invalidate();
}

void CapsuleSlider::set_value_text(const std::string& txt) {
    if (value_text_ == txt) return;
    value_text_ = txt;
    invalidate();
}

void CapsuleSlider::set_tone(CapsuleTone tone) {
    if (tone_ == tone) return;
    tone_ = tone;
    invalidate();
}

void CapsuleSlider::set_custom_gradient(const Rgba& left, const Rgba& right) {
    has_custom_grad_ = true;
    grad_l_ = left;
    grad_r_ = right;
    invalidate();
}

void CapsuleSlider::clear_custom_gradient() {
    has_custom_grad_ = false;
    invalidate();
}

Size CapsuleSlider::measure(double, double) {
    return clamp_size({120.0, 26.0});
}

void CapsuleSlider::paint(cairo_t* cr, const Rect&) {
    if (bounds_.empty()) return;
    double alpha = is_effectively_enabled() ? 1.0 : 0.42;
    double rad = bounds_.h * 0.5;

    // Trough
    fill_rounded(cr, bounds_, rad, with_alpha(pal_->trough_bg, pal_->trough_bg.a * alpha));
    stroke_rounded(cr, bounds_, rad, 1.0, with_alpha(pal_->trough_border, pal_->trough_border.a * alpha));

    double ratio = std::clamp((value_ - min_v_) / (max_v_ - min_v_), 0.0, 1.0);
    double fill_w = ratio * bounds_.w;

    if (fill_w > 1.0) {
        auto [gl, gr] = has_custom_grad_ ? std::make_pair(grad_l_, grad_r_)
                                         : capsule_gradient(*pal_, tone_);
        cairo_save(cr);
        rounded_rect_path(cr, bounds_, rad);
        cairo_clip(cr);
        double shown_w = std::max(bounds_.h * 0.8, fill_w);
        fill_rounded_grad_h(cr, {bounds_.x, bounds_.y, std::min(bounds_.w, shown_w), bounds_.h},
                            rad, with_alpha(gl, alpha), with_alpha(gr, alpha));
        cairo_restore(cr);
    }

    // 7x20 white pill thumb near fill edge
    double thumb_w = 7.0;
    double thumb_h = std::max(8.0, bounds_.h - 6.0);
    double min_tx = bounds_.x + 3.0;
    double max_tx = bounds_.x + bounds_.w - thumb_w - 3.0;
    double tx = std::clamp(bounds_.x + fill_w - thumb_w - 3.0, min_tx, max_tx);
    double ty = bounds_.y + (bounds_.h - thumb_h) * 0.5;
    Rect thumb_rect{tx, ty, thumb_w, thumb_h};
    fill_rounded(cr, {tx + 0.5, ty + 1.0, thumb_w, thumb_h}, 3.5, {0, 0, 0, 0.32 * alpha});
    fill_rounded(cr, thumb_rect, 3.5, {1.0, 1.0, 1.0, 0.94 * alpha});

    // Overlaid white text + drop shadow, plus dark-ink clip inside white thumb so 90-100% digits stay readable
    auto& te = TextEngine::instance();
    TextMetrics vtm = te.measure(value_text_, 11.5, true, true);
    TextMetrics ttm = te.measure(title_, 11.5, true, false);
    double pad_x = 12.0;
    double val_w = value_text_.empty() ? 0.0 : (vtm.width + 8.0);
    double title_max_w = std::max(10.0, bounds_.w - 2.0 * pad_x - val_w);

    Rgba shadow{0.0, 0.0, 0.0, (pal_->dark ? 0.58 : 0.48) * alpha};
    Rgba white{1.0, 1.0, 1.0, alpha};
    Rgba dark_ink{0.067, 0.082, 0.118, alpha};

    auto draw_texts = [&](const Rgba& fg, bool with_shadow) {
        if (!title_.empty()) {
            double ty_txt = bounds_.y + (bounds_.h - ttm.height) * 0.5;
            if (with_shadow) {
                te.draw(cr, bounds_.x + pad_x, ty_txt + 1.0, title_, 11.5, true, false, shadow, title_max_w, true, TextAlign::Left);
            }
            te.draw(cr, bounds_.x + pad_x, ty_txt, title_, 11.5, true, false, fg, title_max_w, true, TextAlign::Left);
        }
        if (!value_text_.empty()) {
            double vy_txt = bounds_.y + (bounds_.h - vtm.height) * 0.5;
            if (with_shadow) {
                te.draw(cr, bounds_.x + bounds_.w - pad_x, vy_txt + 1.0, value_text_, 11.5, true, true, shadow, 0.0, false, TextAlign::Right);
            }
            te.draw(cr, bounds_.x + bounds_.w - pad_x, vy_txt, value_text_, 11.5, true, true, fg, 0.0, false, TextAlign::Right);
        }
    };

    draw_texts(white, true);
    if (is_effectively_enabled()) {
        cairo_save(cr);
        rounded_rect_path(cr, thumb_rect, 3.5);
        cairo_clip(cr);
        draw_texts(dark_ink, false);
        cairo_restore(cr);
    }
}

void CapsuleSlider::set_from_x(double x) {
    double ratio = std::clamp((x - bounds_.x) / std::max(1.0, bounds_.w), 0.0, 1.0);
    set_value(min_v_ + ratio * (max_v_ - min_v_), true);
}

bool CapsuleSlider::on_mouse_down(double x, double, int button, uint32_t) {
    if (!is_effectively_enabled() || button != MouseLeft) return false;
    dragging_ = true;
    set_from_x(x);
    return true;
}

bool CapsuleSlider::on_mouse_move(double x, double) {
    if (!dragging_ || !is_effectively_enabled()) return false;
    set_from_x(x);
    return true;
}

bool CapsuleSlider::on_mouse_up(double, double, int button) {
    if (button == MouseLeft && dragging_) {
        dragging_ = false;
        invalidate();
        return true;
    }
    return false;
}

// ---------------- SwitchToggle ----------------

SwitchToggle::SwitchToggle(const ThemePalette* pal, bool active)
    : Widget(pal), active_(active) {
    set_cursor(CursorShape::Pointer);
    set_fixed_size(38.0, 21.0);
}

void SwitchToggle::set_active(bool active, bool notify) {
    if (active_ == active) return;
    active_ = active;
    if (notify && on_toggle_) on_toggle_(active_);
    invalidate();
}

Size SwitchToggle::measure(double, double) {
    return clamp_size({38.0, 21.0});
}

void SwitchToggle::paint(cairo_t* cr, const Rect&) {
    double alpha = is_effectively_enabled() ? 1.0 : 0.42;
    double rad = bounds_.h * 0.5;
    Rgba track = active_ ? pal_->accent_rgba
                         : (pal_->dark ? Rgba{1.0, 1.0, 1.0, 0.16} : Rgba{0.0, 0.0, 0.0, 0.16});
    if (hovered_ && !active_ && is_effectively_enabled()) {
        track.a += 0.06;
    }
    fill_rounded(cr, bounds_, rad, with_alpha(track, track.a * alpha));

    double d = bounds_.h - 4.0;
    double kx = active_ ? (bounds_.x + bounds_.w - d - 2.0) : (bounds_.x + 2.0);
    double ky = bounds_.y + 2.0;
    fill_rounded(cr, {kx, ky + 0.8, d, d}, d * 0.5, {0, 0, 0, 0.25 * alpha});
    fill_rounded(cr, {kx, ky, d, d}, d * 0.5, {1.0, 1.0, 1.0, alpha});
}

bool SwitchToggle::on_mouse_down(double, double, int button, uint32_t) {
    if (!is_effectively_enabled() || button != MouseLeft) return false;
    pressed_ = true;
    return true;
}

bool SwitchToggle::on_mouse_up(double x, double y, int button) {
    if (button != MouseLeft || !pressed_) return false;
    pressed_ = false;
    if (bounds_.contains(x, y) && is_effectively_enabled()) {
        set_active(!active_, true);
    }
    return true;
}

// ---------------- Stepper ----------------

Stepper::Stepper(const ThemePalette* pal, int min_v, int max_v, int step_v, int value)
    : Widget(pal), min_v_(min_v), max_v_(std::max(min_v, max_v)),
      step_v_(std::max(1, step_v)), value_(std::clamp(value, min_v, std::max(min_v, max_v))) {
    set_cursor(CursorShape::Pointer);
}

Stepper::~Stepper() {
    stop_repeat();
}

void Stepper::stop_repeat() {
    if (repeat_timer_ != 0 && root_ && root_->backend()) {
        root_->backend()->cancel_timer(repeat_timer_);
    }
    repeat_timer_ = 0;
    repeating_ = false;
}

void Stepper::set_range(int min_v, int max_v, int step_v) {
    min_v_ = min_v;
    max_v_ = std::max(min_v, max_v);
    step_v_ = std::max(1, step_v);
    value_ = std::clamp(value_, min_v_, max_v_);
    invalidate();
}

void Stepper::set_value(int v, bool notify) {
    int nv = std::clamp(v, min_v_, max_v_);
    if (nv == value_) return;
    value_ = nv;
    if (notify && on_change_) on_change_(value_);
    invalidate();
}

void Stepper::set_suffix(const std::string& suffix) {
    if (suffix_ == suffix) return;
    suffix_ = suffix;
    invalidate_layout();
}

void Stepper::step_by(int delta) {
    set_value(value_ + delta * step_v_, true);
}

Size Stepper::measure(double, double) {
    std::string lo = std::to_string(min_v_) + suffix_;
    std::string hi = std::to_string(max_v_) + suffix_;
    auto& te = TextEngine::instance();
    double vw = std::max({32.0, te.measure(lo, 11.5, true, true).width + 12.0,
                          te.measure(hi, 11.5, true, true).width + 12.0});
    return clamp_size({48.0 + vw, 26.0});
}

void Stepper::paint(cairo_t* cr, const Rect&) {
    double alpha = is_effectively_enabled() ? 1.0 : 0.42;
    fill_rounded(cr, bounds_, 9.0, with_alpha(pal_->entry_bg, pal_->entry_bg.a * alpha));
    Rgba br = focused_ ? pal_->accent_rgba : pal_->entry_border;
    stroke_rounded(cr, bounds_, 9.0, 1.0, with_alpha(br, br.a * alpha));

    double btn_w = std::min(22.0, bounds_.w * 0.28);
    Rect minus_r{bounds_.x + 2.0, bounds_.y + 2.0, btn_w, bounds_.h - 4.0};
    Rect plus_r{bounds_.x + bounds_.w - btn_w - 2.0, bounds_.y + 2.0, btn_w, bounds_.h - 4.0};

    auto paint_btn = [&](const Rect& r, bool is_plus, int zone) {
        Rgba bg = (press_zone_ == zone && is_effectively_enabled())
            ? with_alpha(pal_->accent_rgba, 0.35 * alpha)
            : (hover_zone_ == zone && is_effectively_enabled()
                   ? with_alpha(pal_->ctrl_hover, pal_->ctrl_hover.a * alpha)
                   : with_alpha(pal_->ctrl_bg, pal_->ctrl_bg.a * alpha));
        fill_rounded(cr, r, 6.0, bg);
        Rgba fg = with_alpha(pal_->text_primary_rgba, alpha);
        double cx = r.x + r.w * 0.5;
        double cy = r.y + r.h * 0.5;
        cairo_set_source_rgba(cr, fg.r, fg.g, fg.b, fg.a);
        cairo_set_line_width(cr, 1.5);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_move_to(cr, cx - 3.5, cy);
        cairo_line_to(cr, cx + 3.5, cy);
        if (is_plus) {
            cairo_move_to(cr, cx, cy - 3.5);
            cairo_line_to(cr, cx, cy + 3.5);
        }
        cairo_stroke(cr);
    };
    paint_btn(minus_r, false, -1);
    paint_btn(plus_r, true, 1);

    std::string val_s = std::to_string(value_) + suffix_;
    auto& te = TextEngine::instance();
    TextMetrics tm = te.measure(val_s, 11.5, true, true);
    double vx = minus_r.x + minus_r.w + 2.0;
    double vw = std::max(4.0, plus_r.x - vx - 2.0);
    te.draw(cr, vx, bounds_.y + (bounds_.h - tm.height) * 0.5, val_s, 11.5, true, true,
            with_alpha(pal_->text_primary_rgba, alpha), vw, true, TextAlign::Center);
}

int Stepper::hit_zone(double x) const {
    double btn_w = std::min(22.0, bounds_.w * 0.28);
    if (x <= bounds_.x + btn_w + 3.0) return -1;
    if (x >= bounds_.x + bounds_.w - btn_w - 3.0) return 1;
    return 0;
}

bool Stepper::on_mouse_down(double x, double, int button, uint32_t) {
    if (!is_effectively_enabled() || button != MouseLeft) return false;
    int z = hit_zone(x);
    press_zone_ = z;
    if (z != 0) {
        step_by(z);
        if (root_ && root_->backend()) {
            stop_repeat();
            int dir = z;
            repeat_timer_ = root_->backend()->add_timer(350, false, [this, dir]() {
                if (press_zone_ != dir || !is_effectively_enabled()) return;
                repeating_ = true;
                step_by(dir);
                repeat_timer_ = root_->backend()->add_timer(65, true, [this, dir]() {
                    if (press_zone_ != dir || !is_effectively_enabled()) {
                        stop_repeat();
                        return;
                    }
                    step_by(dir);
                });
            });
        }
    }
    invalidate();
    return true;
}

bool Stepper::on_mouse_move(double x, double y) {
    int z = bounds_.contains(x, y) ? hit_zone(x) : 0;
    if (z != hover_zone_) {
        hover_zone_ = z;
        invalidate();
    }
    return false;
}

bool Stepper::on_mouse_up(double, double, int button) {
    if (button != MouseLeft) return false;
    stop_repeat();
    if (press_zone_ != 0) {
        press_zone_ = 0;
        invalidate();
        return true;
    }
    return false;
}

bool Stepper::on_key(uint32_t keysym, uint32_t mods, const std::string&, bool pressed) {
    if (!pressed || !is_effectively_enabled()) return false;
    int mul = (mods & ModShift) ? 5 : 1;
    if (keysym == keysym::Up || keysym == keysym::Right) {
        step_by(mul);
        return true;
    }
    if (keysym == keysym::Down || keysym == keysym::Left) {
        step_by(-mul);
        return true;
    }
    return false;
}

void Stepper::on_hover_changed(bool hover) {
    if (!hover && hover_zone_ != 0) {
        hover_zone_ = 0;
        invalidate();
    }
}

// ---------------- Dropdown ----------------

Dropdown::Dropdown(const ThemePalette* pal) : Widget(pal) {
    set_cursor(CursorShape::Pointer);
}

void Dropdown::set_items(const std::vector<std::pair<std::string, std::string>>& items) {
    items_ = items;
    if (selected_id_.empty() && !items_.empty()) {
        selected_id_ = items_.front().first;
    }
    invalidate_layout();
}

void Dropdown::set_selected(const std::string& id, bool notify) {
    if (selected_id_ == id) return;
    selected_id_ = id;
    if (notify && on_change_) on_change_(selected_id_);
    invalidate();
}

void Dropdown::set_selected_index(int idx, bool notify) {
    if (idx < 0 || idx >= static_cast<int>(items_.size())) return;
    set_selected(items_[idx].first, notify);
}

int Dropdown::selected_index() const {
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        if (items_[i].first == selected_id_) return i;
    }
    return items_.empty() ? -1 : 0;
}

std::string Dropdown::selected_label() const {
    for (const auto& [id, lbl] : items_) {
        if (id == selected_id_) return lbl;
    }
    return items_.empty() ? "—" : items_.front().second;
}

Size Dropdown::measure(double, double) {
    auto& te = TextEngine::instance();
    double max_w = 50.0;
    for (const auto& [id, lbl] : items_) {
        max_w = std::max(max_w, te.measure(lbl, 11.5, false, false).width);
    }
    return clamp_size({std::min(220.0, max_w + 32.0), 26.0});
}

void Dropdown::paint(cairo_t* cr, const Rect&) {
    double alpha = is_effectively_enabled() ? 1.0 : 0.42;
    Rgba bg = (hovered_ && is_effectively_enabled()) ? pal_->ctrl_hover : pal_->entry_bg;
    fill_rounded(cr, bounds_, 10.0, with_alpha(bg, bg.a * alpha));
    stroke_rounded(cr, bounds_, 10.0, 1.0, with_alpha(pal_->entry_border, pal_->entry_border.a * alpha));

    auto& te = TextEngine::instance();
    std::string lbl = selected_label();
    TextMetrics tm = te.measure(lbl, 11.5, false, false);
    te.draw(cr, bounds_.x + 10.0, bounds_.y + (bounds_.h - tm.height) * 0.5,
            lbl, 11.5, false, false, with_alpha(pal_->text_primary_rgba, alpha),
            std::max(10.0, bounds_.w - 28.0), true, TextAlign::Left);

    Rgba chev = with_alpha(pal_->text_muted_rgba, alpha);
    double cx = bounds_.x + bounds_.w - 13.5;
    double cy = bounds_.y + bounds_.h * 0.5;
    cairo_set_source_rgba(cr, chev.r, chev.g, chev.b, chev.a);
    cairo_set_line_width(cr, 1.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx - 3.5, cy - 1.5);
    cairo_line_to(cr, cx, cy + 2.0);
    cairo_line_to(cr, cx + 3.5, cy - 1.5);
    cairo_stroke(cr);
}

bool Dropdown::on_mouse_down(double, double, int button, uint32_t) {
    if (!is_effectively_enabled() || button != MouseLeft) return false;
    pressed_ = true;
    return true;
}

bool Dropdown::on_mouse_up(double x, double y, int button) {
    if (button != MouseLeft || !pressed_) return false;
    pressed_ = false;
    if (bounds_.contains(x, y) && is_effectively_enabled() && root_ && !items_.empty()) {
        root_->show_dropdown(this, items_, selected_id_, [this](const std::string& id) {
            set_selected(id, true);
        });
    }
    return true;
}

// ---------------- TextInput ----------------

TextInput::TextInput(const ThemePalette* pal, const std::string& placeholder)
    : Widget(pal), placeholder_(placeholder) {
    set_cursor(CursorShape::Text);
}

void TextInput::set_text(const std::string& s, bool notify) {
    if (text_ == s) return;
    text_ = s;
    caret_ = std::min(caret_, text_.size());
    sel_anchor_ = caret_;
    scroll_x_ = 0.0;
    if (notify && on_change_) on_change_(text_);
    invalidate();
}

void TextInput::set_placeholder(const std::string& p) {
    if (placeholder_ == p) return;
    placeholder_ = p;
    invalidate();
}

void TextInput::set_width_chars(int n) {
    width_chars_ = std::max(3, n);
    invalidate_layout();
}

void TextInput::set_mono(bool m) {
    mono_ = m;
    invalidate();
}

void TextInput::select_all() {
    sel_anchor_ = 0;
    caret_ = text_.size();
    invalidate();
}

void TextInput::delete_selection() {
    size_t lo = std::min(caret_, sel_anchor_);
    size_t hi = std::max(caret_, sel_anchor_);
    if (lo == hi) return;
    text_.erase(lo, hi - lo);
    caret_ = lo;
    sel_anchor_ = lo;
}

void TextInput::insert_utf8(const std::string& s) {
    if (!is_printable_utf8(s)) return;
    delete_selection();
    text_.insert(caret_, s);
    caret_ += s.size();
    sel_anchor_ = caret_;
}

void TextInput::ensure_caret_visible(double inner_w) {
    if (inner_w <= 4.0) return;
    double cx = TextEngine::instance().caret_x(text_, caret_, 12.0, false, mono_);
    if (cx - scroll_x_ > inner_w - 2.0) {
        scroll_x_ = cx - (inner_w - 2.0);
    } else if (cx - scroll_x_ < 0.0) {
        scroll_x_ = cx;
    }
    scroll_x_ = std::max(0.0, scroll_x_);
}

size_t TextInput::caret_from_x(double x) const {
    double rel = (x - (bounds_.x + 9.0)) + scroll_x_;
    return TextEngine::instance().hit_caret(text_, 12.0, false, mono_, rel);
}

Size TextInput::measure(double, double) {
    double cw = TextEngine::instance().measure("M", 12.0, false, mono_).width;
    return clamp_size({std::max(72.0, cw * width_chars_ + 18.0), 26.0});
}

void TextInput::paint(cairo_t* cr, const Rect&) {
    double alpha = is_effectively_enabled() ? 1.0 : 0.42;
    fill_rounded(cr, bounds_, 10.0, with_alpha(pal_->entry_bg, pal_->entry_bg.a * alpha));
    Rgba br = focused_ ? pal_->accent_rgba : pal_->entry_border;
    stroke_rounded(cr, bounds_, 10.0, focused_ ? 1.5 : 1.0, with_alpha(br, br.a * alpha));

    double pad_x = 9.0;
    double inner_w = std::max(4.0, bounds_.w - 2.0 * pad_x);
    ensure_caret_visible(inner_w);

    cairo_save(cr);
    cairo_rectangle(cr, bounds_.x + pad_x - 1.0, bounds_.y + 2.0, inner_w + 2.0, std::max(0.0, bounds_.h - 4.0));
    cairo_clip(cr);

    auto& te = TextEngine::instance();
    TextMetrics tm = te.measure(text_.empty() ? "Ag" : text_, 12.0, false, mono_);
    double ty = bounds_.y + (bounds_.h - tm.height) * 0.5;
    double tx = bounds_.x + pad_x - scroll_x_;

    if (focused_ && sel_anchor_ != caret_) {
        size_t lo = std::min(caret_, sel_anchor_);
        size_t hi = std::max(caret_, sel_anchor_);
        double x0 = tx + te.caret_x(text_, lo, 12.0, false, mono_);
        double x1 = tx + te.caret_x(text_, hi, 12.0, false, mono_);
        fill_rounded(cr, {x0, bounds_.y + 4.0, std::max(2.0, x1 - x0), bounds_.h - 8.0},
                     3.0, with_alpha(pal_->accent_rgba, 0.30));
    }

    if (text_.empty()) {
        if (!placeholder_.empty()) {
            te.draw(cr, bounds_.x + pad_x, ty, placeholder_, 12.0, false, mono_,
                    with_alpha(pal_->text_muted_rgba, 0.8 * alpha), inner_w, true, TextAlign::Left);
        }
    } else {
        te.draw(cr, tx, ty, text_, 12.0, false, mono_,
                with_alpha(pal_->text_primary_rgba, alpha), 0.0, false, TextAlign::Left);
    }

    if (focused_) {
        double cx = tx + te.caret_x(text_, caret_, 12.0, false, mono_);
        cairo_set_source_rgba(cr, pal_->accent_rgba.r, pal_->accent_rgba.g, pal_->accent_rgba.b, 1.0);
        cairo_set_line_width(cr, 1.5);
        cairo_move_to(cr, cx, bounds_.y + 5.0);
        cairo_line_to(cr, cx, bounds_.y + bounds_.h - 5.0);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

bool TextInput::on_mouse_down(double x, double, int button, uint32_t mods) {
    if (!is_effectively_enabled() || button != MouseLeft) return false;
    size_t idx = caret_from_x(x);
    if (mods & ModShift) {
        caret_ = idx;
    } else {
        caret_ = idx;
        sel_anchor_ = idx;
    }
    dragging_ = true;
    invalidate();
    return true;
}

bool TextInput::on_mouse_move(double x, double) {
    if (!dragging_) return false;
    caret_ = caret_from_x(x);
    invalidate();
    return true;
}

bool TextInput::on_mouse_up(double, double, int button) {
    if (button == MouseLeft && dragging_) {
        dragging_ = false;
        return true;
    }
    return false;
}

bool TextInput::on_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) {
    if (!pressed || !is_effectively_enabled()) return false;
    bool ctrl = (mods & ModCtrl) != 0;
    bool shift = (mods & ModShift) != 0;

    if (ctrl && (keysym == 'a' || keysym == 'A')) {
        select_all();
        return true;
    }
    if (ctrl && (keysym == 'c' || keysym == 'C')) {
        if (sel_anchor_ != caret_ && root_ && root_->backend()) {
            size_t lo = std::min(caret_, sel_anchor_);
            size_t hi = std::max(caret_, sel_anchor_);
            root_->backend()->set_clipboard_text(text_.substr(lo, hi - lo));
        }
        return true;
    }
    if (ctrl && (keysym == 'x' || keysym == 'X')) {
        if (sel_anchor_ != caret_ && root_ && root_->backend()) {
            size_t lo = std::min(caret_, sel_anchor_);
            size_t hi = std::max(caret_, sel_anchor_);
            root_->backend()->set_clipboard_text(text_.substr(lo, hi - lo));
            delete_selection();
            if (on_change_) on_change_(text_);
            invalidate();
        }
        return true;
    }
    if (ctrl && (keysym == 'v' || keysym == 'V')) {
        if (root_ && root_->backend()) {
            std::string clip = root_->backend()->get_clipboard_text();
            std::string clean;
            clean.reserve(clip.size());
            for (unsigned char c : clip) {
                if (c != '\r' && c != '\n' && c >= 0x20 && c != 0x7F) {
                    clean.push_back(static_cast<char>(c));
                }
            }
            if (!clean.empty()) {
                insert_utf8(clean);
                if (on_change_) on_change_(text_);
                invalidate();
            }
        }
        return true;
    }

    if (keysym == keysym::Left) {
        caret_ = utf8_prev(text_, caret_);
        if (!shift) sel_anchor_ = caret_;
        invalidate();
        return true;
    }
    if (keysym == keysym::Right) {
        caret_ = utf8_next(text_, caret_);
        if (!shift) sel_anchor_ = caret_;
        invalidate();
        return true;
    }
    if (keysym == keysym::Home) {
        caret_ = 0;
        if (!shift) sel_anchor_ = caret_;
        invalidate();
        return true;
    }
    if (keysym == keysym::End) {
        caret_ = text_.size();
        if (!shift) sel_anchor_ = caret_;
        invalidate();
        return true;
    }
    if (keysym == keysym::BackSpace) {
        if (sel_anchor_ != caret_) {
            delete_selection();
            if (on_change_) on_change_(text_);
        } else if (caret_ > 0) {
            size_t p = utf8_prev(text_, caret_);
            text_.erase(p, caret_ - p);
            caret_ = p;
            sel_anchor_ = p;
            if (on_change_) on_change_(text_);
        }
        invalidate();
        return true;
    }
    if (keysym == keysym::Delete) {
        if (sel_anchor_ != caret_) {
            delete_selection();
            if (on_change_) on_change_(text_);
        } else if (caret_ < text_.size()) {
            size_t n = utf8_next(text_, caret_);
            text_.erase(caret_, n - caret_);
            if (on_change_) on_change_(text_);
        }
        invalidate();
        return true;
    }
    if (keysym == keysym::Return || keysym == keysym::KP_Enter) {
        if (on_submit_) on_submit_(text_);
        return true;
    }
    if (!(mods & (ModCtrl | ModAlt | ModSuper)) && is_printable_utf8(utf8)) {
        insert_utf8(utf8);
        if (on_change_) on_change_(text_);
        invalidate();
        return true;
    }
    return false;
}

void TextInput::on_focus_changed(bool) {
    invalidate();
}

// ---------------- HexTextView ----------------

HexTextView::HexTextView(const ThemePalette* pal, double pref_h)
    : Widget(pal), pref_h_(pref_h) {}

void HexTextView::set_text(const std::string& s) {
    if (text_ == s) return;
    text_ = s;
    lines_.clear();
    size_t start = 0;
    while (start <= text_.size()) {
        size_t nl = text_.find('\n', start);
        if (nl == std::string::npos) {
            lines_.push_back(text_.substr(start));
            break;
        }
        lines_.push_back(text_.substr(start, nl - start));
        start = nl + 1;
    }
    scroll_y_ = std::clamp(scroll_y_, 0.0, max_scroll());
    invalidate();
}

double HexTextView::max_scroll() const {
    double inner_h = std::max(0.0, bounds_.h - 12.0);
    return std::max(0.0, lines_.size() * line_h_ - inner_h);
}

Size HexTextView::measure(double, double) {
    return clamp_size({160.0, pref_h_});
}

void HexTextView::layout(const Rect& rect) {
    bounds_ = rect;
    scroll_y_ = std::clamp(scroll_y_, 0.0, max_scroll());
}

void HexTextView::paint(cairo_t* cr, const Rect&) {
    fill_rounded(cr, bounds_, 10.0, pal_->entry_bg);
    stroke_rounded(cr, bounds_, 10.0, 1.0, focused_ ? pal_->accent_rgba : pal_->entry_border);

    if (lines_.empty()) return;
    cairo_save(cr);
    cairo_rectangle(cr, bounds_.x + 6.0, bounds_.y + 6.0,
                    std::max(0.0, bounds_.w - 14.0), std::max(0.0, bounds_.h - 12.0));
    cairo_clip(cr);

    auto& te = TextEngine::instance();
    double y = bounds_.y + 6.0 - scroll_y_;
    double max_y = bounds_.y + bounds_.h - 4.0;
    double text_w = std::max(10.0, bounds_.w - 18.0);
    for (const auto& ln : lines_) {
        if (y + line_h_ >= bounds_.y && y <= max_y) {
            te.draw(cr, bounds_.x + 8.0, y, ln, 11.0, false, true,
                    pal_->text_primary_rgba, text_w, true, TextAlign::Left);
        }
        y += line_h_;
    }
    cairo_restore(cr);

    double ms = max_scroll();
    if (ms > 0.5) {
        double tr_h = std::max(0.0, bounds_.h - 10.0);
        double total_h = lines_.size() * line_h_;
        double th = std::clamp(tr_h * ((bounds_.h - 12.0) / std::max(1.0, total_h)), 18.0, tr_h);
        double ty = bounds_.y + 5.0 + (scroll_y_ / ms) * std::max(0.0, tr_h - th);
        fill_rounded(cr, {bounds_.x + bounds_.w - 7.0, ty, 4.0, th}, 2.0, pal_->scrollbar);
    }
}

bool HexTextView::on_wheel(double, double, double, double dy) {
    double ms = max_scroll();
    if (ms <= 0.5) return false;
    double next = std::clamp(scroll_y_ + dy, 0.0, ms);
    if (std::abs(next - scroll_y_) < 0.1) return false;
    scroll_y_ = next;
    invalidate();
    return true;
}

bool HexTextView::on_key(uint32_t keysym, uint32_t mods, const std::string&, bool pressed) {
    if (!pressed) return false;
    if ((mods & ModCtrl) && (keysym == 'c' || keysym == 'C')) {
        if (root_ && root_->backend() && !text_.empty()) {
            root_->backend()->set_clipboard_text(text_);
        }
        return true;
    }
    return false;
}

// ---------------- HeaderBar ----------------

HeaderBar::HeaderBar(const ThemePalette* pal) : Widget(pal) {
    title_lbl_ = add<Label>(pal, "RevoCtrl", 13.5, true, false, false);
    title_lbl_->set_ellipsize(false);

    status_pill_ = add<Pill>(pal, "Live", PillKind::Muted);

    mode_seg_ = add<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
        {"compact", "Compact"}, {"full", "Full"}
    }, true, true);

    btn_min_ = add<Button>(pal, "—", ButtonVariant::Default);
    btn_min_->set_fixed_size(28.0, 24.0);
    btn_theme_ = add<Button>(pal, "Dark", ButtonVariant::Default);
    btn_lang_ = add<Button>(pal, "EN", ButtonVariant::Default);
    btn_close_ = add<Button>(pal, "×", ButtonVariant::Default);
    btn_close_->set_fixed_size(28.0, 24.0);
}

Size HeaderBar::measure(double avail_w, double) {
    return clamp_size({avail_w, 44.0});
}

void HeaderBar::layout(const Rect& rect) {
    bounds_ = rect;
    double cy = rect.y + rect.h * 0.5;
    double pad_x = 12.0;

    Size t_sz = title_lbl_->measure(200.0, rect.h);
    Size p_sz = status_pill_->measure(200.0, rect.h);
    Size s_sz = mode_seg_->measure(240.0, rect.h);
    Size m_sz = btn_min_->measure(60.0, rect.h);
    Size th_sz = btn_theme_->measure(90.0, rect.h);
    Size l_sz = btn_lang_->measure(70.0, rect.h);
    Size c_sz = btn_close_->measure(60.0, rect.h);

    double right_w = m_sz.w + th_sz.w + l_sz.w + c_sz.w + 18.0;
    double right_x = std::max(rect.x + pad_x, rect.x + rect.w - pad_x - right_w);

    double rx = right_x;
    btn_min_->layout({rx, cy - m_sz.h * 0.5, m_sz.w, m_sz.h});
    rx += m_sz.w + 6.0;
    btn_theme_->layout({rx, cy - th_sz.h * 0.5, th_sz.w, th_sz.h});
    rx += th_sz.w + 6.0;
    btn_lang_->layout({rx, cy - l_sz.h * 0.5, l_sz.w, l_sz.h});
    rx += l_sz.w + 6.0;
    btn_close_->layout({rx, cy - c_sz.h * 0.5, c_sz.w, c_sz.h});

    double lx = rect.x + pad_x;
    title_lbl_->layout({lx, cy - t_sz.h * 0.5, t_sz.w, t_sz.h});
    lx += t_sz.w + 8.0;

    double max_pill_w = std::max(40.0, right_x - s_sz.w - 20.0 - lx);
    double pw = std::min(p_sz.w, max_pill_w);
    status_pill_->layout({lx, cy - p_sz.h * 0.5, pw, p_sz.h});
    double left_end = lx + pw;

    double seg_x = std::clamp(rect.x + (rect.w - s_sz.w) * 0.5,
                              left_end + 8.0,
                              std::max(left_end + 8.0, right_x - s_sz.w - 8.0));
    double seg_w = std::min(s_sz.w, std::max(40.0, right_x - seg_x - 8.0));
    mode_seg_->layout({seg_x, cy - s_sz.h * 0.5, seg_w, s_sz.h});
}

void HeaderBar::paint(cairo_t* cr, const Rect& dirty) {
    cairo_set_source_rgba(cr, pal_->header_bg.r, pal_->header_bg.g, pal_->header_bg.b, pal_->header_bg.a);
    cairo_rectangle(cr, bounds_.x, bounds_.y, bounds_.w, bounds_.h);
    cairo_fill(cr);

    cairo_set_source_rgba(cr, pal_->divider.r, pal_->divider.g, pal_->divider.b, pal_->divider.a);
    cairo_rectangle(cr, bounds_.x, bounds_.y + bounds_.h - 1.0, bounds_.w, 1.0);
    cairo_fill(cr);

    Widget::paint(cr, dirty);
}

bool HeaderBar::on_mouse_down(double, double, int button, uint32_t) {
    if (button == MouseLeft && root_ && root_->backend()) {
        root_->backend()->start_move();
        return true;
    }
    return false;
}

// ---------------- DropdownOverlay ----------------

DropdownOverlay::DropdownOverlay(const ThemePalette* pal) : Widget(pal) {
    set_visible(false);
    set_cursor(CursorShape::Pointer);
}

void DropdownOverlay::open(const Rect& anchor,
                           const std::vector<std::pair<std::string, std::string>>& items,
                           const std::string& selected_id,
                           std::function<void(const std::string&)> on_select) {
    anchor_ = anchor;
    items_ = items;
    selected_id_ = selected_id;
    on_select_ = std::move(on_select);
    scroll_y_ = 0.0;
    hover_idx_ = -1;
    set_visible(true);
    invalidate_layout();
}

void DropdownOverlay::close() {
    if (!visible()) return;
    set_visible(false);
    on_select_ = nullptr;
    invalidate();
}

double DropdownOverlay::max_scroll() const {
    double inner_h = std::max(0.0, bounds_.h - 2.0 * pad_);
    return std::max(0.0, items_.size() * item_h_ - inner_h);
}

void DropdownOverlay::layout_in_window(double win_w, double win_h) {
    if (!visible()) return;
    auto& te = TextEngine::instance();
    double max_item_w = std::max(140.0, anchor_.w);
    for (const auto& [id, lbl] : items_) {
        max_item_w = std::max(max_item_w, te.measure(lbl, 11.5, false, false).width + 36.0);
    }
    double pw = std::min(300.0, max_item_w);
    double ph = std::min(260.0, items_.size() * item_h_ + 2.0 * pad_);
    bounds_ = clamp_popup_rect(anchor_, pw, ph, win_w, win_h);
    scroll_y_ = std::clamp(scroll_y_, 0.0, max_scroll());
}

int DropdownOverlay::item_at(double x, double y) const {
    if (!bounds_.contains(x, y)) return -1;
    double ry = (y - (bounds_.y + pad_)) + scroll_y_;
    int idx = static_cast<int>(std::floor(ry / item_h_));
    if (idx < 0 || idx >= static_cast<int>(items_.size())) return -1;
    return idx;
}

void DropdownOverlay::paint(cairo_t* cr, const Rect&) {
    if (!visible()) return;
    fill_rounded(cr, {bounds_.x, bounds_.y + 3.0, bounds_.w, bounds_.h}, 11.0, {0, 0, 0, pal_->dark ? 0.45 : 0.16});
    fill_rounded(cr, bounds_, 10.0, pal_->popup_bg);
    stroke_rounded(cr, bounds_, 10.0, 1.0, pal_->popup_border);

    cairo_save(cr);
    cairo_rectangle(cr, bounds_.x + pad_, bounds_.y + pad_,
                    std::max(0.0, bounds_.w - 2.0 * pad_), std::max(0.0, bounds_.h - 2.0 * pad_));
    cairo_clip(cr);

    auto& te = TextEngine::instance();
    double y = bounds_.y + pad_ - scroll_y_;
    for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
        Rect ir{bounds_.x + pad_, y, std::max(0.0, bounds_.w - 2.0 * pad_), item_h_};
        if (ir.y + ir.h >= bounds_.y && ir.y <= bounds_.y + bounds_.h) {
            bool sel = (items_[i].first == selected_id_);
            bool hov = (i == hover_idx_);
            if (hov) {
                fill_rounded(cr, ir, 7.0, pal_->accent_rgba);
            } else if (sel) {
                fill_rounded(cr, ir, 7.0, with_alpha(pal_->accent_rgba, 0.16));
            }
            Rgba fg = hov ? Rgba{1, 1, 1, 1} : pal_->text_primary_rgba;
            TextMetrics tm = te.measure(items_[i].second, 11.5, sel, false);
            double ty = ir.y + (ir.h - tm.height) * 0.5;
            if (sel) {
                Rgba chk = hov ? fg : pal_->accent_rgba;
                double cx = ir.x + 12.0;
                double cy = ir.y + ir.h * 0.5;
                cairo_set_source_rgba(cr, chk.r, chk.g, chk.b, chk.a);
                cairo_set_line_width(cr, 1.8);
                cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                cairo_move_to(cr, cx - 3.8, cy + 0.2);
                cairo_line_to(cr, cx - 1.0, cy + 3.2);
                cairo_line_to(cr, cx + 4.2, cy - 3.0);
                cairo_stroke(cr);
            }
            te.draw(cr, ir.x + 24.0, ty, items_[i].second, 11.5, sel, false,
                    fg, std::max(10.0, ir.w - 30.0), true, TextAlign::Left);
        }
        y += item_h_;
    }
    cairo_restore(cr);
}

bool DropdownOverlay::on_wheel(double, double, double, double dy) {
    double ms = max_scroll();
    if (ms <= 0.5) return false;
    scroll_y_ = std::clamp(scroll_y_ + dy, 0.0, ms);
    invalidate();
    return true;
}

bool DropdownOverlay::on_mouse_down(double x, double y, int button, uint32_t) {
    if (button != MouseLeft) return false;
    hover_idx_ = item_at(x, y);
    return hover_idx_ >= 0;
}

bool DropdownOverlay::on_mouse_move(double x, double y) {
    int idx = item_at(x, y);
    if (idx != hover_idx_) {
        hover_idx_ = idx;
        invalidate();
    }
    return true;
}

bool DropdownOverlay::on_mouse_up(double x, double y, int button) {
    if (button != MouseLeft) return false;
    int idx = item_at(x, y);
    if (idx >= 0 && idx < static_cast<int>(items_.size())) {
        auto cb = on_select_;
        std::string id = items_[idx].first;
        close();
        if (cb) cb(id);
        return true;
    }
    return false;
}

bool DropdownOverlay::on_key(uint32_t keysym, uint32_t, const std::string&, bool pressed) {
    if (pressed && keysym == keysym::Escape) {
        close();
        return true;
    }
    return false;
}

// ---------------- ColorPopup ----------------

ColorPopup::ColorPopup(const ThemePalette* pal) : Widget(pal) {
    set_visible(false);
    root_box_ = add<Box>(pal, Orientation::Vertical, 8.0, Insets(10.0));

    auto* top = root_box_->add<Box>(pal, Orientation::Horizontal, 8.0);
    top->set_cross_align(Align::Center);
    preview_swatch_ = top->add<ColorPreviewBox>(pal);
    hex_input_ = top->add<TextInput>(pal, "#RRGGBB");
    hex_input_->set_mono(true);
    hex_input_->set_width_chars(8);
    hex_input_->set_flex_grow(1.0);
    hex_input_->set_on_change([this](const std::string& txt) {
        if (syncing_) return;
        if (txt.size() == 7 && txt[0] == '#') {
            set_rgb_from_hex(txt, true);
        }
    });
    auto* btn_close = top->add<Button>(pal, "×", ButtonVariant::Chip);
    btn_close->set_fixed_size(24.0, 24.0);
    btn_close->set_on_click([this]() { close(); });

    slider_r_ = root_box_->add<CapsuleSlider>(pal, "R", 0, 255, 1);
    slider_r_->set_custom_gradient(parse_hex_color("#5C1212"), parse_hex_color("#FF3B30"));
    slider_r_->set_on_change([this](double) { if (!syncing_) sync_from_rgb(true); });

    slider_g_ = root_box_->add<CapsuleSlider>(pal, "G", 0, 255, 1);
    slider_g_->set_custom_gradient(parse_hex_color("#0F4A1E"), parse_hex_color("#30D158"));
    slider_g_->set_on_change([this](double) { if (!syncing_) sync_from_rgb(true); });

    slider_b_ = root_box_->add<CapsuleSlider>(pal, "B", 0, 255, 1);
    slider_b_->set_custom_gradient(parse_hex_color("#102A5C"), parse_hex_color("#0A84FF"));
    slider_b_->set_on_change([this](double) { if (!syncing_) sync_from_rgb(true); });

    auto* sw_row = root_box_->add<WrapBox>(pal, 6.0, 5.0);
    for (const char* hex : {"#FF3B30", "#FF9500", "#FFCC00", "#30D158", "#32D4FF", "#0A84FF", "#AF52DE", "#FF2D55", "#FFFFFF"}) {
        auto* dot = sw_row->add<Button>(pal, "", ButtonVariant::Swatch);
        dot->set_swatch_color(parse_hex_color(hex));
        std::string h(hex);
        dot->set_on_click([this, h]() { set_rgb_from_hex(h, true); });
    }
}

void ColorPopup::open(const Rect& anchor, const std::string& hex,
                      std::function<void(const std::string&)> on_change) {
    anchor_ = anchor;
    on_change_ = std::move(on_change);
    set_rgb_from_hex(hex, false);
    set_visible(true);
    invalidate_layout();
}

void ColorPopup::close() {
    if (!visible()) return;
    if (root_ && root_->focused()) {
        for (Widget* w = root_->focused(); w; w = w->parent()) {
            if (w == this) { root_->set_focus(nullptr); break; }
        }
    }
    set_visible(false);
    on_change_ = nullptr;
    invalidate();
}

void ColorPopup::set_rgb_from_hex(const std::string& hex, bool notify) {
    Rgba c = parse_hex_color(hex);
    current_hex_ = format_hex_color(c);
    syncing_ = true;
    int r = static_cast<int>(std::llround(c.r * 255.0));
    int g = static_cast<int>(std::llround(c.g * 255.0));
    int b = static_cast<int>(std::llround(c.b * 255.0));
    slider_r_->set_value(r, false);
    slider_r_->set_value_text(std::to_string(r));
    slider_g_->set_value(g, false);
    slider_g_->set_value_text(std::to_string(g));
    slider_b_->set_value(b, false);
    slider_b_->set_value_text(std::to_string(b));
    hex_input_->set_text(current_hex_, false);
    static_cast<ColorPreviewBox*>(preview_swatch_)->set_color(c);
    syncing_ = false;
    if (notify && on_change_) on_change_(current_hex_);
    invalidate();
}

void ColorPopup::sync_from_rgb(bool notify) {
    int r = static_cast<int>(std::llround(slider_r_->value()));
    int g = static_cast<int>(std::llround(slider_g_->value()));
    int b = static_cast<int>(std::llround(slider_b_->value()));
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", r, g, b);
    current_hex_ = buf;
    Rgba c{r / 255.0, g / 255.0, b / 255.0, 1.0};
    syncing_ = true;
    slider_r_->set_value_text(std::to_string(r));
    slider_g_->set_value_text(std::to_string(g));
    slider_b_->set_value_text(std::to_string(b));
    hex_input_->set_text(current_hex_, false);
    static_cast<ColorPreviewBox*>(preview_swatch_)->set_color(c);
    syncing_ = false;
    if (notify && on_change_) on_change_(current_hex_);
    invalidate();
}

void ColorPopup::layout_in_window(double win_w, double win_h) {
    if (!visible()) return;
    double pw = 240.0;
    Size s = root_box_->measure(pw, win_h);
    bounds_ = clamp_popup_rect(anchor_, pw, s.h, win_w, win_h);
    root_box_->layout(bounds_);
}

void ColorPopup::paint(cairo_t* cr, const Rect& dirty) {
    if (!visible()) return;
    fill_rounded(cr, {bounds_.x, bounds_.y + 3.0, bounds_.w, bounds_.h}, 13.0, {0, 0, 0, pal_->dark ? 0.45 : 0.16});
    fill_rounded(cr, bounds_, 12.0, pal_->popup_bg);
    stroke_rounded(cr, bounds_, 12.0, 1.0, pal_->popup_border);
    Widget::paint(cr, dirty);
}

bool ColorPopup::on_mouse_down(double, double, int, uint32_t) {
    return true;
}

bool ColorPopup::on_key(uint32_t keysym, uint32_t, const std::string&, bool pressed) {
    if (pressed && keysym == keysym::Escape) {
        close();
        return true;
    }
    return false;
}

// ---------------- PboCorePopup ----------------

PboCorePopup::PboCorePopup(const ThemePalette* pal) : Widget(pal) {
    set_visible(false);
    root_box_ = add<Box>(pal, Orientation::Vertical, 7.0, Insets(10.0));
    title_lbl_ = root_box_->add<Label>(pal, "CCD0 · Core 0 CO", 12.0, true, false, false);
    stepper_ = root_box_->add<Stepper>(pal, -50, 30, 1, 0);
    stepper_->set_on_change([this](int v) {
        if (on_change_) on_change_(v);
    });

    auto* qbox = root_box_->add<Box>(pal, Orientation::Horizontal, 4.0);
    for (int qv : {0, -15, -20, -25, -30}) {
        auto* btn = qbox->add<Button>(pal, std::to_string(qv), ButtonVariant::Chip);
        btn->set_on_click([this, qv]() {
            stepper_->set_value(qv, false);
            if (on_change_) on_change_(qv);
        });
    }
}

void PboCorePopup::open(const Rect& anchor, int core_idx, int value,
                        std::function<void(int)> on_change) {
    anchor_ = anchor;
    on_change_ = std::move(on_change);
    char pt[48];
    std::snprintf(pt, sizeof(pt), "CCD%d · Core %d CO", core_idx / 8, core_idx);
    title_lbl_->set_text(pt);
    stepper_->set_value(value, false);
    set_visible(true);
    invalidate_layout();
}

void PboCorePopup::close() {
    if (!visible()) return;
    if (root_ && root_->focused()) {
        for (Widget* w = root_->focused(); w; w = w->parent()) {
            if (w == this) { root_->set_focus(nullptr); break; }
        }
    }
    set_visible(false);
    on_change_ = nullptr;
    invalidate();
}

void PboCorePopup::layout_in_window(double win_w, double win_h) {
    if (!visible()) return;
    Size s = root_box_->measure(250.0, win_h);
    double pw = std::max(210.0, s.w);
    bounds_ = clamp_popup_rect(anchor_, pw, s.h, win_w, win_h);
    root_box_->layout(bounds_);
}

void PboCorePopup::paint(cairo_t* cr, const Rect& dirty) {
    if (!visible()) return;
    fill_rounded(cr, {bounds_.x, bounds_.y + 3.0, bounds_.w, bounds_.h}, 13.0, {0, 0, 0, pal_->dark ? 0.45 : 0.16});
    fill_rounded(cr, bounds_, 12.0, pal_->popup_bg);
    stroke_rounded(cr, bounds_, 12.0, 1.0, pal_->popup_border);
    Widget::paint(cr, dirty);
}

bool PboCorePopup::on_mouse_down(double, double, int, uint32_t) {
    return true;
}

bool PboCorePopup::on_key(uint32_t keysym, uint32_t, const std::string&, bool pressed) {
    if (pressed && keysym == keysym::Escape) {
        close();
        return true;
    }
    return false;
}

// ---------------- ToastOverlay ----------------

ToastOverlay::ToastOverlay(const ThemePalette* pal) : Widget(pal) {
    set_visible(false);
}

void ToastOverlay::show(const std::string& msg, bool is_error) {
    text_ = msg;
    error_ = is_error;
    set_visible(!msg.empty());
    invalidate_layout();
}

void ToastOverlay::hide() {
    if (!visible()) return;
    set_visible(false);
    invalidate();
}

void ToastOverlay::layout_in_window(double win_w, double win_h) {
    if (!visible()) {
        bounds_ = {};
        return;
    }
    TextMetrics tm = TextEngine::instance().measure(text_, 11.5, true, false);
    double w = std::min(win_w - 32.0, std::max(100.0, tm.width + 28.0));
    double h = std::max(26.0, tm.height + 10.0);
    bounds_ = {(win_w - w) * 0.5, std::max(8.0, win_h - h - 18.0), w, h};
}

void ToastOverlay::paint(cairo_t* cr, const Rect&) {
    if (!visible() || bounds_.empty()) return;
    draw_pill(cr, *pal_, bounds_, text_, error_ ? PillKind::Warn : PillKind::Good, 11.5);
}

// ---------------- WindowRoot ----------------

WindowRoot::WindowRoot(const ThemePalette* pal, WindowBackend* backend)
    : pal_(pal), backend_(backend) {
    root_box_ = std::make_unique<Box>(pal, Orientation::Vertical, 0.0);
    root_box_->set_root_recursive(this);

    header_ = root_box_->add<HeaderBar>(pal);
    content_slot_ = root_box_->add<Box>(pal, Orientation::Vertical, 0.0);
    content_slot_->set_flex_grow(1.0);

    dropdown_overlay_ = std::make_unique<DropdownOverlay>(pal);
    dropdown_overlay_->set_root_recursive(this);

    color_popup_ = std::make_unique<ColorPopup>(pal);
    color_popup_->set_root_recursive(this);

    pbo_popup_ = std::make_unique<PboCorePopup>(pal);
    pbo_popup_->set_root_recursive(this);

    toast_overlay_ = std::make_unique<ToastOverlay>(pal);
    toast_overlay_->set_root_recursive(this);

    if (backend_) {
        width_ = backend_->width();
        height_ = backend_->height();
        WindowCallbacks cbs;
        cbs.on_draw = [this](cairo_t* cr, int w, int h, double s) { handle_draw(cr, w, h, s); };
        cbs.on_resize = [this](int w, int h, double s) { handle_resize(w, h, s); };
        cbs.on_pointer_move = [this](double x, double y) { handle_pointer_move(x, y); };
        cbs.on_pointer_button = [this](double x, double y, int b, bool p, uint32_t ser) {
            handle_pointer_button(x, y, b, p, ser);
        };
        cbs.on_pointer_leave = [this]() { handle_pointer_leave(); };
        cbs.on_scroll = [this](double x, double y, double dx, double dy) { handle_scroll(x, y, dx, dy); };
        cbs.on_key = [this](uint32_t ks, uint32_t m, const std::string& u, bool p) {
            handle_key(ks, m, u, p);
        };
        cbs.on_focus = [this](bool f) { handle_focus(f); };
        backend_->set_callbacks(std::move(cbs));
    }
}

WindowRoot::~WindowRoot() {
    destroying_ = true;
    if (toast_timer_ != 0 && backend_) {
        backend_->cancel_timer(toast_timer_);
        toast_timer_ = 0;
    }
    toast_overlay_.reset();
    pbo_popup_.reset();
    color_popup_.reset();
    dropdown_overlay_.reset();
    root_box_.reset();
}

void WindowRoot::set_content(std::unique_ptr<Widget> content) {
    close_popups();
    content_slot_->clear_children();
    if (content) {
        content->set_flex_grow(1.0);
        content_slot_->add_child(std::move(content));
    }
    invalidate_layout();
}

void WindowRoot::show_dropdown(Widget* anchor,
                               const std::vector<std::pair<std::string, std::string>>& items,
                               const std::string& selected_id,
                               std::function<void(const std::string&)> on_select) {
    if (!anchor) return;
    show_context_menu(anchor->bounds(), items, selected_id, std::move(on_select));
}

void WindowRoot::show_context_menu(const Rect& anchor_rect,
                                   const std::vector<std::pair<std::string, std::string>>& items,
                                   const std::string& selected_id,
                                   std::function<void(const std::string&)> on_select) {
    color_popup_->close();
    pbo_popup_->close();
    dropdown_overlay_->open(anchor_rect, items, selected_id, std::move(on_select));
    relayout_now();
    invalidate_rect({0, 0, width_, height_});
}

void WindowRoot::show_color_popup(Widget* anchor, const std::string& hex,
                                  std::function<void(const std::string&)> on_change) {
    if (!anchor) return;
    dropdown_overlay_->close();
    pbo_popup_->close();
    color_popup_->open(anchor->bounds(), hex, std::move(on_change));
    relayout_now();
    invalidate_rect({0, 0, width_, height_});
}

void WindowRoot::show_pbo_popup(Widget* anchor, int core_idx, int value,
                                std::function<void(int)> on_change) {
    if (!anchor) return;
    dropdown_overlay_->close();
    color_popup_->close();
    pbo_popup_->open(anchor->bounds(), core_idx, value, std::move(on_change));
    relayout_now();
    invalidate_rect({0, 0, width_, height_});
}

void WindowRoot::close_popups() {
    auto is_inside = [](Widget* node, Widget* ancestor) {
        for (Widget* w = node; w; w = w->parent()) {
            if (w == ancestor) return true;
        }
        return false;
    };
    if (focused_ && (is_inside(focused_, dropdown_overlay_.get()) ||
                     is_inside(focused_, color_popup_.get()) ||
                     is_inside(focused_, pbo_popup_.get()))) {
        set_focus(nullptr);
    }
    if (captured_ && (is_inside(captured_, dropdown_overlay_.get()) ||
                      is_inside(captured_, color_popup_.get()) ||
                      is_inside(captured_, pbo_popup_.get()))) {
        captured_ = nullptr;
    }
    dropdown_overlay_->close();
    color_popup_->close();
    pbo_popup_->close();
}

void WindowRoot::show_toast(const std::string& msg, bool is_error, int duration_ms) {
    if (toast_timer_ != 0 && backend_) {
        backend_->cancel_timer(toast_timer_);
        toast_timer_ = 0;
    }
    toast_overlay_->show(msg, is_error);
    relayout_now();
    invalidate_rect({0, 0, width_, height_});
    if (backend_ && duration_ms > 0) {
        toast_timer_ = backend_->add_timer(duration_ms, false, [this]() {
            toast_timer_ = 0;
            hide_toast();
        });
    }
}

void WindowRoot::hide_toast() {
    toast_overlay_->hide();
    invalidate_rect({0, 0, width_, height_});
}

void WindowRoot::invalidate_rect(const Rect& r) {
    if (!backend_) return;
    if (r.empty()) {
        backend_->request_redraw();
    } else {
        backend_->request_redraw_rect(r.x, r.y, r.w, r.h);
    }
}

void WindowRoot::invalidate_layout() {
    needs_layout_ = true;
    if (backend_) backend_->request_redraw();
}

void WindowRoot::relayout_now() {
    needs_layout_ = false;
    root_box_->measure(width_, height_);
    root_box_->layout({0.0, 0.0, width_, height_});
    dropdown_overlay_->layout_in_window(width_, height_);
    color_popup_->layout_in_window(width_, height_);
    pbo_popup_->layout_in_window(width_, height_);
    toast_overlay_->layout_in_window(width_, height_);
}

void WindowRoot::paint_now(cairo_t* cr, int w, int h) {
    if (w <= 0 || h <= 0) return;
    if (needs_layout_ || std::abs(w - width_) > 0.5 || std::abs(h - height_) > 0.5) {
        width_ = w;
        height_ = h;
        relayout_now();
    }

    draw_window_background(cr, *pal_, w, h);
    Rect full{0.0, 0.0, static_cast<double>(w), static_cast<double>(h)};
    root_box_->paint(cr, full);

    if (Widget* pop = active_popup()) {
        pop->paint(cr, full);
    }
    if (toast_overlay_->visible()) {
        toast_overlay_->paint(cr, full);
    }

    // Crisp 1px outer CSD border
    Rgba border = pal_->dark ? Rgba{1.0, 1.0, 1.0, 0.12} : Rgba{0.0, 0.0, 0.0, 0.14};
    cairo_set_source_rgba(cr, border.r, border.g, border.b, border.a);
    cairo_set_line_width(cr, 1.0);
    cairo_rectangle(cr, 0.5, 0.5, std::max(0.0, w - 1.0), std::max(0.0, h - 1.0));
    cairo_stroke(cr);
}

void WindowRoot::set_focus(Widget* w) {
    if (focused_ == w) return;
    Widget* prev = focused_;
    focused_ = w;
    if (prev) {
        prev->focused_ = false;
        prev->on_focus_changed(false);
    }
    if (focused_) {
        focused_->focused_ = true;
        focused_->on_focus_changed(true);
    }
}

void WindowRoot::detach_widget(Widget* w) {
    if (destroying_) return;
    if (hovered_ == w) hovered_ = nullptr;
    if (captured_ == w) captured_ = nullptr;
    if (focused_ == w) focused_ = nullptr;
}

ResizeEdge WindowRoot::detect_resize_edge(double x, double y) const {
    constexpr double B = 5.0;
    uint32_t edge = 0;
    if (y < B) edge |= static_cast<uint32_t>(ResizeEdge::Top);
    else if (y >= height_ - B) edge |= static_cast<uint32_t>(ResizeEdge::Bottom);
    if (x < B) edge |= static_cast<uint32_t>(ResizeEdge::Left);
    else if (x >= width_ - B) edge |= static_cast<uint32_t>(ResizeEdge::Right);
    return static_cast<ResizeEdge>(edge);
}

CursorShape WindowRoot::cursor_for_edge(ResizeEdge edge) const {
    switch (edge) {
    case ResizeEdge::Top:         return CursorShape::ResizeN;
    case ResizeEdge::Bottom:      return CursorShape::ResizeS;
    case ResizeEdge::Left:        return CursorShape::ResizeW;
    case ResizeEdge::Right:       return CursorShape::ResizeE;
    case ResizeEdge::TopLeft:     return CursorShape::ResizeNW;
    case ResizeEdge::TopRight:    return CursorShape::ResizeNE;
    case ResizeEdge::BottomLeft:  return CursorShape::ResizeSW;
    case ResizeEdge::BottomRight: return CursorShape::ResizeSE;
    case ResizeEdge::None:
    default:                      return CursorShape::Default;
    }
}

Widget* WindowRoot::active_popup() const {
    if (dropdown_overlay_->is_open()) return dropdown_overlay_.get();
    if (color_popup_->is_open()) return color_popup_.get();
    if (pbo_popup_->is_open()) return pbo_popup_.get();
    return nullptr;
}

Widget* WindowRoot::hit_test_tree(double x, double y) const {
    if (Widget* pop = active_popup()) {
        return pop->hit_test(x, y);
    }
    return root_box_->hit_test(x, y);
}

void WindowRoot::update_hover(double x, double y) {
    Widget* next = hit_test_tree(x, y);
    if (next != hovered_) {
        if (hovered_) {
            hovered_->hovered_ = false;
            hovered_->on_hover_changed(false);
            hovered_->invalidate();
        }
        hovered_ = next;
        if (hovered_) {
            hovered_->hovered_ = true;
            hovered_->on_hover_changed(true);
            hovered_->invalidate();
        }
    }
    if (backend_) {
        backend_->set_cursor(hovered_ ? hovered_->cursor() : CursorShape::Default);
    }
}

void WindowRoot::handle_draw(cairo_t* cr, int w, int h, double) {
    paint_now(cr, w, h);
}

void WindowRoot::handle_resize(int w, int h, double) {
    width_ = w;
    height_ = h;
    relayout_now();
}

void WindowRoot::handle_pointer_move(double x, double y) {
    if (needs_layout_) relayout_now();
    if (captured_) {
        captured_->on_mouse_move(x, y);
        return;
    }
    if (!active_popup()) {
        ResizeEdge edge = detect_resize_edge(x, y);
        if (edge != ResizeEdge::None) {
            if (backend_) backend_->set_cursor(cursor_for_edge(edge));
            return;
        }
    }
    update_hover(x, y);
    if (hovered_) {
        hovered_->on_mouse_move(x, y);
    }
}

void WindowRoot::handle_pointer_button(double x, double y, int button, bool pressed, uint32_t) {
    if (needs_layout_) relayout_now();

    if (pressed) {
        if (button == MouseLeft && !captured_ && !active_popup()) {
            ResizeEdge edge = detect_resize_edge(x, y);
            if (edge != ResizeEdge::None && backend_) {
                backend_->start_resize(edge);
                return;
            }
        }

        if (Widget* pop = active_popup()) {
            if (!pop->bounds().contains(x, y)) {
                close_popups();
                set_focus(nullptr);
                update_hover(x, y);
                invalidate_rect({0, 0, width_, height_});
                return;
            }
        }

        Widget* hit = hit_test_tree(x, y);
        Widget* foc = hit;
        while (foc && !foc->accepts_focus()) foc = foc->parent();
        set_focus(foc);

        for (Widget* w = hit; w; w = w->parent()) {
            if (w->on_mouse_down(x, y, button, ModNone)) {
                captured_ = w;
                break;
            }
        }
        return;
    }

    if (captured_) {
        Widget* cap = captured_;
        captured_ = nullptr;
        cap->on_mouse_up(x, y, button);
    }
    update_hover(x, y);
}

void WindowRoot::handle_pointer_leave() {
    if (hovered_) {
        hovered_->hovered_ = false;
        hovered_->on_hover_changed(false);
        hovered_->invalidate();
        hovered_ = nullptr;
    }
    if (backend_) backend_->set_cursor(CursorShape::Default);
}

void WindowRoot::handle_scroll(double x, double y, double dx, double dy) {
    if (needs_layout_) relayout_now();
    Widget* hit = hit_test_tree(x, y);
    for (Widget* w = hit; w; w = w->parent()) {
        if (w->wants_wheel() && w->on_wheel(x, y, dx, dy)) {
            return;
        }
    }
}

void WindowRoot::handle_key(uint32_t keysym, uint32_t mods, const std::string& utf8, bool pressed) {
    if (Widget* pop = active_popup()) {
        if (focused_ && focused_->on_key(keysym, mods, utf8, pressed)) return;
        if (pop->on_key(keysym, mods, utf8, pressed)) return;
    }
    if (focused_ && focused_->on_key(keysym, mods, utf8, pressed)) {
        return;
    }
    if (on_global_key_ && on_global_key_(keysym, mods, utf8, pressed)) {
        return;
    }
}

void WindowRoot::handle_focus(bool focused) {
    if (!focused && captured_) {
        captured_ = nullptr;
    }
}

} // namespace rc
