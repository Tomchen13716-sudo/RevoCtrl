#include "charts.hpp"
#include "text.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace rc {

// ---------------- RingGauge ----------------

RingGauge::RingGauge(const ThemePalette* pal, int size)
    : Widget(pal), size_(size) {
    set_fixed_size(size, size);
    set_align_h(Align::Center);
    set_align_v(Align::Center);
}

void RingGauge::set_value(double ratio_0_to_1, const std::string& center_text, const std::string& color_hex) {
    double r = std::clamp(ratio_0_to_1, 0.0, 1.0);
    if (std::abs(r - ratio_) < 1e-4 && text_ == center_text && override_color_ == color_hex) {
        return;
    }
    ratio_ = r;
    text_ = center_text;
    override_color_ = color_hex;
    invalidate();
}

Size RingGauge::measure(double, double) {
    return clamp_size({static_cast<double>(size_), static_cast<double>(size_)});
}

void RingGauge::paint(cairo_t* cr, const Rect&) {
    int width = static_cast<int>(std::round(bounds_.w));
    int height = static_cast<int>(std::round(bounds_.h));
    int dim = std::min(width, height);
    if (dim < 24) return;

    cairo_save(cr);
    cairo_translate(cr, bounds_.x, bounds_.y);

    double cx = width * 0.5;
    double cy = height * 0.5;
    double lw = std::max(4.5, dim * 0.095);
    double r = (dim - lw) * 0.5 - 2.0;

    Rgba accent = override_color_.empty() ? pal_->accent_rgba : parse_hex_color(override_color_);
    bool dark = pal_->dark;

    // Background ring track
    cairo_set_line_width(cr, lw);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_source_rgba(cr, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, dark ? 0.11 : 0.09);
    cairo_arc(cr, cx, cy, r, 0, 2.0 * M_PI);
    cairo_stroke(cr);

    // Glow halo + active progress arc from top (-pi/2)
    double start = -M_PI * 0.5;
    double end = start + std::max(0.02, ratio_) * 2.0 * M_PI;
    if (ratio_ > 0.005) {
        cairo_set_line_width(cr, lw + 3.0);
        cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, 0.18);
        cairo_arc(cr, cx, cy, r, start, end);
        cairo_stroke(cr);

        cairo_set_line_width(cr, lw);
        cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, 1.0);
        cairo_arc(cr, cx, cy, r, start, end);
        cairo_stroke(cr);
    }

    // Centered bold numeric readout via TextEngine
    double fs = dim >= 58 ? 13.5 : 11.5;
    if (text_.size() >= 5) fs -= 1.5;
    auto& te = TextEngine::instance();
    TextMetrics tm = te.measure(text_, fs, true, false);
    Rgba fg = pal_->text_primary_rgba;
    te.draw_baseline(cr, cx, cy + (tm.ascent - tm.descent) * 0.45, text_,
                     fs, true, false, fg, 0.0, false, TextAlign::Center);

    cairo_restore(cr);
}

// ---------------- TimeChart ----------------

TimeChart::TimeChart(const ThemePalette* pal, std::string unit, double min_floor,
                     double step, bool sparkline)
    : Widget(pal),
      unit_(std::move(unit)),
      min_floor_(min_floor),
      step_(step),
      sparkline_(sparkline) {
    set_flex_grow(1.0);
}

void TimeChart::update(const std::deque<Sample>& samples, const std::string& custom_color) {
    samples_.assign(samples.begin(), samples.end());
    override_color_ = custom_color;
    invalidate();
}

Size TimeChart::measure(double avail_w, double) {
    return clamp_size({std::max(80.0, avail_w), sparkline_ ? 54.0 : 140.0});
}

