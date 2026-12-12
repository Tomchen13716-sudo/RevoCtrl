#include "text.hpp"
#include <cairo/cairo-ft.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb.h>
#include <hb-ot.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <unordered_map>

namespace rc {

namespace {

enum SlotId : int {
    SLOT_SANS_REG = 0,
    SLOT_SANS_BOLD = 1,
    SLOT_MONO_REG = 2,
    SLOT_MONO_BOLD = 3,
    SLOT_SYM = 4,
    SLOT_CJK_REG = 5,
    SLOT_CJK_BOLD = 6,
    SLOT_COUNT = 7,
};

struct FontSlot {
    bool tried = false;
    FT_Face ft_face = nullptr;
    cairo_font_face_t* cairo_face = nullptr;
    hb_face_t* hb_face = nullptr;
    hb_font_t* hb_font = nullptr;
    double last_hb_size = -1.0;

    void destroy() {
        if (hb_font) {
            hb_font_destroy(hb_font);
            hb_font = nullptr;
        }
        if (hb_face) {
            hb_face_destroy(hb_face);
            hb_face = nullptr;
        }
        if (cairo_face) {
            cairo_font_face_destroy(cairo_face);
            cairo_face = nullptr;
        }
        if (ft_face) {
            FT_Done_Face(ft_face);
            ft_face = nullptr;
        }
        tried = false;
        last_hb_size = -1.0;
    }
};

struct ShapedGlyph {
    uint32_t gid = 0;
    double x = 0.0;
    double y = 0.0;
};

struct ShapedRun {
    int slot = SLOT_SANS_REG;
    std::vector<ShapedGlyph> glyphs;
};

struct ClusterSpan {
    size_t byte_start = 0;
    size_t byte_end = 0;
    double x_start = 0.0;
    double x_end = 0.0;
};

struct ShapedLine {
    TextMetrics metrics;
    std::vector<ShapedRun> runs;
    std::vector<ClusterSpan> clusters;
};

struct CacheKey {
    std::string text;
    int size_q = 0;
    uint8_t flags = 0;

