#pragma once
#include "state.hpp"
#include "theme.hpp"
#include "ui.hpp"
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace rc {

class RingGauge : public Widget {
public:
    explicit RingGauge(const ThemePalette* pal, int size = 62);

    void set_value(double ratio_0_to_1, const std::string& center_text, const std::string& color_hex = "");
    void queue_redraw() { invalidate(); }

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    int size_;
    double ratio_ = 0.0;
    std::string text_ = "—";
    std::string override_color_;
};

class TimeChart : public Widget {
public:
    TimeChart(const ThemePalette* pal, std::string unit, double min_floor,
              double step, bool sparkline = false);

    void update(const std::deque<Sample>& samples, const std::string& custom_color = "");
    void queue_redraw() { invalidate(); }

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;

private:
    std::string unit_;
    double min_floor_ = 0.0;
    double step_ = 20.0;
    bool sparkline_ = false;
    std::vector<Sample> samples_;
    std::string override_color_;
};

class FanCurveWidget : public Widget {
public:
    using ChangeCb = std::function<void(const std::vector<CurvePt>& pts, int selected_idx)>;

    FanCurveWidget(const ThemePalette* pal, ChangeCb cb, int height = 180);

    void set_data(const std::vector<CurvePt>& pts, std::optional<double> live_c, bool disabled);
    void set_selected(int idx);
    int selected() const { return selected_; }
    const std::vector<CurvePt>& points() const { return points_; }
    void queue_redraw() { invalidate(); }

    int temp_at(double px, int w) const;
    int duty_at(double py, int h) const;
    double x_of(int c, int w) const;
    double y_of(int duty, int h) const;
    void move_point(int idx, int c, int duty);

    Size measure(double avail_w, double avail_h) override;
    void paint(cairo_t* cr, const Rect& dirty) override;
    bool on_mouse_down(double x, double y, int button, uint32_t mods) override;
    bool on_mouse_move(double x, double y) override;
    bool on_mouse_up(double x, double y, int button) override;

private:
    int pref_h_ = 180;
    ChangeCb on_change_;
    std::vector<CurvePt> points_;
    std::optional<double> live_c_;
    bool disabled_ = false;
    int selected_ = 0;
    int dragging_ = -1;
};

} // namespace rc
