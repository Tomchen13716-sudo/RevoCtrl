#pragma once
#include <cairo/cairo.h>
#include <cstddef>
#include <string>
#include <vector>

namespace rc {

struct Rgba {
    double r = 1.0;
    double g = 1.0;
    double b = 1.0;
    double a = 1.0;
};

enum class TextAlign {
    Left,
    Center,
    Right,
};

struct TextMetrics {
    double width = 0.0;
    double height = 0.0;
    double ascent = 0.0;
    double descent = 0.0;
};

class TextEngine {
public:
    static TextEngine& instance();

    // When true, lazily resolves and loads CJK fallback font immediately (e.g. zh-CN UI).
    // When false (default), CJK font is NOT opened until a missing glyph requires it.
    void set_prefer_cjk(bool prefer);
    bool prefer_cjk() const;
    bool cjk_loaded() const;

    TextMetrics measure(const std::string& text, double font_size,
                        bool bold = false, bool mono = false);

    // Draws single-line text with top-left reference at (x, y) (baseline at y + metrics.ascent).
    // Alignment rules:
    //  - Left:   text starts at x
    //  - Center: centered inside [x, x + max_width] when max_width > 0, else centered at x
    //  - Right:  right-aligned to x + max_width when max_width > 0, else right-aligned to x
    // When max_width > 0 and ellipsize is true, truncates with U+2026 ("...") to fit max_width.
    void draw(cairo_t* cr, double x, double y, const std::string& text,
              double font_size, bool bold, bool mono, const Rgba& rgba,
              double max_width = 0.0, bool ellipsize = false,
              TextAlign align = TextAlign::Left);

    // Convenience variant where y is the typographic baseline (useful for charts/gauges).
    void draw_baseline(cairo_t* cr, double x, double baseline_y, const std::string& text,
                       double font_size, bool bold, bool mono, const Rgba& rgba,
                       double max_width = 0.0, bool ellipsize = false,
                       TextAlign align = TextAlign::Left);

    std::vector<std::string> wrap_lines(const std::string& text, double font_size,
                                        bool bold, bool mono, double max_width);

    // Returns UTF-8 byte index in [0, text.size()] nearest to horizontal offset rel_x.
    size_t hit_caret(const std::string& text, double font_size,
                     bool bold, bool mono, double rel_x);

    // Returns horizontal advance from start of text to UTF-8 byte_index.
    double caret_x(const std::string& text, size_t byte_index,
                   double font_size, bool bold, bool mono);

    // Releases cached shaped runs to reclaim memory (e.g., on mode/language switch).
    void clear_cache();

private:
    TextEngine();
    ~TextEngine();
    TextEngine(const TextEngine&) = delete;
    TextEngine& operator=(const TextEngine&) = delete;

    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace rc