    bool operator==(const CacheKey& o) const {
        return size_q == o.size_q && flags == o.flags && text == o.text;
    }
};

struct CacheKeyHash {
    size_t operator()(const CacheKey& k) const noexcept {
        size_t h = std::hash<std::string>{}(k.text);
        h ^= static_cast<size_t>(k.size_q) * 2654435761u + 0x9e3779b9u + (h << 6) + (h >> 2);
        h ^= static_cast<size_t>(k.flags) + 0x9e3779b9u + (h << 6) + (h >> 2);
        return h;
    }
};

uint32_t decode_utf8(const std::string& s, size_t& pos) {
    if (pos >= s.size()) return 0;
    unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80) {
        pos += 1;
        return c0;
    }
    if ((c0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        uint32_t cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu);
        pos += 2;
        return cp;
    }
    if ((c0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        uint32_t cp = ((c0 & 0x0Fu) << 12) |
                      ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
        pos += 3;
        return cp;
    }
    if ((c0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        uint32_t cp = ((c0 & 0x07u) << 18) |
                      ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
                      ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) |
                      (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
        pos += 4;
        return cp;
    }
    pos += 1;
    return 0xFFFD;
}

bool is_cjk_breakable(uint32_t cp) {
    return (cp >= 0x2E80 && cp <= 0x9FFF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xFF00 && cp <= 0xFFEF);
}

std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool contains_ci(const std::string& haystack, const char* needle) {
    return to_lower_ascii(haystack).find(to_lower_ascii(needle)) != std::string::npos;
}

bool is_cjk_font_candidate(const std::string& family, const std::string& path) {
    return contains_ci(family, "cjk") ||
           contains_ci(family, "han") ||
           contains_ci(family, "wqy") ||
           contains_ci(path, "cjk") ||
           contains_ci(path, "wqy") ||
           contains_ci(path, "han");
}

struct FontMatch {
    std::string path;
    int index = 0;
    std::string family;
};

FontMatch match_single_family(FcConfig* fc, const char* family, int fc_weight, const char* lang) {
    FontMatch out;
    FcPattern* pat = FcPatternCreate();
    if (!pat) return out;

    FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(family));
    FcPatternAddInteger(pat, FC_WEIGHT, fc_weight);
    FcPatternAddInteger(pat, FC_SLANT, FC_SLANT_ROMAN);
    if (lang && *lang) {
        FcLangSet* ls = FcLangSetCreate();
        if (ls) {
            FcLangSetAdd(ls, reinterpret_cast<const FcChar8*>(lang));
            FcPatternAddLangSet(pat, FC_LANG, ls);
            FcLangSetDestroy(ls);
        }
    }
    FcConfigSubstitute(fc, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);

    FcResult res = FcResultNoMatch;
    FcPattern* match = FcFontMatch(fc, pat, &res);
    FcPatternDestroy(pat);
    if (!match) return out;

    FcChar8* file = nullptr;
    FcChar8* matched_fam = nullptr;
    int index = 0;
    if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch && file) {
        out.path = reinterpret_cast<const char*>(file);
    }
    if (FcPatternGetString(match, FC_FAMILY, 0, &matched_fam) == FcResultMatch && matched_fam) {
        out.family = reinterpret_cast<const char*>(matched_fam);
    }
    FcPatternGetInteger(match, FC_INDEX, 0, &index);
    out.index = index;
    FcPatternDestroy(match);
    return out;
}

// Queries each named family individually, accepting it ONLY if Fontconfig returned
// the requested family (preventing locale-default CJK substitution on missing names).
std::pair<std::string, int> resolve_font_path(FcConfig* fc,
                                              const std::vector<const char*>& named_families,
                                              const char* generic_fallback,
                                              int fc_weight,
                                              const char* lang,
                                              bool reject_cjk) {
    for (const char* fam : named_families) {
        FontMatch m = match_single_family(fc, fam, fc_weight, lang);
        if (m.path.empty()) continue;
        if (reject_cjk && is_cjk_font_candidate(m.family, m.path)) continue;
        if (to_lower_ascii(m.family) == to_lower_ascii(fam)) {
            return {m.path, m.index};
        }
    }

    // Fallback to generic alias ("sans-serif" / "monospace"), preferring non-CJK when requested.
    if (generic_fallback && *generic_fallback) {
        if (reject_cjk) {
            FcPattern* pat = FcPatternCreate();
            if (pat) {
                FcPatternAddString(pat, FC_FAMILY, reinterpret_cast<const FcChar8*>(generic_fallback));
                FcPatternAddInteger(pat, FC_WEIGHT, fc_weight);
                FcPatternAddInteger(pat, FC_SLANT, FC_SLANT_ROMAN);
                if (lang && *lang) {
                    FcLangSet* ls = FcLangSetCreate();
                    if (ls) {
                        FcLangSetAdd(ls, reinterpret_cast<const FcChar8*>(lang));
                        FcPatternAddLangSet(pat, FC_LANG, ls);
                        FcLangSetDestroy(ls);
                    }
                }
                FcConfigSubstitute(fc, pat, FcMatchPattern);
                FcDefaultSubstitute(pat);
                FcResult res = FcResultNoMatch;
                FcFontSet* fs = FcFontSort(fc, pat, FcTrue, nullptr, &res);
                FcPatternDestroy(pat);
                if (fs) {
                    for (int i = 0; i < fs->nfont; ++i) {
                        FcChar8* file = nullptr;
                        FcChar8* fam = nullptr;
                        int idx = 0;
                        if (FcPatternGetString(fs->fonts[i], FC_FILE, 0, &file) != FcResultMatch || !file)
                            continue;
                        FcPatternGetString(fs->fonts[i], FC_FAMILY, 0, &fam);
                        FcPatternGetInteger(fs->fonts[i], FC_INDEX, 0, &idx);
                        std::string p(reinterpret_cast<const char*>(file));
                        std::string f(fam ? reinterpret_cast<const char*>(fam) : "");
                        if (!is_cjk_font_candidate(f, p)) {
                            FcFontSetDestroy(fs);
                            return {p, idx};
                        }
                    }
                    FcFontSetDestroy(fs);
                }
            }
        }
        FontMatch m = match_single_family(fc, generic_fallback, fc_weight, lang);
        if (!m.path.empty()) return {m.path, m.index};
    }
    return {"", 0};
}

} // namespace

