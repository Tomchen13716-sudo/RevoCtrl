#pragma once
#include "backend.hpp"
#include "text.hpp"
#include <cairo/cairo.h>
#include <string>
#include <utility>

namespace rc {

enum class HeroTint {
    None,
    Cpu,
    Gpu,
    Fan,
    Pwr,
};

enum class PillKind {
    Muted,
    Good,
    Warn,
    Danger,
    Accent,
};

enum class CapsuleTone {
    Accent,
    Cyan,
    Amber,
    Green,
};

struct ThemePalette {
    bool dark = true;
    std::string accent = "#0A84FF";
    std::string accent_text = "#409CFF";
    std::string card_bg = "#20242E";
    std::string inset_bg = "#2A2F3D";
    std::string grid_line = "rgba(255,255,255,0.08)";
    std::string text_primary = "#F5F7FA";
    std::string text_muted = "#9AA3B5";
    std::string good = "#30D158";
    std::string warn = "#FF9F0A";
    std::string danger = "#FF453A";

    // Pre-parsed RGBA tokens for fast Cairo painting
    Rgba win_bg_top{0.067, 0.082, 0.118, 1.0};   // #11151E
    Rgba win_bg_mid{0.090, 0.110, 0.157, 1.0};   // #171C28
    Rgba win_bg_bot{0.071, 0.090, 0.133, 1.0};   // #121722
    Rgba header_bg{0.078, 0.094, 0.133, 0.94};
    Rgba card_top{0.141, 0.161, 0.212, 0.90};
    Rgba card_bot{0.102, 0.118, 0.157, 0.93};
    Rgba card_border{1.0, 1.0, 1.0, 0.09};
    Rgba card_shadow{0.0, 0.0, 0.0, 0.26};
    Rgba inset_bg_rgba{1.0, 1.0, 1.0, 0.045};
    Rgba inset_border{1.0, 1.0, 1.0, 0.07};
    Rgba grid_line_rgba{1.0, 1.0, 1.0, 0.08};
    Rgba divider{1.0, 1.0, 1.0, 0.08};

    Rgba accent_rgba{0.039, 0.518, 1.0, 1.0};
    Rgba accent_grad_top{0.145, 0.588, 1.0, 1.0};
    Rgba text_primary_rgba{0.961, 0.969, 0.980, 1.0};
    Rgba text_muted_rgba{0.604, 0.639, 0.710, 1.0};
    Rgba good_rgba{0.188, 0.820, 0.345, 1.0};
    Rgba warn_rgba{1.0, 0.624, 0.039, 1.0};
    Rgba danger_rgba{1.0, 0.271, 0.227, 1.0};

    Rgba ctrl_bg{1.0, 1.0, 1.0, 0.07};
    Rgba ctrl_hover{1.0, 1.0, 1.0, 0.12};
    Rgba ctrl_border{1.0, 1.0, 1.0, 0.11};
    Rgba entry_bg{1.0, 1.0, 1.0, 0.08};
    Rgba entry_border{1.0, 1.0, 1.0, 0.13};
    Rgba seg_bg{1.0, 1.0, 1.0, 0.06};
    Rgba seg_border{1.0, 1.0, 1.0, 0.08};

    Rgba trough_bg{1.0, 1.0, 1.0, 0.09};
    Rgba trough_border{1.0, 1.0, 1.0, 0.10};

    Rgba popup_bg{0.114, 0.133, 0.180, 0.98};
    Rgba popup_border{1.0, 1.0, 1.0, 0.14};
    Rgba diff_bg{0.118, 0.149, 0.204, 1.0};
    Rgba scrollbar{1.0, 1.0, 1.0, 0.24};
    Rgba scrollbar_hover{1.0, 1.0, 1.0, 0.42};
};

class ThemeEngine {
public:
    ThemeEngine() { apply("dark", "#0A84FF"); }
    void init() {}
    void apply(const std::string& mode, const std::string& accent_hex);
    const ThemePalette& palette() const { return pal_; }
    const ThemePalette* palette_ptr() const { return &pal_; }

private:
    ThemePalette pal_;
    std::string last_mode_;
    std::string last_accent_;
};

// Color utilities
Rgba parse_hex_color(const std::string& hex, double alpha = 1.0,
                     Rgba fallback = {0.039, 0.518, 1.0, 1.0});
std::string format_hex_color(const Rgba& c);
Rgba shade_color(const Rgba& c, double factor);
Rgba mix_color(const Rgba& a, const Rgba& b, double t);
Rgba with_alpha(Rgba c, double a);

// Cairo drawing primitives
void rounded_rect_path(cairo_t* cr, const Rect& r, double radius);
void fill_rounded(cairo_t* cr, const Rect& r, double radius, const Rgba& color);
void fill_rounded_grad_v(cairo_t* cr, const Rect& r, double radius, const Rgba& top, const Rgba& bot);
void fill_rounded_grad_h(cairo_t* cr, const Rect& r, double radius, const Rgba& left, const Rgba& right);
void fill_rounded_grad_diag(cairo_t* cr, const Rect& r, double radius, const Rgba& tl, const Rgba& br);
void stroke_rounded(cairo_t* cr, const Rect& r, double radius, double width, const Rgba& color);

void draw_window_background(cairo_t* cr, const ThemePalette& pal, int w, int h);
void draw_card(cairo_t* cr, const ThemePalette& pal, const Rect& r,
               HeroTint tint = HeroTint::None, bool inset = false, double radius = 15.0);
void draw_pill(cairo_t* cr, const ThemePalette& pal, const Rect& r,
               const std::string& text, PillKind kind, double font_size = 11.0);

std::pair<Rgba, Rgba> capsule_gradient(const ThemePalette& pal, CapsuleTone tone);
std::pair<Rgba, Rgba> co_tile_colors(const ThemePalette& pal, int val, bool loaded);

} // namespace rc
