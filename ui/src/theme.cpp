#include "theme.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace rc {

static bool system_prefers_dark() {
    if (const char* gtk_theme = std::getenv("GTK_THEME")) {
        std::string s(gtk_theme);
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
        if (s.find("light") != std::string::npos && s.find("dark") == std::string::npos) {
            return false;
        }
    }
    return true;
}

Rgba parse_hex_color(const std::string& hex, double alpha, Rgba fallback) {
    if (hex.size() == 7 && hex[0] == '#') {
        unsigned r = 0, g = 0, b = 0;
        if (std::sscanf(hex.c_str() + 1, "%02x%02x%02x", &r, &g, &b) == 3) {
            return {r / 255.0, g / 255.0, b / 255.0, alpha};
        }
    }
    fallback.a = alpha;
    return fallback;
}

std::string format_hex_color(const Rgba& c) {
    auto ch = [](double v) {
        return std::clamp(static_cast<int>(std::llround(v * 255.0)), 0, 255);
    };
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", ch(c.r), ch(c.g), ch(c.b));
    return buf;
}

Rgba shade_color(const Rgba& c, double factor) {
    return {
        std::clamp(c.r * factor, 0.0, 1.0),
        std::clamp(c.g * factor, 0.0, 1.0),
        std::clamp(c.b * factor, 0.0, 1.0),
        c.a,
    };
}

Rgba mix_color(const Rgba& a, const Rgba& b, double t) {
    t = std::clamp(t, 0.0, 1.0);
    return {
        a.r + (b.r - a.r) * t,
        a.g + (b.g - a.g) * t,
        a.b + (b.b - a.b) * t,
        a.a + (b.a - a.a) * t,
    };
}

Rgba with_alpha(Rgba c, double a) {
    c.a = a;
    return c;
}