struct TextEngine::Impl {
    FT_Library ft_lib = nullptr;
    FcConfig* fc_cfg = nullptr;
    hb_buffer_t* hb_buf = nullptr;
    cairo_font_options_t* font_opts = nullptr;
    FontSlot slots[SLOT_COUNT];
    bool prefer_cjk = false;
    std::unordered_map<CacheKey, ShapedLine, CacheKeyHash> cache;

    static constexpr size_t kMaxCacheEntries = 1024;

    Impl() {
        FT_Init_FreeType(&ft_lib);
        fc_cfg = FcInitLoadConfigAndFonts();
        hb_buf = hb_buffer_create();
        font_opts = cairo_font_options_create();
        cairo_font_options_set_antialias(font_opts, CAIRO_ANTIALIAS_GRAY);
        cairo_font_options_set_hint_style(font_opts, CAIRO_HINT_STYLE_SLIGHT);
        cairo_font_options_set_hint_metrics(font_opts, CAIRO_HINT_METRICS_OFF);
    }

    ~Impl() {
        cache.clear();
        for (auto& s : slots) s.destroy();
        if (font_opts) cairo_font_options_destroy(font_opts);
        if (hb_buf) hb_buffer_destroy(hb_buf);
        if (fc_cfg) FcConfigDestroy(fc_cfg);
        if (ft_lib) FT_Done_FreeType(ft_lib);
    }

    FontSlot* ensure_slot(int id) {
        if (id < 0 || id >= SLOT_COUNT) return nullptr;
        FontSlot& slot = slots[id];
        if (slot.tried) return (slot.ft_face && slot.hb_font) ? &slot : nullptr;
        slot.tried = true;
        if (!ft_lib || !fc_cfg) return nullptr;

        std::vector<const char*> families;
        const char* generic = "sans-serif";
        int weight = FC_WEIGHT_REGULAR;
        const char* lang = "en";
        bool reject_cjk = true;

        switch (id) {
            case SLOT_SANS_REG:
                families = {"Inter", "Noto Sans", "DejaVu Sans", "Liberation Sans", "Ubuntu"};
                generic = "sans-serif";
                weight = FC_WEIGHT_REGULAR;
                lang = "en";
                reject_cjk = true;
                break;
            case SLOT_SANS_BOLD:
                families = {"Inter", "Noto Sans", "DejaVu Sans", "Liberation Sans", "Ubuntu"};
                generic = "sans-serif";
                weight = FC_WEIGHT_BOLD;
                lang = "en";
                reject_cjk = true;
                break;
            case SLOT_MONO_REG:
                families = {"JetBrains Mono", "DejaVu Sans Mono", "Liberation Mono", "Ubuntu Mono"};
                generic = "monospace";
                weight = FC_WEIGHT_REGULAR;
                lang = "en";
                reject_cjk = true;
                break;
            case SLOT_MONO_BOLD:
                families = {"JetBrains Mono", "DejaVu Sans Mono", "Liberation Mono", "Ubuntu Mono"};
                generic = "monospace";
                weight = FC_WEIGHT_BOLD;
                lang = "en";
                reject_cjk = true;
                break;
            case SLOT_SYM:
                families = {"DejaVu Sans", "Noto Sans Symbols 2", "Noto Sans Symbols", "FreeSans"};
                generic = "sans-serif";
                weight = FC_WEIGHT_REGULAR;
                lang = "en";
                reject_cjk = true;
                break;
            case SLOT_CJK_REG:
                families = {"Noto Sans CJK SC", "Source Han Sans SC", "WenQuanYi Micro Hei", "Noto Sans CJK TC"};
                generic = "sans-serif";
                weight = FC_WEIGHT_REGULAR;
                lang = "zh-cn";
                reject_cjk = false;
                break;
            case SLOT_CJK_BOLD:
                families = {"Noto Sans CJK SC", "Source Han Sans SC", "WenQuanYi Micro Hei", "Noto Sans CJK TC"};
                generic = "sans-serif";
                weight = FC_WEIGHT_BOLD;
                lang = "zh-cn";
                reject_cjk = false;
                break;
            default:
                return nullptr;
        }

        auto [path, index] = resolve_font_path(fc_cfg, families, generic, weight, lang, reject_cjk);
        if (path.empty()) return nullptr;

        // HarfBuzz uses its own OpenType hb_face/hb_font (unhinted outline metrics,
        // completely decoupled from Cairo's FT_Face so Cairo's internal size caching
        // and HarfBuzz shaping NEVER interfere across HiDPI scales or font sizes).
        // Compatible with HarfBuzz < 2.8.2 (e.g. Ubuntu 22.04) without hb_blob_create_from_file_or_fail.
        hb_blob_t* blob = hb_blob_create_from_file(path.c_str());
        if (!blob || hb_blob_get_length(blob) == 0) {
            if (blob) hb_blob_destroy(blob);
            return nullptr;
        }
        hb_face_t* hface = hb_face_create(blob, static_cast<unsigned int>(std::max(0, index)));
        hb_blob_destroy(blob);
        if (!hface) return nullptr;

        hb_font_t* hfont = hb_font_create(hface);
        if (!hfont) {
            hb_face_destroy(hface);
            return nullptr;
        }
        hb_ot_font_set_funcs(hfont);

        FT_Face face = nullptr;
        if (FT_New_Face(ft_lib, path.c_str(), index, &face) != 0 || !face) {
            hb_font_destroy(hfont);
            hb_face_destroy(hface);
            return nullptr;
        }

        slot.ft_face = face;
        slot.cairo_face = cairo_ft_font_face_create_for_ft_face(face, 0);
        slot.hb_face = hface;
        slot.hb_font = hfont;
        return &slot;
    }