void TimeChart::paint(cairo_t* cr, const Rect&) {
    double width = bounds_.w;
    double height = bounds_.h;
    if (width < 40.0 || height < 24.0) return;

    cairo_save(cr);
    cairo_translate(cr, bounds_.x, bounds_.y);
    cairo_rectangle(cr, 0, 0, width, height);
    cairo_clip(cr);

    const double left = sparkline_ ? 4.0 : 36.0;
    const double top = sparkline_ ? 6.0 : 12.0;
    const double right = width - (sparkline_ ? 4.0 : 10.0);
    const double bottom = height - (sparkline_ ? 4.0 : 20.0);

    double low = 1e9, high = -1e9;
    for (const auto& s : samples_) {
        low = std::min(low, s.value);
        high = std::max(high, s.value);
    }
    if (samples_.empty()) {
        low = min_floor_;
        high = min_floor_ + step_;
    }
    double y_min = std::floor(std::min(min_floor_, low) / step_) * step_;
    double y_max = std::ceil(std::max(y_min + step_, high) / step_) * step_;
    if (unit_ == "%") {
        y_min = 0.0;
        y_max = 100.0;
    }

    auto y_of = [&](double v) {
        return bottom - (v - y_min) / std::max(1.0, y_max - y_min) * (bottom - top);
    };

    Rgba accent = override_color_.empty() ? pal_->accent_rgba : parse_hex_color(override_color_);
    bool dark = pal_->dark;
    auto& te = TextEngine::instance();

    if (!sparkline_) {
        double dashes[2] = {3.0, 3.0};
        Rgba lbl_col = dark ? Rgba{0.65, 0.65, 0.68, 0.90} : Rgba{0.35, 0.35, 0.38, 0.90};
        for (double v = y_min; v <= y_max + 0.01; v += step_) {
            double yy = y_of(v);
            cairo_set_source_rgba(cr, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, 0.08);
            cairo_set_line_width(cr, 1.0);
            cairo_set_dash(cr, dashes, 2, 0);
            cairo_move_to(cr, left, yy);
            cairo_line_to(cr, right, yy);
            cairo_stroke(cr);

            cairo_set_dash(cr, nullptr, 0, 0);
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%.0f%s", v, unit_ == "°C" ? "°" : unit_.c_str());
            te.draw_baseline(cr, 2.0, yy + 3.5, buf, 9.5, false, true, lbl_col);
        }

        Rgba time_col = dark ? Rgba{0.60, 0.60, 0.65, 0.85} : Rgba{0.40, 0.40, 0.45, 0.85};
        te.draw_baseline(cr, left, height - 4.0, "-60s", 9.5, false, true, time_col);
        te.draw_baseline(cr, right, height - 4.0, "now", 9.5, false, true, time_col,
                         0.0, false, TextAlign::Right);
    } else {
        cairo_set_source_rgba(cr, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, 0.06);
        cairo_set_line_width(cr, 1.0);
        cairo_move_to(cr, left, bottom);
        cairo_line_to(cr, right, bottom);
        cairo_stroke(cr);
    }

    if (samples_.empty()) {
        cairo_restore(cr);
        return;
    }

    int64_t end_t = samples_.back().time_ms;
    std::vector<std::pair<double, double>> pts;
    for (const auto& s : samples_) {
        if (end_t - s.time_ms <= 60000) {
            double px = right - static_cast<double>(end_t - s.time_ms) / 60000.0 * (right - left);
            double py = std::clamp(y_of(s.value), top, bottom);
            pts.emplace_back(px, py);
        }
    }
    if (pts.empty()) {
        cairo_restore(cr);
        return;
    }

    // Gradient area fill
    cairo_pattern_t* pat = cairo_pattern_create_linear(0, top, 0, bottom);
    cairo_pattern_add_color_stop_rgba(pat, 0.0, accent.r, accent.g, accent.b, 0.30);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, accent.r, accent.g, accent.b, 0.01);
    cairo_move_to(cr, pts.front().first, pts.front().second);
    for (size_t i = 1; i < pts.size(); ++i) {
        cairo_line_to(cr, pts[i].first, pts[i].second);
    }
    cairo_line_to(cr, pts.back().first, bottom);
    cairo_line_to(cr, pts.front().first, bottom);
    cairo_close_path(cr);
    cairo_set_source(cr, pat);
    cairo_fill(cr);
    cairo_pattern_destroy(pat);

    // Line stroke
    cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, 1.0);
    cairo_set_line_width(cr, 2.0);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, pts.front().first, pts.front().second);
    for (size_t i = 1; i < pts.size(); ++i) {
        cairo_line_to(cr, pts[i].first, pts[i].second);
    }
    cairo_stroke(cr);

    // Live endpoint dot + glow halo
    auto last = pts.back();
    cairo_arc(cr, last.first, last.second, 4.0, 0, 2.0 * M_PI);
    cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, 1.0);
    cairo_fill(cr);
    cairo_arc(cr, last.first, last.second, 6.5, 0, 2.0 * M_PI);
    cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, 0.25);
    cairo_fill(cr);

    cairo_restore(cr);
}