void ThemeEngine::apply(const std::string& mode, const std::string& accent_hex) {
    bool dark = (mode == "dark") || (mode == "system" && system_prefers_dark()) || (mode != "light");
    std::string acc = (accent_hex.size() == 7 && accent_hex[0] == '#')
        ? accent_hex
        : (dark ? "#0A84FF" : "#007AFF");
    std::string resolved_mode = dark ? "dark" : "light";
    if (last_mode_ == resolved_mode && last_accent_ == acc) {
        return;
    }
    last_mode_ = resolved_mode;
    last_accent_ = acc;

    pal_.dark = dark;
    pal_.accent = acc;
    pal_.accent_text = acc;
    pal_.accent_rgba = parse_hex_color(acc, 1.0);
    pal_.accent_grad_top = dark
        ? mix_color(pal_.accent_rgba, {1.0, 1.0, 1.0, 1.0}, 0.14)
        : mix_color(pal_.accent_rgba, {1.0, 1.0, 1.0, 1.0}, 0.12);

    if (dark) {
        pal_.card_bg = "#20242E";
        pal_.inset_bg = "#2A2F3D";
        pal_.grid_line = "rgba(255,255,255,0.08)";
        pal_.text_primary = "#F5F7FA";
        pal_.text_muted = "#9AA3B5";
        pal_.good = "#30D158";
        pal_.warn = "#FF9F0A";
        pal_.danger = "#FF453A";

        pal_.win_bg_top = parse_hex_color("#11151E");
        pal_.win_bg_mid = parse_hex_color("#171C28");
        pal_.win_bg_bot = parse_hex_color("#121722");
        pal_.header_bg = {20.0 / 255.0, 24.0 / 255.0, 34.0 / 255.0, 0.94};
        pal_.card_top = {36.0 / 255.0, 41.0 / 255.0, 54.0 / 255.0, 0.90};
        pal_.card_bot = {26.0 / 255.0, 30.0 / 255.0, 40.0 / 255.0, 0.94};
        pal_.card_border = {1.0, 1.0, 1.0, 0.09};
        pal_.card_shadow = {0.0, 0.0, 0.0, 0.26};
        pal_.inset_bg_rgba = {1.0, 1.0, 1.0, 0.045};
        pal_.inset_border = {1.0, 1.0, 1.0, 0.07};
        pal_.grid_line_rgba = {1.0, 1.0, 1.0, 0.08};
        pal_.divider = {1.0, 1.0, 1.0, 0.08};

        pal_.text_primary_rgba = parse_hex_color("#F5F7FA");
        pal_.text_muted_rgba = parse_hex_color("#9AA3B5");
        pal_.good_rgba = parse_hex_color("#30D158");
        pal_.warn_rgba = parse_hex_color("#FF9F0A");
        pal_.danger_rgba = parse_hex_color("#FF453A");

        pal_.ctrl_bg = {1.0, 1.0, 1.0, 0.07};
        pal_.ctrl_hover = {1.0, 1.0, 1.0, 0.13};
        pal_.ctrl_border = {1.0, 1.0, 1.0, 0.11};
        pal_.entry_bg = {1.0, 1.0, 1.0, 0.08};
        pal_.entry_border = {1.0, 1.0, 1.0, 0.13};
        pal_.seg_bg = {1.0, 1.0, 1.0, 0.06};
        pal_.seg_border = {1.0, 1.0, 1.0, 0.08};
        pal_.trough_bg = {1.0, 1.0, 1.0, 0.09};
        pal_.trough_border = {1.0, 1.0, 1.0, 0.10};

        pal_.popup_bg = {29.0 / 255.0, 34.0 / 255.0, 46.0 / 255.0, 0.98};
        pal_.popup_border = {1.0, 1.0, 1.0, 0.14};
        pal_.diff_bg = parse_hex_color("#1E2634");
        pal_.scrollbar = {1.0, 1.0, 1.0, 0.24};
        pal_.scrollbar_hover = {1.0, 1.0, 1.0, 0.42};
    } else {
        pal_.card_bg = "#FFFFFF";
        pal_.inset_bg = "#ECEFF6";
        pal_.grid_line = "rgba(0,0,0,0.08)";
        pal_.text_primary = "#1A1D24";
        pal_.text_muted = "#636B78";
        pal_.good = "#28CD41";
        pal_.warn = "#FF9500";
        pal_.danger = "#FF3B30";

        pal_.win_bg_top = parse_hex_color("#E7EDF6");
        pal_.win_bg_mid = parse_hex_color("#F3F5FA");
        pal_.win_bg_bot = parse_hex_color("#EAEEF6");
        pal_.header_bg = {246.0 / 255.0, 248.0 / 255.0, 252.0 / 255.0, 0.94};
        pal_.card_top = {1.0, 1.0, 1.0, 0.90};
        pal_.card_bot = {1.0, 1.0, 1.0, 0.94};
        pal_.card_border = {0.0, 0.0, 0.0, 0.08};
        pal_.card_shadow = {15.0 / 255.0, 23.0 / 255.0, 42.0 / 255.0, 0.06};
        pal_.inset_bg_rgba = {15.0 / 255.0, 23.0 / 255.0, 42.0 / 255.0, 0.04};
        pal_.inset_border = {0.0, 0.0, 0.0, 0.06};
        pal_.grid_line_rgba = {0.0, 0.0, 0.0, 0.08};
        pal_.divider = {0.0, 0.0, 0.0, 0.07};

        pal_.text_primary_rgba = parse_hex_color("#1A1D24");
        pal_.text_muted_rgba = parse_hex_color("#636B78");
        pal_.good_rgba = parse_hex_color("#28CD41");
        pal_.warn_rgba = parse_hex_color("#FF9500");
        pal_.danger_rgba = parse_hex_color("#FF3B30");

        pal_.ctrl_bg = {0.0, 0.0, 0.0, 0.05};
        pal_.ctrl_hover = {0.0, 0.0, 0.0, 0.09};
        pal_.ctrl_border = {0.0, 0.0, 0.0, 0.10};
        pal_.entry_bg = {1.0, 1.0, 1.0, 0.95};
        pal_.entry_border = {0.0, 0.0, 0.0, 0.12};
        pal_.seg_bg = {0.0, 0.0, 0.0, 0.055};
        pal_.seg_border = {0.0, 0.0, 0.0, 0.06};
        pal_.trough_bg = {28.0 / 255.0, 34.0 / 255.0, 48.0 / 255.0, 0.38};
        pal_.trough_border = {0.0, 0.0, 0.0, 0.10};

        pal_.popup_bg = {1.0, 1.0, 1.0, 0.98};
        pal_.popup_border = {0.0, 0.0, 0.0, 0.12};
        pal_.diff_bg = parse_hex_color("#EAF3FF");
        pal_.scrollbar = {0.0, 0.0, 0.0, 0.24};
        pal_.scrollbar_hover = {0.0, 0.0, 0.0, 0.42};
    }
}