    void set_hb_size(FontSlot& slot, double font_size) {
        if (!slot.hb_font) return;
        if (std::abs(slot.last_hb_size - font_size) < 1e-4) return;
        int scale_26_6 = std::max(64, static_cast<int>(std::lround(font_size * 64.0)));
        hb_font_set_scale(slot.hb_font, scale_26_6, scale_26_6);
        slot.last_hb_size = font_size;
    }

    bool slot_has_glyph(int id, uint32_t cp) {
        FontSlot* s = ensure_slot(id);
        if (!s || !s->hb_font) return false;
        hb_codepoint_t gid = 0;
        return hb_font_get_nominal_glyph(s->hb_font, cp, &gid) != 0 && gid != 0;
    }

    void read_slot_vmetrics(FontSlot& slot, double font_size,
                            double& ascent, double& descent, double& height) {
        set_hb_size(slot, font_size);
        hb_font_extents_t ext{};
        if (hb_font_get_h_extents(slot.hb_font, &ext) && ext.ascender > 0) {
            ascent = ext.ascender / 64.0;
            descent = std::max(0.0, -ext.descender / 64.0);
            double line_h = (ext.ascender - ext.descender + std::max(0, ext.line_gap)) / 64.0;
            height = std::max(line_h, ascent + descent);
        } else {
            ascent = font_size * 0.8;
            descent = font_size * 0.2;
            height = font_size * 1.2;
        }
    }

    int pick_slot_for_cp(uint32_t cp, int primary_id, bool bold) {
        if (cp <= 0x20) return primary_id;
        if (slot_has_glyph(primary_id, cp)) return primary_id;

        // If primary is mono and lacks a symbol, try Latin sans first.
        if (primary_id == SLOT_MONO_REG || primary_id == SLOT_MONO_BOLD) {
            int sans_id = bold ? SLOT_SANS_BOLD : SLOT_SANS_REG;
            if (slot_has_glyph(sans_id, cp)) return sans_id;
        }

        // For non-CJK Unicode symbols (e.g. ▸, ▾, ↻, ✓, ←→↑↓), try lazy symbol font
        // (DejaVu Sans) BEFORE touching the large CJK font!
        if (cp > 0x7F && !is_cjk_breakable(cp)) {
            if (slot_has_glyph(SLOT_SYM, cp)) return SLOT_SYM;
        }

        // Lazy CJK fallback only when needed.
        if (cp > 0x7F) {
            int cjk_id = bold ? SLOT_CJK_BOLD : SLOT_CJK_REG;
            if (slot_has_glyph(cjk_id, cp)) return cjk_id;
            if (bold && slot_has_glyph(SLOT_CJK_REG, cp)) return SLOT_CJK_REG;
        }

        // Last resort for symbols in CJK-range punctuation or exotic glyphs.
        if (cp > 0x7F && slot_has_glyph(SLOT_SYM, cp)) return SLOT_SYM;
        return primary_id;
    }