// ---------------- FanCurveWidget ----------------

static constexpr int CURVE_MIN_C = 20;
static constexpr int CURVE_MAX_C = 105;
static constexpr double PLOT_LEFT = 34.0;
static constexpr double PLOT_TOP = 12.0;
static constexpr double PLOT_RIGHT_PAD = 12.0;
static constexpr double PLOT_BOT_PAD = 22.0;

FanCurveWidget::FanCurveWidget(const ThemePalette* pal, ChangeCb cb, int height)
    : Widget(pal), pref_h_(height), on_change_(std::move(cb)) {
    set_cursor(CursorShape::Pointer);
    set_flex_grow(1.0);
}

void FanCurveWidget::set_data(const std::vector<CurvePt>& pts, std::optional<double> live_c, bool disabled) {
    if (dragging_ < 0) {
        points_ = pts;
        if (selected_ >= static_cast<int>(points_.size())) {
            selected_ = std::max(0, static_cast<int>(points_.size()) - 1);
        }
    }
    live_c_ = live_c;
    disabled_ = disabled;
    invalidate();
}

void FanCurveWidget::set_selected(int idx) {
    if (idx >= 0 && idx < static_cast<int>(points_.size())) {
        selected_ = idx;
        invalidate();
    }
}

double FanCurveWidget::x_of(int c, int w) const {
    double pr = std::max(PLOT_LEFT + 20.0, w - PLOT_RIGHT_PAD);
    double ratio = static_cast<double>(std::clamp(c, CURVE_MIN_C, CURVE_MAX_C) - CURVE_MIN_C) /
                   (CURVE_MAX_C - CURVE_MIN_C);
    return PLOT_LEFT + ratio * (pr - PLOT_LEFT);
}

double FanCurveWidget::y_of(int duty, int h) const {
    double pb = std::max(PLOT_TOP + 20.0, h - PLOT_BOT_PAD);
    double ratio = std::clamp(duty, 0, 100) / 100.0;
    return pb - ratio * (pb - PLOT_TOP);
}

int FanCurveWidget::temp_at(double px, int w) const {
    double pr = std::max(PLOT_LEFT + 20.0, w - PLOT_RIGHT_PAD);
    double ratio = (px - PLOT_LEFT) / std::max(1.0, pr - PLOT_LEFT);
    return std::clamp(static_cast<int>(std::llround(CURVE_MIN_C + ratio * (CURVE_MAX_C - CURVE_MIN_C))),
                      CURVE_MIN_C, CURVE_MAX_C);
}

int FanCurveWidget::duty_at(double py, int h) const {
    double pb = std::max(PLOT_TOP + 20.0, h - PLOT_BOT_PAD);
    double ratio = (pb - py) / std::max(1.0, pb - PLOT_TOP);
    return std::clamp(static_cast<int>(std::llround(ratio * 100.0)), 0, 100);
}

void FanCurveWidget::move_point(int idx, int c, int duty) {
    if (idx < 0 || idx >= static_cast<int>(points_.size())) return;
    int low = idx > 0 ? points_[idx - 1].c + 1 : CURVE_MIN_C;
    int high = idx + 1 < static_cast<int>(points_.size()) ? points_[idx + 1].c - 1 : CURVE_MAX_C;
    points_[idx].c = (high < low) ? points_[idx].c : std::clamp(c, low, high);
    points_[idx].duty = std::clamp(duty, 0, 100);
    invalidate();
}

Size FanCurveWidget::measure(double avail_w, double) {
    return clamp_size({std::max(140.0, avail_w), static_cast<double>(pref_h_)});
}