void rounded_rect_path(cairo_t* cr, const Rect& r, double radius) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    double rad = std::min({radius, r.w * 0.5, r.h * 0.5});
    if (rad <= 0.0) {
        cairo_rectangle(cr, r.x, r.y, r.w, r.h);
        return;
    }
    const double x = r.x;
    const double y = r.y;
    const double x2 = r.x + r.w;
    const double y2 = r.y + r.h;
    constexpr double deg = M_PI / 180.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x2 - rad, y + rad, rad, -90.0 * deg, 0.0 * deg);
    cairo_arc(cr, x2 - rad, y2 - rad, rad, 0.0 * deg, 90.0 * deg);
    cairo_arc(cr, x + rad, y2 - rad, rad, 90.0 * deg, 180.0 * deg);
    cairo_arc(cr, x + rad, y + rad, rad, 180.0 * deg, 270.0 * deg);
    cairo_close_path(cr);
}

void fill_rounded(cairo_t* cr, const Rect& r, double radius, const Rgba& color) {
    if (r.w <= 0.0 || r.h <= 0.0 || color.a <= 0.0) return;
    rounded_rect_path(cr, r, radius);
    cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a);
    cairo_fill(cr);
}

void fill_rounded_grad_v(cairo_t* cr, const Rect& r, double radius, const Rgba& top, const Rgba& bot) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    cairo_pattern_t* pat = cairo_pattern_create_linear(r.x, r.y, r.x, r.y + r.h);
    cairo_pattern_add_color_stop_rgba(pat, 0.0, top.r, top.g, top.b, top.a);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, bot.r, bot.g, bot.b, bot.a);
    rounded_rect_path(cr, r, radius);
    cairo_set_source(cr, pat);
    cairo_fill(cr);
    cairo_pattern_destroy(pat);
}

void fill_rounded_grad_h(cairo_t* cr, const Rect& r, double radius, const Rgba& left, const Rgba& right) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    cairo_pattern_t* pat = cairo_pattern_create_linear(r.x, r.y, r.x + r.w, r.y);
    cairo_pattern_add_color_stop_rgba(pat, 0.0, left.r, left.g, left.b, left.a);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, right.r, right.g, right.b, right.a);
    rounded_rect_path(cr, r, radius);
    cairo_set_source(cr, pat);
    cairo_fill(cr);
    cairo_pattern_destroy(pat);
}

void fill_rounded_grad_diag(cairo_t* cr, const Rect& r, double radius, const Rgba& tl, const Rgba& br) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    cairo_pattern_t* pat = cairo_pattern_create_linear(r.x, r.y, r.x + r.w * 0.65, r.y + r.h);
    cairo_pattern_add_color_stop_rgba(pat, 0.0, tl.r, tl.g, tl.b, tl.a);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, br.r, br.g, br.b, br.a);
    rounded_rect_path(cr, r, radius);
    cairo_set_source(cr, pat);
    cairo_fill(cr);
    cairo_pattern_destroy(pat);
}

void stroke_rounded(cairo_t* cr, const Rect& r, double radius, double width, const Rgba& color) {
    if (r.w <= 0.0 || r.h <= 0.0 || width <= 0.0 || color.a <= 0.0) return;
    double half = width * 0.5;
    Rect inset{r.x + half, r.y + half, std::max(0.0, r.w - width), std::max(0.0, r.h - width)};
    if (inset.w <= 0.0 || inset.h <= 0.0) return;
    rounded_rect_path(cr, inset, std::max(0.0, radius - half));
    cairo_set_source_rgba(cr, color.r, color.g, color.b, color.a);
    cairo_set_line_width(cr, width);
    cairo_stroke(cr);
}

void draw_window_background(cairo_t* cr, const ThemePalette& pal, int w, int h) {
    if (w <= 0 || h <= 0) return;
    cairo_pattern_t* pat = cairo_pattern_create_linear(0, 0, w * 0.45, h);
    cairo_pattern_add_color_stop_rgba(pat, 0.0, pal.win_bg_top.r, pal.win_bg_top.g, pal.win_bg_top.b, 1.0);
    cairo_pattern_add_color_stop_rgba(pat, 0.57, pal.win_bg_mid.r, pal.win_bg_mid.g, pal.win_bg_mid.b, 1.0);
    cairo_pattern_add_color_stop_rgba(pat, 1.0, pal.win_bg_bot.r, pal.win_bg_bot.g, pal.win_bg_bot.b, 1.0);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_set_source(cr, pat);
    cairo_fill(cr);
    cairo_pattern_destroy(pat);
}