    const ShapedLine& shape_cached(const std::string& text, double font_size, bool bold, bool mono) {
        double clamped_size = std::max(4.0, font_size);
        CacheKey key;
        key.text = text;
        key.size_q = static_cast<int>(std::lround(clamped_size * 4.0));
        key.flags = static_cast<uint8_t>((bold ? 1 : 0) | (mono ? 2 : 0) | (prefer_cjk ? 4 : 0));

        auto it = cache.find(key);
        if (it != cache.end()) return it->second;
        if (cache.size() >= kMaxCacheEntries) {
            cache.clear();
        }

        ShapedLine line;
        int primary_id = mono ? (bold ? SLOT_MONO_BOLD : SLOT_MONO_REG)
                              : (bold ? SLOT_SANS_BOLD : SLOT_SANS_REG);
        FontSlot* primary = ensure_slot(primary_id);
        if (!primary) {
            line.metrics.ascent = clamped_size * 0.8;
            line.metrics.descent = clamped_size * 0.2;
            line.metrics.height = clamped_size * 1.2;
            return cache.emplace(std::move(key), std::move(line)).first->second;
        }

        read_slot_vmetrics(*primary, clamped_size,
                           line.metrics.ascent, line.metrics.descent, line.metrics.height);

        if (text.empty()) {
            return cache.emplace(std::move(key), std::move(line)).first->second;
        }

        struct Seg {
            size_t start;
            size_t end;
            int slot;
        };
        std::vector<Seg> segs;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t cp_start = pos;
            uint32_t cp = decode_utf8(text, pos);
            int sid = pick_slot_for_cp(cp, primary_id, bold);
            if (!segs.empty() && segs.back().slot == sid) {
                segs.back().end = pos;
            } else {
                segs.push_back({cp_start, pos, sid});
            }
        }

        double pen_x = 0.0;
        for (const auto& seg : segs) {
            FontSlot* slot = ensure_slot(seg.slot);
            if (!slot || !slot->hb_font) continue;

            double sa = 0.0, sd = 0.0, sh = 0.0;
            read_slot_vmetrics(*slot, clamped_size, sa, sd, sh);
            if (sa > line.metrics.ascent) line.metrics.ascent = sa;
            if (sd > line.metrics.descent) line.metrics.descent = sd;
            line.metrics.height = std::max(line.metrics.height, std::max(sh, line.metrics.ascent + line.metrics.descent));

            hb_buffer_clear_contents(hb_buf);
            hb_buffer_add_utf8(hb_buf, text.data(), static_cast<int>(text.size()),
                               static_cast<unsigned int>(seg.start),
                               static_cast<int>(seg.end - seg.start));
            hb_buffer_guess_segment_properties(hb_buf);
            hb_shape(slot->hb_font, hb_buf, nullptr, 0);

            unsigned int count = 0;
            hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(hb_buf, &count);
            hb_glyph_position_t* poss = hb_buffer_get_glyph_positions(hb_buf, &count);

            ShapedRun run;
            run.slot = seg.slot;
            run.glyphs.reserve(count);

            for (unsigned int i = 0; i < count; ++i) {
                double gx = pen_x + poss[i].x_offset / 64.0;
                double gy = -poss[i].y_offset / 64.0;
                double adv = poss[i].x_advance / 64.0;
                run.glyphs.push_back({infos[i].codepoint, gx, gy});

                size_t cl = infos[i].cluster;
                if (!line.clusters.empty() && line.clusters.back().byte_start == cl) {
                    line.clusters.back().x_end = pen_x + adv;
                } else {
                    if (!line.clusters.empty() && line.clusters.back().byte_end == 0) {
                        line.clusters.back().byte_end = cl;
                    }
                    line.clusters.push_back({cl, 0, pen_x, pen_x + adv});
                }
                pen_x += adv;
            }
            if (!line.clusters.empty() && line.clusters.back().byte_end == 0) {
                line.clusters.back().byte_end = seg.end;
            }
            if (!run.glyphs.empty()) {
                line.runs.push_back(std::move(run));
            }
        }