bool FanCurveWidget::on_mouse_down(double abs_x, double abs_y, int button, uint32_t) {
    if (disabled_) return false;
    double x = abs_x - bounds_.x;
    double y = abs_y - bounds_.y;
    int w = static_cast<int>(std::round(bounds_.w));
    int h = static_cast<int>(std::round(bounds_.h));
    if (w < 80 || h < 60) return false;

    if (button == MouseRight) {
        if (points_.size() <= 2) return false;
        for (int i = 0; i < static_cast<int>(points_.size()); ++i) {
            double dist = std::hypot(x - x_of(points_[i].c, w), y - y_of(points_[i].duty, h));
            if (dist < 14.0) {
                points_.erase(points_.begin() + i);
                selected_ = std::min(i, static_cast<int>(points_.size()) - 1);
                if (on_change_) on_change_(points_, selected_);
                invalidate();
                return true;
            }
        }
        return false;
    }

    if (button != MouseLeft) return false;

    int hit = -1;
    double best_d = 14.0;
    for (int i = 0; i < static_cast<int>(points_.size()); ++i) {
        double dist = std::hypot(x - x_of(points_[i].c, w), y - y_of(points_[i].duty, h));
        if (dist < best_d) {
            best_d = dist;
            hit = i;
        }
    }
    if (hit >= 0) {
        dragging_ = hit;
        selected_ = hit;
        if (on_change_) on_change_(points_, selected_);
        invalidate();
        return true;
    }

    // Clicked empty area -> insert point (>= 2°C apart from existing)
    int nc = temp_at(x, w);
    int nd = duty_at(y, h);
    for (const auto& p : points_) {
        if (std::abs(p.c - nc) < 2) return true;
    }
    size_t pos = 0;
    while (pos < points_.size() && points_[pos].c < nc) ++pos;
    points_.insert(points_.begin() + static_cast<long>(pos), {nc, nd});
    selected_ = static_cast<int>(pos);
    dragging_ = static_cast<int>(pos);
    if (on_change_) on_change_(points_, selected_);
    invalidate();
    return true;
}

bool FanCurveWidget::on_mouse_move(double abs_x, double abs_y) {
    if (disabled_ || dragging_ < 0 || dragging_ >= static_cast<int>(points_.size())) return false;
    double x = abs_x - bounds_.x;
    double y = abs_y - bounds_.y;
    int w = static_cast<int>(std::round(bounds_.w));
    int h = static_cast<int>(std::round(bounds_.h));
    int prev_c = points_[dragging_].c;
    int prev_d = points_[dragging_].duty;
    move_point(dragging_, temp_at(x, w), duty_at(y, h));
    if ((points_[dragging_].c != prev_c || points_[dragging_].duty != prev_d) && on_change_) {
        on_change_(points_, selected_);
    }
    return true;
}

bool FanCurveWidget::on_mouse_up(double, double, int button) {
    if (button == MouseLeft && dragging_ >= 0) {
        dragging_ = -1;
        if (on_change_) on_change_(points_, selected_);
        invalidate();
        return true;
    }
    return false;
}