void draw_card(cairo_t* cr, const ThemePalette& pal, const Rect& r,
               HeroTint tint, bool inset, double radius) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    if (inset) {
        fill_rounded(cr, r, radius, pal.inset_bg_rgba);
        stroke_rounded(cr, r, radius, 1.0, pal.inset_border);
        return;
    }

    // Subtle soft drop shadow
    Rect shadow_r{r.x, r.y + 2.0, r.w, r.h};
    fill_rounded(cr, shadow_r, radius + 1.0, with_alpha(pal.card_shadow, pal.card_shadow.a * 0.55));

    Rgba top = pal.card_top;
    Rgba bot = pal.card_bot;
    Rgba border = pal.card_border;

    if (tint != HeroTint::None) {
        if (pal.dark) {
            bot = {24.0 / 255.0, 29.0 / 255.0, 42.0 / 255.0, 0.94};
            switch (tint) {
            case HeroTint::Cpu:
                top = {22.0 / 255.0, 52.0 / 255.0, 96.0 / 255.0, 0.62};
                border = {88.0 / 255.0, 166.0 / 255.0, 1.0, 0.24};
                break;
            case HeroTint::Gpu:
                top = {44.0 / 255.0, 44.0 / 255.0, 82.0 / 255.0, 0.58};
                border = {138.0 / 255.0, 162.0 / 255.0, 1.0, 0.22};
                break;
            case HeroTint::Fan:
                top = {16.0 / 255.0, 66.0 / 255.0, 84.0 / 255.0, 0.56};
                border = {84.0 / 255.0, 214.0 / 255.0, 1.0, 0.22};
                break;
            case HeroTint::Pwr:
                top = {18.0 / 255.0, 74.0 / 255.0, 56.0 / 255.0, 0.54};
                border = {58.0 / 255.0, 217.0 / 255.0, 128.0 / 255.0, 0.22};
                break;
            case HeroTint::None:
                break;
            }
        } else {
            bot = {1.0, 1.0, 1.0, 0.94};
            switch (tint) {
            case HeroTint::Cpu:
                top = {226.0 / 255.0, 240.0 / 255.0, 1.0, 0.92};
                border = {10.0 / 255.0, 132.0 / 255.0, 1.0, 0.22};
                break;
            case HeroTint::Gpu:
                top = {235.0 / 255.0, 238.0 / 255.0, 1.0, 0.92};
                border = {88.0 / 255.0, 86.0 / 255.0, 214.0 / 255.0, 0.20};
                break;
            case HeroTint::Fan:
                top = {224.0 / 255.0, 247.0 / 255.0, 1.0, 0.92};
                border = {0.0, 174.0 / 255.0, 239.0 / 255.0, 0.22};
                break;
            case HeroTint::Pwr:
                top = {224.0 / 255.0, 249.0 / 255.0, 235.0 / 255.0, 0.92};
                border = {40.0 / 255.0, 205.0 / 255.0, 65.0 / 255.0, 0.22};
                break;
            case HeroTint::None:
                break;
            }
        }
    }

    fill_rounded_grad_diag(cr, r, radius, top, bot);
    stroke_rounded(cr, r, radius, 1.0, border);
}

void draw_pill(cairo_t* cr, const ThemePalette& pal, const Rect& r,
               const std::string& text, PillKind kind, double font_size) {
    if (r.w <= 0.0 || r.h <= 0.0) return;
    Rgba bg, fg, br{0, 0, 0, 0};
    switch (kind) {
    case PillKind::Muted:
        bg = pal.dark ? Rgba{1.0, 1.0, 1.0, 0.08} : Rgba{0.0, 0.0, 0.0, 0.06};
        fg = pal.dark ? parse_hex_color("#AEAEB2") : parse_hex_color("#636366");
        break;
    case PillKind::Good:
        bg = with_alpha(pal.good_rgba, pal.dark ? 0.16 : 0.14);
        fg = pal.dark ? pal.good_rgba : parse_hex_color("#17822A");
        br = with_alpha(pal.good_rgba, pal.dark ? 0.30 : 0.28);
        break;
    case PillKind::Warn:
        bg = with_alpha(pal.warn_rgba, pal.dark ? 0.16 : 0.15);
        fg = pal.dark ? pal.warn_rgba : parse_hex_color("#9C5700");
        br = with_alpha(pal.warn_rgba, 0.30);
        break;
    case PillKind::Danger:
        bg = with_alpha(pal.danger_rgba, pal.dark ? 0.16 : 0.14);
        fg = pal.dark ? pal.danger_rgba : parse_hex_color("#C62828");
        br = with_alpha(pal.danger_rgba, 0.30);
        break;
    case PillKind::Accent:
        bg = with_alpha(pal.accent_rgba, pal.dark ? 0.18 : 0.14);
        fg = pal.accent_rgba;
        br = with_alpha(pal.accent_rgba, pal.dark ? 0.35 : 0.30);
        break;
    }

    double radius = r.h * 0.5;
    fill_rounded(cr, r, radius, bg);
    if (br.a > 0.0) {
        stroke_rounded(cr, r, radius, 1.0, br);
    }

    auto& te = TextEngine::instance();
    TextMetrics tm = te.measure(text, font_size, true, false);
    double ty = r.y + (r.h - tm.height) * 0.5;
    double pad = 8.0;
    te.draw(cr, r.x + pad, ty, text, font_size, true, false, fg,
            std::max(1.0, r.w - pad * 2.0), true, TextAlign::Center);
}