        line.metrics.width = pen_x;
        return cache.emplace(std::move(key), std::move(line)).first->second;
    }

    std::string ellipsize_text(const std::string& text, double font_size, bool bold, bool mono, double max_width) {
        const ShapedLine& full = shape_cached(text, font_size, bold, mono);
        if (full.metrics.width <= max_width) return text;

        static const std::string kEllipsis = "\xE2\x80\xA6";
        double ell_w = shape_cached(kEllipsis, font_size, bold, mono).metrics.width;
        if (ell_w >= max_width) return kEllipsis;

        double budget = max_width - ell_w;
        size_t cut = 0;
        for (const auto& c : full.clusters) {
            if (c.x_end <= budget + 0.1) {
                cut = c.byte_end;
            } else {
                break;
            }
        }
        while (cut > 0 && text[cut - 1] == ' ') {
            --cut;
        }
        return text.substr(0, cut) + kEllipsis;
    }

    void draw_internal(cairo_t* cr, double x, double baseline_y, const std::string& text,
                       double font_size, bool bold, bool mono, const Rgba& rgba,
                       double max_width, bool ellipsize, TextAlign align) {
        if (!cr || text.empty()) return;
        double clamped_size = std::max(4.0, font_size);

        const std::string* to_draw = &text;
        std::string truncated;
        if (max_width > 0.0 && ellipsize) {
            truncated = ellipsize_text(text, clamped_size, bold, mono, max_width);
            to_draw = &truncated;
        }

        const ShapedLine& line = shape_cached(*to_draw, clamped_size, bold, mono);

        double draw_x = x;
        if (align == TextAlign::Center) {
            if (max_width > 0.0) {
                draw_x = x + (max_width - line.metrics.width) * 0.5;
            } else {
                draw_x = x - line.metrics.width * 0.5;
            }
        } else if (align == TextAlign::Right) {
            if (max_width > 0.0) {
                draw_x = x + (max_width - line.metrics.width);
            } else {
                draw_x = x - line.metrics.width;
            }
        }

        cairo_save(cr);
        if (max_width > 0.0 && !ellipsize) {
            cairo_rectangle(cr, x - 1.0, baseline_y - line.metrics.ascent - 4.0,
                            max_width + 2.0, line.metrics.height + 8.0);
            cairo_clip(cr);
        }
        cairo_set_source_rgba(cr, rgba.r, rgba.g, rgba.b, rgba.a);
        cairo_set_font_options(cr, font_opts);

        std::vector<cairo_glyph_t> cg;
        for (const auto& run : line.runs) {
            FontSlot* slot = ensure_slot(run.slot);
            if (!slot || !slot->cairo_face || run.glyphs.empty()) continue;
            cairo_set_font_face(cr, slot->cairo_face);
            cairo_set_font_size(cr, clamped_size);

            cg.resize(run.glyphs.size());
            for (size_t i = 0; i < run.glyphs.size(); ++i) {
                cg[i].index = run.glyphs[i].gid;
                cg[i].x = draw_x + run.glyphs[i].x;
                cg[i].y = baseline_y + run.glyphs[i].y;
            }
            cairo_show_glyphs(cr, cg.data(), static_cast<int>(cg.size()));
        }
        cairo_restore(cr);
    }
};

TextEngine& TextEngine::instance() {
    static TextEngine inst;
    return inst;
}

TextEngine::TextEngine() : impl_(new Impl()) {}
TextEngine::~TextEngine() { delete impl_; }

void TextEngine::set_prefer_cjk(bool prefer) {
    if (impl_->prefer_cjk != prefer) {
        impl_->prefer_cjk = prefer;
        impl_->cache.clear();
    }
    if (prefer) {
        impl_->ensure_slot(SLOT_CJK_REG);
    }
}

bool TextEngine::prefer_cjk() const {
    return impl_->prefer_cjk;
}

bool TextEngine::cjk_loaded() const {
    return impl_->slots[SLOT_CJK_REG].ft_face != nullptr ||
           impl_->slots[SLOT_CJK_BOLD].ft_face != nullptr;
}

TextMetrics TextEngine::measure(const std::string& text, double font_size, bool bold, bool mono) {
    return impl_->shape_cached(text, font_size, bold, mono).metrics;
}