void FanCurveWidget::paint(cairo_t* cr, const Rect&) {
    int w = static_cast<int>(std::round(bounds_.w));
    int h = static_cast<int>(std::round(bounds_.h));
    if (w < 80 || h < 60) return;

    cairo_save(cr);
    cairo_translate(cr, bounds_.x, bounds_.y);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_clip(cr);

    double pr = w - PLOT_RIGHT_PAD;
    double pb = h - PLOT_BOT_PAD;
    bool dark = pal_->dark;
    auto& te = TextEngine::instance();

    // Plot backdrop
    Rgba backdrop = dark ? Rgba{0.10, 0.10, 0.12, 1.0} : Rgba{0.94, 0.95, 0.97, 1.0};
    fill_rounded(cr, {PLOT_LEFT, PLOT_TOP, pr - PLOT_LEFT, pb - PLOT_TOP}, 8.0, backdrop);

    Rgba lbl_col = dark ? Rgba{0.62, 0.62, 0.65, 0.95} : Rgba{0.38, 0.38, 0.42, 0.95};
    for (int d : {0, 25, 50, 75, 100}) {
        double yy = y_of(d, h);
        cairo_set_source_rgba(cr, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, 0.08);
        cairo_set_line_width(cr, 1.0);
        cairo_move_to(cr, PLOT_LEFT, yy);
        cairo_line_to(cr, pr, yy);
        cairo_stroke(cr);

        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", d);
        te.draw_baseline(cr, 2.0, yy + 3.5, buf, 9.5, false, true, lbl_col);
    }

    for (int c : {30, 45, 60, 75, 90, 105}) {
        double xx = x_of(c, w);
        cairo_set_source_rgba(cr, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, dark ? 1.0 : 0.0, 0.07);
        cairo_set_line_width(cr, 1.0);
        cairo_move_to(cr, xx, PLOT_TOP);
        cairo_line_to(cr, xx, pb);
        cairo_stroke(cr);

        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d°", c);
        te.draw_baseline(cr, xx, h - 5.0, buf, 9.5, false, true, lbl_col,
                         0.0, false, TextAlign::Center);
    }

    if (points_.empty()) {
        cairo_restore(cr);
        return;
    }

    Rgba accent = pal_->accent_rgba;
    double alpha = disabled_ ? 0.45 : 1.0;

    // Area under curve
    cairo_pattern_t* pat = cairo_pattern_create_linear(0, PLOT_TOP, 0, pb);
    cairo_pattern_add_color_stop_rgba(pat, 0.0, accent.r, accent.g, accent.b, 0.28 * alpha);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, accent.r, accent.g, accent.b, 0.03 * alpha);
    cairo_move_to(cr, x_of(points_.front().c, w), y_of(points_.front().duty, h));
    for (size_t i = 1; i < points_.size(); ++i) {
        cairo_line_to(cr, x_of(points_[i].c, w), y_of(points_[i].duty, h));
    }
    cairo_line_to(cr, x_of(points_.back().c, w), pb);
    cairo_line_to(cr, x_of(points_.front().c, w), pb);
    cairo_close_path(cr);
    cairo_set_source(cr, pat);
    cairo_fill(cr);
    cairo_pattern_destroy(pat);

    // Curve line
    cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, alpha);
    cairo_set_line_width(cr, 2.2);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, x_of(points_.front().c, w), y_of(points_.front().duty, h));
    for (size_t i = 1; i < points_.size(); ++i) {
        cairo_line_to(cr, x_of(points_[i].c, w), y_of(points_[i].duty, h));
    }
    cairo_stroke(cr);

    // Live temp dashed amber crosshair
    if (live_c_.has_value()) {
        double lc = *live_c_;
        double lx = x_of(static_cast<int>(std::llround(lc)), w);
        int ld = curve_duty(points_, lc);
        double ly = y_of(ld, h);
        double dashes[2] = {3.0, 3.0};
        cairo_set_source_rgba(cr, 1.0, 0.62, 0.04, 0.85);
        cairo_set_line_width(cr, 1.2);
        cairo_set_dash(cr, dashes, 2, 0);
        cairo_move_to(cr, lx, PLOT_TOP);
        cairo_line_to(cr, lx, pb);
        cairo_stroke(cr);
        cairo_set_dash(cr, nullptr, 0, 0);
        cairo_arc(cr, lx, ly, 4.5, 0, 2.0 * M_PI);
        cairo_fill(cr);
    }

    // Control handles
    for (int i = 0; i < static_cast<int>(points_.size()); ++i) {
        double hx = x_of(points_[i].c, w);
        double hy = y_of(points_[i].duty, h);
        bool sel = (i == selected_);
        if (sel) {
            cairo_arc(cr, hx, hy, 8.5, 0, 2.0 * M_PI);
            cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, 0.25 * alpha);
            cairo_fill(cr);
        }
        cairo_arc(cr, hx, hy, sel ? 5.5 : 4.5, 0, 2.0 * M_PI);
        if (sel) {
            cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, alpha);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, alpha);
            cairo_set_line_width(cr, 1.5);
            cairo_arc(cr, hx, hy, 5.5, 0, 2.0 * M_PI);
            cairo_stroke(cr);
        } else {
            cairo_set_source_rgba(cr, dark ? 0.18 : 1.0, dark ? 0.18 : 1.0, dark ? 0.21 : 1.0, alpha);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, accent.r, accent.g, accent.b, alpha);
            cairo_set_line_width(cr, 2.0);
            cairo_stroke(cr);
        }
    }

    cairo_restore(cr);
}

} // namespace rc