std::pair<Rgba, Rgba> capsule_gradient(const ThemePalette& pal, CapsuleTone tone) {
    switch (tone) {
    case CapsuleTone::Cyan:
        return pal.dark
            ? std::make_pair(parse_hex_color("#1E90FF"), parse_hex_color("#38BDF8"))
            : std::make_pair(parse_hex_color("#007AFF"), parse_hex_color("#0EA5E9"));
    case CapsuleTone::Amber:
        return pal.dark
            ? std::make_pair(parse_hex_color("#F59E0B"), parse_hex_color("#F97316"))
            : std::make_pair(parse_hex_color("#F59E0B"), parse_hex_color("#EA580C"));
    case CapsuleTone::Green:
        return pal.dark
            ? std::make_pair(parse_hex_color("#10B981"), parse_hex_color("#34D399"))
            : std::make_pair(parse_hex_color("#16A34A"), parse_hex_color("#22C55E"));
    case CapsuleTone::Accent:
    default:
        return {shade_color(pal.accent_rgba, pal.dark ? 0.85 : 0.88), pal.accent_rgba};
    }
}

std::pair<Rgba, Rgba> co_tile_colors(const ThemePalette& pal, int val, bool loaded) {
    if (!loaded || val == 0) {
        return pal.dark
            ? std::make_pair(Rgba{1.0, 1.0, 1.0, 0.05}, Rgba{1.0, 1.0, 1.0, 0.11})
            : std::make_pair(Rgba{0.0, 0.0, 0.0, 0.04}, Rgba{0.0, 0.0, 0.0, 0.10});
    }
    if (val > 0) {
        return pal.dark
            ? std::make_pair(Rgba{1.0, 69.0 / 255.0, 58.0 / 255.0, 0.22}, Rgba{1.0, 69.0 / 255.0, 58.0 / 255.0, 0.48})
            : std::make_pair(Rgba{239.0 / 255.0, 68.0 / 255.0, 68.0 / 255.0, 0.16}, Rgba{239.0 / 255.0, 68.0 / 255.0, 68.0 / 255.0, 0.42});
    }
    if (val >= -12) {
        return pal.dark
            ? std::make_pair(Rgba{56.0 / 255.0, 189.0 / 255.0, 248.0 / 255.0, 0.18}, Rgba{56.0 / 255.0, 189.0 / 255.0, 248.0 / 255.0, 0.45})
            : std::make_pair(Rgba{14.0 / 255.0, 165.0 / 255.0, 233.0 / 255.0, 0.14}, Rgba{14.0 / 255.0, 165.0 / 255.0, 233.0 / 255.0, 0.40});
    }
    if (val >= -22) {
        return pal.dark
            ? std::make_pair(Rgba{48.0 / 255.0, 209.0 / 255.0, 88.0 / 255.0, 0.20}, Rgba{48.0 / 255.0, 209.0 / 255.0, 88.0 / 255.0, 0.48})
            : std::make_pair(Rgba{34.0 / 255.0, 197.0 / 255.0, 94.0 / 255.0, 0.16}, Rgba{34.0 / 255.0, 197.0 / 255.0, 94.0 / 255.0, 0.42});
    }
    return pal.dark
        ? std::make_pair(Rgba{1.0, 159.0 / 255.0, 10.0 / 255.0, 0.22}, Rgba{1.0, 159.0 / 255.0, 10.0 / 255.0, 0.50})
        : std::make_pair(Rgba{245.0 / 255.0, 158.0 / 255.0, 11.0 / 255.0, 0.18}, Rgba{245.0 / 255.0, 158.0 / 255.0, 11.0 / 255.0, 0.45});
}

} // namespace rc