void TextEngine::draw(cairo_t* cr, double x, double y, const std::string& text,
                      double font_size, bool bold, bool mono, const Rgba& rgba,
                      double max_width, bool ellipsize, TextAlign align) {
    if (!cr || text.empty()) return;
    const ShapedLine& m = impl_->shape_cached(text, font_size, bold, mono);
    impl_->draw_internal(cr, x, y + m.metrics.ascent, text, font_size, bold, mono,
                         rgba, max_width, ellipsize, align);
}

void TextEngine::draw_baseline(cairo_t* cr, double x, double baseline_y, const std::string& text,
                               double font_size, bool bold, bool mono, const Rgba& rgba,
                               double max_width, bool ellipsize, TextAlign align) {
    impl_->draw_internal(cr, x, baseline_y, text, font_size, bold, mono,
                         rgba, max_width, ellipsize, align);
}

std::vector<std::string> TextEngine::wrap_lines(const std::string& text, double font_size,
                                                bool bold, bool mono, double max_width) {
    std::vector<std::string> out;
    if (text.empty()) {
        out.emplace_back("");
        return out;
    }

    size_t para_start = 0;
    while (para_start <= text.size()) {
        size_t nl = text.find('\n', para_start);
        std::string para = (nl == std::string::npos)
            ? text.substr(para_start)
            : text.substr(para_start, nl - para_start);

        if (max_width <= 0.0 || para.empty() || measure(para, font_size, bold, mono).width <= max_width) {
            out.push_back(std::move(para));
        } else {
            size_t line_start = 0;
            while (line_start < para.size()) {
                if (line_start > 0) {
                    while (line_start < para.size() && para[line_start] == ' ') ++line_start;
                    if (line_start >= para.size()) break;
                }

                size_t pos = line_start;
                size_t best_break = 0;
                size_t last_fit = line_start;

                while (pos < para.size()) {
                    size_t next_pos = pos;
                    uint32_t cp = decode_utf8(para, next_pos);
                    std::string cand = para.substr(line_start, next_pos - line_start);
                    double w = measure(cand, font_size, bold, mono).width;
                    if (w > max_width && last_fit > line_start) {
                        break;
                    }
                    last_fit = next_pos;
                    if (cp == ' ' || cp == '\t') {
                        best_break = pos;
                    } else if (cp == '-' || cp == '/' || is_cjk_breakable(cp)) {
                        best_break = next_pos;
                    }
                    pos = next_pos;
                    if (w > max_width) {
                        break;
                    }
                }

                size_t cut = (pos >= para.size()) ? para.size()
                           : (best_break > line_start ? best_break : last_fit);
                if (cut <= line_start) cut = last_fit;

                size_t trimmed_end = cut;
                while (trimmed_end > line_start && para[trimmed_end - 1] == ' ') {
                    --trimmed_end;
                }
                out.push_back(para.substr(line_start, trimmed_end - line_start));
                line_start = cut;
            }
        }

        if (nl == std::string::npos) break;
        para_start = nl + 1;
    }

    if (out.empty()) out.emplace_back("");
    return out;
}

size_t TextEngine::hit_caret(const std::string& text, double font_size,
                             bool bold, bool mono, double rel_x) {
    if (text.empty() || rel_x <= 0.0) return 0;
    const ShapedLine& line = impl_->shape_cached(text, font_size, bold, mono);
    for (const auto& c : line.clusters) {
        double mid = (c.x_start + c.x_end) * 0.5;
        if (rel_x < mid) {
            return c.byte_start;
        }
    }
    return text.size();
}

double TextEngine::caret_x(const std::string& text, size_t byte_index,
                           double font_size, bool bold, bool mono) {
    if (text.empty() || byte_index == 0) return 0.0;
    const ShapedLine& line = impl_->shape_cached(text, font_size, bold, mono);
    if (byte_index >= text.size()) return line.metrics.width;
    for (const auto& c : line.clusters) {
        if (byte_index <= c.byte_start) return c.x_start;
        if (byte_index < c.byte_end) return c.x_start;
    }
    return line.metrics.width;
}

void TextEngine::clear_cache() {
    impl_->cache.clear();
}

} // namespace rc
