#include "monitor_view.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <signal.h>
#include <unordered_map>
#ifdef RC_HAVE_RSVG
#include <librsvg/rsvg.h>
#endif

namespace rc {

namespace {

std::string to_lower_str(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void draw_rounded_rect(cairo_t* cr, double x, double y, double w, double h, double r) {
    r = std::min(r, std::min(w, h) * 0.5);
    if (r <= 0.0) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0, M_PI * 0.5);
    cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
    cairo_close_path(cr);
}

void push_hist(std::deque<Sample>& dq, int64_t ts_ms, double val) {
    dq.push_back({ts_ms, val});
    while (dq.size() > 60) dq.pop_front();
}

void add_detail_row(Box* parent, const ThemePalette* pal, const std::string& k, const std::string& v) {
    auto* row = parent->add<Box>(pal, Orientation::Horizontal, 8.0);
    row->set_cross_align(Align::Center);
    auto* kl = row->add<Label>(pal, k, 11.5, false, false, true);
    kl->set_flex_grow(1.0);
    kl->set_ellipsize(true);
    auto* vl = row->add<Label>(pal, v.empty() ? "—" : v, 11.5, false, true, false);
    vl->set_ellipsize(true);
    vl->set_align(TextAlign::Right);
}

} // namespace

// ==================== ProcessTableWidget ====================

class ProcessTableWidget : public Widget {
public:
    using SelectCb = std::function<void(int pid)>;
    using SortCb = std::function<void(int col)>;
    using ContextCb = std::function<void(int pid, double x, double y)>;
    using ToggleCb = std::function<void(int pid)>;

    ProcessTableWidget(const ThemePalette* pal, I18n* i18n, bool apps_mode = false)
        : Widget(pal), i18n_(i18n), apps_mode_(apps_mode) {
        set_flex_grow(1.0);
        set_min_size(200.0, 80.0);
    }

    ~ProcessTableWidget() override {
        for (auto& kv : icon_cache_) {
            if (kv.second) cairo_surface_destroy(kv.second);
        }
    }

    void set_data(std::vector<ProcessInfo> rows, uint64_t mem_total_kib,
                  int sort_col, bool sort_desc, int selected_pid,
                  std::vector<ProcessTreeMeta> tree_meta = {}) {
        rows_ = std::move(rows);
        tree_meta_ = std::move(tree_meta);
        mem_total_kib_ = std::max<uint64_t>(1, mem_total_kib);
        sort_col_ = sort_col;
        sort_desc_ = sort_desc;
        selected_pid_ = selected_pid;
        scroll_y_ = std::clamp(scroll_y_, 0.0, max_scroll());
        invalidate();
    }

    // Updates metrics in place without changing row order (prevents jumping under cursor).
    void update_in_place(const std::vector<ProcessInfo>& fresh, uint64_t mem_total_kib, int selected_pid) {
        mem_total_kib_ = std::max<uint64_t>(1, mem_total_kib);
        selected_pid_ = selected_pid;
        for (auto& cur : rows_) {
            for (const auto& f : fresh) {
                if (apps_mode_ ? (cur.name == f.name) : (cur.pid == f.pid)) {
                    cur.pid = f.pid;
                    cur.cpu_pct = f.cpu_pct;
                    cur.rss_kib = f.rss_kib;
                    cur.threads = f.threads;
                    cur.ppid = f.ppid;
                    cur.state = f.state;
                    break;
                }
            }
        }
        invalidate();
    }

    bool is_pointer_over() const { return hover_idx_ >= 0; }

    void set_on_select(SelectCb cb) { on_select_ = std::move(cb); }
    void set_on_sort(SortCb cb) { on_sort_ = std::move(cb); }
    void set_on_context(ContextCb cb) { on_context_ = std::move(cb); }
    void set_on_toggle_collapse(ToggleCb cb) { on_toggle_ = std::move(cb); }

    bool wants_wheel() const override { return true; }

    Size measure(double avail_w, double) override {
        return clamp_size({std::min(400.0, std::max(200.0, avail_w)), 100.0});
    }

    void layout(const Rect& rect) override {
        bounds_ = rect;
        scroll_y_ = std::clamp(scroll_y_, 0.0, max_scroll());
    }

    void paint(cairo_t* cr, const Rect& dirty) override {
        (void)dirty;
        if (bounds_.empty()) return;

        // Inset rounded container
        cairo_save(cr);
        draw_rounded_rect(cr, bounds_.x, bounds_.y, bounds_.w, bounds_.h, 12.0);
        cairo_set_source_rgba(cr, pal_->inset_bg_rgba.r, pal_->inset_bg_rgba.g,
                              pal_->inset_bg_rgba.b, pal_->inset_bg_rgba.a);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, pal_->inset_border.r, pal_->inset_border.g,
                              pal_->inset_border.b, pal_->inset_border.a);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        draw_rounded_rect(cr, bounds_.x, bounds_.y, bounds_.w, bounds_.h, 12.0);
        cairo_clip(cr);

        auto cols = compute_cols();
        TextEngine& te = TextEngine::instance();

        // Header bar
        cairo_set_source_rgba(cr, pal_->ctrl_bg.r, pal_->ctrl_bg.g, pal_->ctrl_bg.b, pal_->ctrl_bg.a);
        cairo_rectangle(cr, bounds_.x, bounds_.y, bounds_.w, hdr_h_);
        cairo_fill(cr);

        cairo_set_source_rgba(cr, pal_->divider.r, pal_->divider.g, pal_->divider.b, pal_->divider.a);
        cairo_rectangle(cr, bounds_.x, bounds_.y + hdr_h_ - 1.0, bounds_.w, 1.0);
        cairo_fill(cr);

        const char* col_titles[7] = {
            apps_mode_ ? i18n_->t("App") : i18n_->t("Process"),
            i18n_->t("PID"),
            i18n_->t("User"),
            apps_mode_ ? i18n_->t("Count") : i18n_->t("State"),
            i18n_->t("CPU %"),
            i18n_->t("Memory"),
            i18n_->t("Threads")
        };
        for (int i = 0; i < 7; ++i) {
            std::string lbl = col_titles[i];
            if (i == sort_col_) lbl += (sort_desc_ ? " ▼" : " ▲");
            Rgba c = (i == sort_col_) ? pal_->accent_rgba : pal_->text_muted_rgba;
            TextAlign al = (i == 0 || i == 2) ? TextAlign::Left : TextAlign::Right;
            double tx = cols[i].x + 6.0;
            double tw = std::max(10.0, cols[i].w - 12.0);
            te.draw(cr, tx, bounds_.y + 7.0, lbl, 11.0, true, false, c, tw, true, al);
        }

        // Rows region
        double body_y = bounds_.y + hdr_h_;
        double body_h = std::max(0.0, bounds_.h - hdr_h_);
        cairo_rectangle(cr, bounds_.x, body_y, bounds_.w, body_h);
        cairo_clip(cr);

        int first_idx = std::max(0, static_cast<int>(std::floor(scroll_y_ / row_h_)));
        int last_idx = std::min(static_cast<int>(rows_.size()),
                                static_cast<int>(std::ceil((scroll_y_ + body_h) / row_h_)) + 1);

        char buf[64];
        for (int idx = first_idx; idx < last_idx; ++idx) {
            const auto& p = rows_[idx];
            double ry = body_y + idx * row_h_ - scroll_y_;
            bool selected = (p.pid == selected_pid_);
            bool hovered = (idx == hover_idx_);

            if (selected) {
                cairo_set_source_rgba(cr, pal_->accent_rgba.r, pal_->accent_rgba.g,
                                      pal_->accent_rgba.b, 0.22);
                cairo_rectangle(cr, bounds_.x, ry, bounds_.w, row_h_);
                cairo_fill(cr);
            } else if (hovered) {
                cairo_set_source_rgba(cr, pal_->ctrl_hover.r, pal_->ctrl_hover.g,
                                      pal_->ctrl_hover.b, pal_->ctrl_hover.a * 0.6);
                cairo_rectangle(cr, bounds_.x, ry, bounds_.w, row_h_);
                cairo_fill(cr);
            } else if (idx % 2 == 1) {
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, pal_->dark ? 0.015 : 0.02);
                cairo_rectangle(cr, bounds_.x, ry, bounds_.w, row_h_);
                cairo_fill(cr);
            }

            // CPU% bar in col 4
            if (p.cpu_pct > 0.2) {
                double frac = std::clamp(p.cpu_pct / 100.0, 0.0, 1.0);
                double bw = std::max(2.0, (cols[4].w - 10.0) * frac);
                Rgba bc = (p.cpu_pct >= 50.0) ? pal_->warn_rgba : pal_->accent_rgba;
                cairo_set_source_rgba(cr, bc.r, bc.g, bc.b, 0.20);
                draw_rounded_rect(cr, cols[4].x + 5.0, ry + 4.0, bw, row_h_ - 8.0, 4.0);
                cairo_fill(cr);
            }

            // Mem% bar in col 5
            double mem_pct = 100.0 * static_cast<double>(p.rss_kib) / static_cast<double>(mem_total_kib_);
            if (mem_pct > 0.2) {
                double frac = std::clamp(mem_pct / 100.0, 0.0, 1.0);
                double bw = std::max(2.0, (cols[5].w - 10.0) * frac);
                cairo_set_source_rgba(cr, pal_->good_rgba.r, pal_->good_rgba.g,
                                      pal_->good_rgba.b, 0.18);
                draw_rounded_rect(cr, cols[5].x + 5.0, ry + 4.0, bw, row_h_ - 8.0, 4.0);
                cairo_fill(cr);
            }

            double ty = ry + 6.0;
            // 0: Name (with app icon/symbol in apps_mode_, or crisp tree diagram in tree mode)
            double name_x = cols[0].x + 6.0;
            double name_w = std::max(10.0, cols[0].w - 12.0);
            std::string display_name = p.name;
            bool dim_context = false;
            if (apps_mode_) {
                double ix = cols[0].x + 6.0;
                double iy = ry + (row_h_ - 18.0) * 0.5;
                cairo_surface_t* icon_surf = get_icon_surface(p.icon);
                if (icon_surf) {
                    cairo_set_source_surface(cr, icon_surf, ix, iy);
                    cairo_paint(cr);
                } else {
                    // Crisp monogram symbol fallback
                    uint32_t h = 2166136261u;
                    for (unsigned char c : p.name) {
                        h ^= c;
                        h *= 16777619u;
                    }
                    static const Rgba badge_cols[6] = {
                        {0.039, 0.518, 1.000, 0.88},
                        {0.749, 0.353, 0.949, 0.88},
                        {1.000, 0.216, 0.373, 0.88},
                        {1.000, 0.624, 0.039, 0.88},
                        {0.188, 0.820, 0.345, 0.88},
                        {0.392, 0.824, 1.000, 0.88},
                    };
                    const Rgba& bc = badge_cols[h % 6];
                    draw_rounded_rect(cr, ix, iy, 18.0, 18.0, 4.5);
                    cairo_set_source_rgba(cr, bc.r, bc.g, bc.b, bc.a);
                    cairo_fill(cr);

                    std::string ch = "?";
                    for (unsigned char c : p.name) {
                        if (std::isalnum(c)) {
                            ch = std::string(1, static_cast<char>(std::toupper(c)));
                            break;
                        }
                    }
                    te.draw(cr, ix, iy + 2.0, ch, 10.5, true, false,
                            Rgba{1.0, 1.0, 1.0, 0.96}, 18.0, false, TextAlign::Center);
                }
                name_x += 24.0;
                name_w = std::max(10.0, name_w - 24.0);
            } else if (tree_meta_.size() == rows_.size()) {
                const auto& tm = tree_meta_[idx];
                dim_context = tm.filter_context;
                constexpr double kIndent = 15.0;
                constexpr double kChevW = 14.0;
                int max_vd = std::max(1, static_cast<int>((cols[0].w - 96.0) / kIndent));
                int vd = std::min(tm.depth, max_vd);
                double base_x = cols[0].x + 6.0;
                double mid_y = std::floor(ry + row_h_ * 0.5) + 0.5;
                auto slot_cx = [&](int slot) -> double {
                    return std::floor(base_x + slot * kIndent + 6.0) + 0.5;
                };

                cairo_save(cr);
                cairo_set_source_rgba(cr, pal_->text_muted_rgba.r, pal_->text_muted_rgba.g,
                                      pal_->text_muted_rgba.b, pal_->dark ? 0.42 : 0.48);
                cairo_set_line_width(cr, 1.0);

                // Vertical continuation lines for ancestor levels that still have following siblings
                for (int s = 0; s < vd - 1 && s < 64; ++s) {
                    if ((tm.guide_mask >> s) & 1ULL) {
                        double lx = slot_cx(s);
                        cairo_move_to(cr, lx, ry);
                        cairo_line_to(cr, lx, ry + row_h_);
                    }
                }
                // Branch connector (├─ or └─) from parent's trunk to this node
                if (vd > 0) {
                    double lx = slot_cx(vd - 1);
                    double node_x = base_x + vd * kIndent;
                    cairo_move_to(cr, lx, ry);
                    cairo_line_to(cr, lx, tm.is_last ? mid_y : (ry + row_h_));
                    cairo_move_to(cr, lx, mid_y);
                    cairo_line_to(cr, node_x - 1.0, mid_y);
                }
                // Short vertical stem below expanded parent node leading into its first child
                if (tm.has_children && !tm.collapsed && vd < max_vd) {
                    double lx = slot_cx(vd);
                    cairo_move_to(cr, lx, mid_y + 5.0);
                    cairo_line_to(cr, lx, ry + row_h_);
                }
                cairo_stroke(cr);

                // Disclosure chevron (▾ / ▸) for parent nodes, or tiny node dot for leaves
                double cx = slot_cx(vd);
                if (tm.has_children) {
                    Rgba cc = selected ? pal_->accent_rgba : pal_->text_muted_rgba;
                    cairo_set_source_rgba(cr, cc.r, cc.g, cc.b, selected ? 0.95 : 0.85);
                    cairo_set_line_width(cr, 1.4);
                    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
                    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
                    if (tm.collapsed) {
                        cairo_move_to(cr, cx - 2.0, mid_y - 3.5);
                        cairo_line_to(cr, cx + 2.5, mid_y);
                        cairo_line_to(cr, cx - 2.0, mid_y + 3.5);
                    } else {
                        cairo_move_to(cr, cx - 3.5, mid_y - 2.0);
                        cairo_line_to(cr, cx, mid_y + 2.5);
                        cairo_line_to(cr, cx + 3.5, mid_y - 2.0);
                    }
                    cairo_stroke(cr);
                } else {
                    cairo_set_source_rgba(cr, pal_->text_muted_rgba.r, pal_->text_muted_rgba.g,
                                          pal_->text_muted_rgba.b, 0.55);
                    cairo_arc(cr, cx, mid_y, 1.8, 0.0, 6.28318530718);
                    cairo_fill(cr);
                }
                cairo_restore(cr);

                if (tm.collapsed && tm.descendant_count > 0) {
                    display_name += " (+" + std::to_string(tm.descendant_count) + ")";
                }
                double shift = vd * kIndent + kChevW;
                name_x = base_x + shift;
                name_w = std::max(24.0, cols[0].w - 12.0 - shift);
            }
            Rgba name_col = dim_context ? pal_->text_muted_rgba : pal_->text_primary_rgba;
            te.draw(cr, name_x, ty, display_name, 11.5, selected, false,
                    name_col, name_w, true, TextAlign::Left);
            // 1: PID
            std::snprintf(buf, sizeof(buf), "%d", p.pid);
            te.draw(cr, cols[1].x + 6.0, ty, buf, 11.0, false, true,
                    pal_->text_muted_rgba, std::max(10.0, cols[1].w - 12.0), true, TextAlign::Right);
            // 2: User
            te.draw(cr, cols[2].x + 6.0, ty, p.user, 11.0, false, false,
                    pal_->text_muted_rgba, std::max(10.0, cols[2].w - 12.0), true, TextAlign::Left);
            // 3: State (or process count in apps_mode_)
            if (apps_mode_) {
                std::snprintf(buf, sizeof(buf), "%d", p.ppid);
                te.draw(cr, cols[3].x + 6.0, ty, buf, 11.0, false, true,
                        pal_->text_muted_rgba, std::max(10.0, cols[3].w - 12.0), false, TextAlign::Right);
            } else {
                char st_str[2] = {p.state, '\0'};
                Rgba st_col = (p.state == 'R') ? pal_->good_rgba
                            : (p.state == 'Z' || p.state == 'D') ? pal_->danger_rgba
                            : pal_->text_muted_rgba;
                te.draw(cr, cols[3].x + 6.0, ty, st_str, 11.0, p.state == 'R', true,
                        st_col, std::max(10.0, cols[3].w - 12.0), false, TextAlign::Right);
            }
            // 4: CPU %
            std::snprintf(buf, sizeof(buf), "%.1f%%", p.cpu_pct);
            te.draw(cr, cols[4].x + 6.0, ty, buf, 11.0, p.cpu_pct >= 5.0, true,
                    pal_->text_primary_rgba, std::max(10.0, cols[4].w - 12.0), false, TextAlign::Right);
            // 5: Memory
            std::string mstr = SysMonitor::format_bytes(p.rss_kib * 1024ULL);
            te.draw(cr, cols[5].x + 6.0, ty, mstr, 11.0, false, true,
                    pal_->text_primary_rgba, std::max(10.0, cols[5].w - 12.0), true, TextAlign::Right);
            // 6: Threads
            std::snprintf(buf, sizeof(buf), "%d", p.threads);
            te.draw(cr, cols[6].x + 6.0, ty, buf, 11.0, false, true,
                    pal_->text_muted_rgba, std::max(10.0, cols[6].w - 12.0), false, TextAlign::Right);
        }

        // Scrollbar
        Rect thumb = scrollbar_thumb();
        if (!thumb.empty()) {
            double alpha = dragging_bar_ ? 0.65 : (hover_bar_ ? 0.50 : 0.32);
            cairo_set_source_rgba(cr, pal_->text_muted_rgba.r, pal_->text_muted_rgba.g,
                                  pal_->text_muted_rgba.b, alpha);
            draw_rounded_rect(cr, thumb.x, thumb.y, thumb.w, thumb.h, 3.0);
            cairo_fill(cr);
        }

        cairo_restore(cr);
    }

    bool on_wheel(double, double, double, double dy) override {
        double ms = max_scroll();
        if (ms <= 0.5) return false;
        double step = dy * 26.0;
        if (std::abs(dy) >= 0.5 && std::abs(step) < 52.0) {
            step = (dy > 0.0) ? 52.0 : -52.0;
        }
        double next = std::clamp(scroll_y_ + step, 0.0, ms);
        if (next != scroll_y_) {
            scroll_y_ = next;
            invalidate();
        }
        return true;
    }

    bool on_mouse_move(double x, double y) override {
        if (dragging_bar_) {
            Rect tr = scrollbar_track();
            Rect thumb = scrollbar_thumb();
            double span = std::max(1.0, tr.h - thumb.h);
            double ds = (y - drag_start_y_) / span * max_scroll();
            double next = std::clamp(drag_start_scroll_ + ds, 0.0, max_scroll());
            if (next != scroll_y_) {
                scroll_y_ = next;
                invalidate();
            }
            return true;
        }
        Rect tr = scrollbar_track();
        bool next_bar = !tr.empty() && x >= tr.x - 6.0 && y >= tr.y;
        double body_y = bounds_.y + hdr_h_;
        int next_hover = -1;
        if (!next_bar && y >= body_y && x >= bounds_.x && x < bounds_.x + bounds_.w) {
            int idx = static_cast<int>(std::floor((y - body_y + scroll_y_) / row_h_));
            if (idx >= 0 && idx < static_cast<int>(rows_.size())) next_hover = idx;
        }
        if (next_hover != hover_idx_ || next_bar != hover_bar_) {
            hover_idx_ = next_hover;
            hover_bar_ = next_bar;
            invalidate();
        }
        return true;
    }

    void on_hover_changed(bool hover) override {
        if (!hover && (hover_idx_ != -1 || hover_bar_)) {
            hover_idx_ = -1;
            hover_bar_ = false;
            invalidate();
        }
    }

    bool on_mouse_down(double x, double y, int button, uint32_t) override {
        if (button != MouseLeft && button != MouseRight) return false;
        if (button == MouseLeft) {
            Rect thumb = scrollbar_thumb();
            if (!thumb.empty() && x >= thumb.x - 6.0 && y >= bounds_.y + hdr_h_) {
                if (y >= thumb.y && y <= thumb.y + thumb.h) {
                    dragging_bar_ = true;
                    drag_start_y_ = y;
                    drag_start_scroll_ = scroll_y_;
                } else {
                    Rect tr = scrollbar_track();
                    double ratio = (y - tr.y - thumb.h * 0.5) / std::max(1.0, tr.h - thumb.h);
                    scroll_y_ = std::clamp(ratio * max_scroll(), 0.0, max_scroll());
                    dragging_bar_ = true;
                    drag_start_y_ = y;
                    drag_start_scroll_ = scroll_y_;
                }
                invalidate();
                return true;
            }
        }
        if (y >= bounds_.y && y < bounds_.y + hdr_h_) {
            if (button != MouseLeft) return true;
            auto cols = compute_cols();
            for (int i = 0; i < 7; ++i) {
                if (x >= cols[i].x && x < cols[i].x + cols[i].w) {
                    if (on_sort_) on_sort_(i);
                    return true;
                }
            }
            return true;
        }
        double body_y = bounds_.y + hdr_h_;
        if (y >= body_y) {
            int idx = static_cast<int>(std::floor((y - body_y + scroll_y_) / row_h_));
            if (idx >= 0 && idx < static_cast<int>(rows_.size())) {
                if (button == MouseLeft && !apps_mode_ &&
                    tree_meta_.size() == rows_.size() && tree_meta_[idx].has_children) {
                    auto cols = compute_cols();
                    constexpr double kIndent = 15.0;
                    int max_vd = std::max(1, static_cast<int>((cols[0].w - 96.0) / kIndent));
                    int vd = std::min(tree_meta_[idx].depth, max_vd);
                    double chev_x = cols[0].x + 6.0 + vd * kIndent;
                    if (x >= chev_x - 4.0 && x <= chev_x + 16.0 && on_toggle_) {
                        on_toggle_(rows_[idx].pid);
                        return true;
                    }
                }
                selected_pid_ = rows_[idx].pid;
                if (on_select_) on_select_(selected_pid_);
                invalidate();
                if (button == MouseRight && on_context_) {
                    on_context_(selected_pid_, x, y);
                }
                return true;
            }
        }
        return false;
    }

    bool on_mouse_up(double, double, int button) override {
        if (button == MouseLeft && dragging_bar_) {
            dragging_bar_ = false;
            invalidate();
            return true;
        }
        return false;
    }

private:
    struct ColSpan { double x; double w; };

    std::vector<ColSpan> compute_cols() const {
        double x = bounds_.x + 6.0;
        double avail = std::max(200.0, bounds_.w - 18.0);
        // Fixed widths for PID, User, State, CPU, Mem, Threads; rest goes to Name
        double w_pid = 68.0;
        double w_user = 88.0;
        double w_state = 48.0;
        double w_cpu = 84.0;
        double w_mem = 96.0;
        double w_thr = 64.0;
        double w_name = std::max(120.0, avail - (w_pid + w_user + w_state + w_cpu + w_mem + w_thr));
        double ws[7] = {w_name, w_pid, w_user, w_state, w_cpu, w_mem, w_thr};
        std::vector<ColSpan> out(7);
        for (int i = 0; i < 7; ++i) {
            out[i] = {x, ws[i]};
            x += ws[i];
        }
        return out;
    }

    double max_scroll() const {
        double body_h = std::max(0.0, bounds_.h - hdr_h_);
        double total_h = static_cast<double>(rows_.size()) * row_h_;
        return std::max(0.0, total_h - body_h);
    }

    Rect scrollbar_track() const {
        double body_y = bounds_.y + hdr_h_ + 2.0;
        double body_h = std::max(0.0, bounds_.h - hdr_h_ - 4.0);
        if (max_scroll() <= 0.5 || body_h <= 20.0) return {};
        return {bounds_.x + bounds_.w - 9.0, body_y, 6.0, body_h};
    }

    Rect scrollbar_thumb() const {
        Rect tr = scrollbar_track();
        if (tr.empty()) return {};
        double body_h = std::max(0.0, bounds_.h - hdr_h_);
        double total_h = std::max(1.0, static_cast<double>(rows_.size()) * row_h_);
        double thumb_h = std::max(24.0, tr.h * (body_h / total_h));
        double ms = max_scroll();
        double thumb_y = tr.y + (tr.h - thumb_h) * (ms > 0.0 ? (scroll_y_ / ms) : 0.0);
        return {tr.x, thumb_y, tr.w, thumb_h};
    }

    cairo_surface_t* get_icon_surface(const std::string& icon_name) {
        if (icon_name.empty()) return nullptr;
        auto it = icon_cache_.find(icon_name);
        if (it != icon_cache_.end()) return it->second;

        cairo_surface_t* scaled = nullptr;
        std::string path = SysMonitor::resolve_icon_path(icon_name);
        if (!path.empty()) {
            if (path.size() > 4 && path.substr(path.size() - 4) == ".svg") {
#ifdef RC_HAVE_RSVG
                RsvgHandle* handle = rsvg_handle_new_from_file(path.c_str(), nullptr);
                if (handle) {
                    scaled = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 18, 18);
                    cairo_t* icr = cairo_create(scaled);
                    RsvgRectangle viewport{0.0, 0.0, 18.0, 18.0};
                    if (!rsvg_handle_render_document(handle, icr, &viewport, nullptr)) {
                        cairo_surface_destroy(scaled);
                        scaled = nullptr;
                    }
                    cairo_destroy(icr);
                    g_object_unref(handle);
                }
#endif
            } else {
                cairo_surface_t* src = cairo_image_surface_create_from_png(path.c_str());
                if (src && cairo_surface_status(src) == CAIRO_STATUS_SUCCESS) {
                    int sw = cairo_image_surface_get_width(src);
                    int sh = cairo_image_surface_get_height(src);
                    if (sw > 0 && sh > 0) {
                        scaled = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 18, 18);
                        cairo_t* icr = cairo_create(scaled);
                        cairo_scale(icr, 18.0 / static_cast<double>(sw), 18.0 / static_cast<double>(sh));
                        cairo_set_source_surface(icr, src, 0.0, 0.0);
                        cairo_pattern_set_filter(cairo_get_source(icr), CAIRO_FILTER_BILINEAR);
                        cairo_paint(icr);
                        cairo_destroy(icr);
                    }
                }
                if (src) cairo_surface_destroy(src);
            }
        }
        icon_cache_[icon_name] = scaled;
        return scaled;
    }

    I18n* i18n_;
    bool apps_mode_ = false;
    std::unordered_map<std::string, cairo_surface_t*> icon_cache_;
    std::vector<ProcessInfo> rows_;
    std::vector<ProcessTreeMeta> tree_meta_;
    uint64_t mem_total_kib_ = 1;
    int sort_col_ = 4;
    bool sort_desc_ = true;
    int selected_pid_ = -1;
    int hover_idx_ = -1;
    bool hover_bar_ = false;
    bool dragging_bar_ = false;
    double drag_start_y_ = 0.0;
    double drag_start_scroll_ = 0.0;
    double scroll_y_ = 0.0;
    double hdr_h_ = 28.0;
    double row_h_ = 26.0;
    SelectCb on_select_;
    SortCb on_sort_;
    ContextCb on_context_;
    ToggleCb on_toggle_;
};

// ==================== CoreBarsWidget ====================

class CoreBarsWidget : public Widget {
public:
    explicit CoreBarsWidget(const ThemePalette* pal) : Widget(pal) {}

    void set_cores(std::vector<CoreUsage> cores) {
        cores_ = std::move(cores);
        invalidate();
    }

    Size measure(double avail_w, double) override {
        int cols = std::max(2, std::min(8, static_cast<int>(avail_w / 115.0)));
        int rows = cores_.empty() ? 1 : (static_cast<int>(cores_.size()) + cols - 1) / cols;
        return clamp_size({avail_w, rows * 28.0 + 4.0});
    }

    void paint(cairo_t* cr, const Rect&) override {
        if (bounds_.empty() || cores_.empty()) return;
        int cols = std::max(2, std::min(8, static_cast<int>(bounds_.w / 115.0)));
        double gap = 6.0;
        double cw = (bounds_.w - gap * (cols - 1)) / cols;
        double ch = 24.0;
        TextEngine& te = TextEngine::instance();
        char buf[48];

        for (size_t i = 0; i < cores_.size(); ++i) {
            int r = static_cast<int>(i) / cols;
            int c = static_cast<int>(i) % cols;
            double x = bounds_.x + c * (cw + gap);
            double y = bounds_.y + r * (ch + 4.0);

            draw_rounded_rect(cr, x, y, cw, ch, 6.0);
            cairo_set_source_rgba(cr, pal_->inset_bg_rgba.r, pal_->inset_bg_rgba.g,
                                  pal_->inset_bg_rgba.b, pal_->inset_bg_rgba.a);
            cairo_fill(cr);

            double frac = std::clamp(cores_[i].pct / 100.0, 0.0, 1.0);
            if (frac > 0.01) {
                Rgba bc = (cores_[i].pct >= 80.0) ? pal_->warn_rgba : pal_->accent_rgba;
                cairo_save(cr);
                draw_rounded_rect(cr, x, y, cw, ch, 6.0);
                cairo_clip(cr);
                cairo_set_source_rgba(cr, bc.r, bc.g, bc.b, 0.25);
                cairo_rectangle(cr, x, y, cw * frac, ch);
                cairo_fill(cr);
                cairo_restore(cr);
            }

            std::snprintf(buf, sizeof(buf), "C%d", cores_[i].id);
            te.draw(cr, x + 6.0, y + 5.0, buf, 10.5, true, true, pal_->text_muted_rgba, cw * 0.4, false, TextAlign::Left);
            std::snprintf(buf, sizeof(buf), "%.0f%%", cores_[i].pct);
            te.draw(cr, x + 6.0, y + 5.0, buf, 10.5, false, true, pal_->text_primary_rgba, cw - 12.0, false, TextAlign::Right);
        }
    }

private:
    std::vector<CoreUsage> cores_;
};

// ==================== MonitorView ====================

MonitorView::MonitorView(AppState* state, I18n* i18n, ThemeEngine* theme, AppActions actions)
    : state_(state), i18n_(i18n), theme_(theme), act_(std::move(actions)) {
    sysmon_.set_prefer_zh(i18n_ && i18n_->zh);
    build();
    tick();
}

void MonitorView::build() {
    const ThemePalette* pal = theme_->palette_ptr();
    outer_owned_ = std::make_unique<Box>(pal, Orientation::Vertical, 8.0, Insets(12.0, 8.0, 12.0, 12.0));
    outer_ = outer_owned_.get();

    // Top bar: Sub-tabs + Live Summary Strip
    auto* top_card = outer_->add<Card>(pal, "", "", HeroTint::None, true);
    top_card->set_padding(Insets(10.0, 6.0, 10.0, 6.0));
    auto* top_row = top_card->body()->add<Box>(pal, Orientation::Horizontal, 12.0);
    top_row->set_cross_align(Align::Center);

    sub_tabs_ = top_row->add<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
        {"apps", i18n_->t("Apps")},
        {"procs", i18n_->t("Processes")},
        {"perf", i18n_->t("Performance")},
        {"hw", i18n_->t("Hardware")}
    }, true, false);
    sub_tabs_->set_active(active_tab_, false);
    sub_tabs_->set_on_change([this](const std::string& id) {
        active_tab_ = id;
        stack_->set_active(id);
        if (id == "apps") { rebuild_apps_list(true); update_selected_app_bar(); }
        if (id == "procs") { rebuild_process_list(true); update_selected_bar(); }
        if (id == "hw") ensure_hardware_scanned(false);
        if (id == "perf") refresh_performance();
    });

    auto* sum_box = top_row->add<Box>(pal, Orientation::Horizontal, 11.0);
    sum_box->set_flex_grow(1.0);
    sum_box->set_cross_align(Align::Center);
    lbl_sum_cpu_ = sum_box->add<Label>(pal, "CPU: —", 11.5, true, true, false);
    lbl_sum_mem_ = sum_box->add<Label>(pal, "RAM: —", 11.5, true, true, false);
    lbl_sum_gpu_ = sum_box->add<Label>(pal, "GPU: —", 11.5, true, true, false);
    lbl_sum_procs_ = sum_box->add<Label>(pal, "Procs: —", 11.5, false, true, true);
    lbl_sum_disk_ = sum_box->add<Label>(pal, "Disk: —", 11.5, false, true, true);
    lbl_sum_net_ = sum_box->add<Label>(pal, "Net: —", 11.5, false, true, true);

    stack_ = outer_->add<StackBox>(pal);
    stack_->set_flex_grow(1.0);

    // ---- Tab 0: Opened Apps ----
    {
        auto page = std::make_unique<Box>(pal, Orientation::Vertical, 8.0);
        auto* toolbar = page->add<Box>(pal, Orientation::Horizontal, 8.0);
        toolbar->set_cross_align(Align::Center);

        search_app_ = toolbar->add<TextInput>(pal, i18n_->t("Filter opened apps..."));
        search_app_->set_flex_grow(1.0);
        search_app_->set_on_change([this](const std::string& txt) {
            app_filter_text_ = to_lower_str(txt);
            rebuild_apps_list(true);
        });

        btn_app_pause_ = toolbar->add<Button>(pal, i18n_->t("Pause"), ButtonVariant::Chip);
        btn_app_pause_->set_on_click([this]() {
            paused_ = !paused_;
            btn_app_pause_->set_active(paused_);
            btn_app_pause_->set_label(paused_ ? i18n_->t("Resume") : i18n_->t("Pause"));
            if (btn_pause_) {
                btn_pause_->set_active(paused_);
                btn_pause_->set_label(paused_ ? i18n_->t("Resume") : i18n_->t("Pause"));
            }
        });

        btn_end_app_ = toolbar->add<Button>(pal, i18n_->t("End App"), ButtonVariant::Default);
        btn_end_app_->set_enabled(false);
        btn_end_app_->set_on_click([this]() { kill_selected_app(SIGTERM); });

        btn_kill_app_ = toolbar->add<Button>(pal, i18n_->t("Force Kill"), ButtonVariant::Default);
        btn_kill_app_->set_enabled(false);
        btn_kill_app_->set_on_click([this]() { kill_selected_app(SIGKILL); });

        app_table_ = page->add<ProcessTableWidget>(pal, i18n_, true);
        app_table_->set_on_select([this](int pid) {
            for (const auto& a : live_.opened_apps) {
                if (a.main_pid == pid) {
                    selected_app_name_ = a.app_name;
                    break;
                }
            }
            update_selected_app_bar();
        });
        app_table_->set_on_sort([this](int col) {
            if (app_sort_col_ == col) app_sort_desc_ = !app_sort_desc_;
            else {
                app_sort_col_ = col;
                app_sort_desc_ = (col == 3 || col == 4 || col == 5 || col == 6);
            }
            rebuild_apps_list(true);
        });
        app_table_->set_on_context([this](int pid, double x, double y) {
            for (const auto& a : live_.opened_apps) {
                if (a.main_pid == pid) {
                    selected_app_name_ = a.app_name;
                    break;
                }
            }
            update_selected_app_bar();
            if (!outer_ || !outer_->root()) return;
            int cur_nice = 0;
            std::vector<int> pids;
            std::string label = selected_app_name_;
            for (const auto& a : live_.opened_apps) {
                if (a.app_name == selected_app_name_) {
                    cur_nice = a.nice;
                    pids = a.pids;
                    break;
                }
            }
            std::vector<std::pair<std::string, std::string>> items = {
                {"term", i18n_->t("End App")},
                {"kill", i18n_->t("Force Kill")},
                {"prio:-10", i18n_->t("Priority: Very High (-10)")},
                {"prio:-5", i18n_->t("Priority: High (-5)")},
                {"prio:0", i18n_->t("Priority: Normal (0)")},
                {"prio:5", i18n_->t("Priority: Below Normal (+5)")},
                {"prio:10", i18n_->t("Priority: Low (+10)")},
                {"prio:19", i18n_->t("Priority: Very Low (+19)")},
            };
            std::string cur_id = "prio:" + std::to_string(cur_nice);
            outer_->root()->show_context_menu({x, y, 1.0, 1.0}, items, cur_id,
                [this, pids, label](const std::string& choice) {
                    if (choice == "term") {
                        kill_selected_app(SIGTERM);
                    } else if (choice == "kill") {
                        kill_selected_app(SIGKILL);
                    } else if (choice.rfind("prio:", 0) == 0) {
                        int nv = std::atoi(choice.c_str() + 5);
                        std::string err;
                        bool need_root = false;
                        if (SysMonitor::set_app_priority(pids, nv, err, &need_root)) {
                            if (act_.show_toast) {
                                char msg[128];
                                std::snprintf(msg, sizeof(msg), "%s: nice %d", label.c_str(), nv);
                                act_.show_toast(msg, false);
                            }
                            tick();
                        } else if (need_root && act_.elevate_priority) {
                            act_.elevate_priority(pids, nv, label);
                        } else if (act_.show_toast) {
                            act_.show_toast("Priority failed: " + err, true);
                        }
                    }
                });
        });

        auto* sel_card = page->add<Card>(pal, "", "", HeroTint::None, true);
        sel_card->set_padding(Insets(10.0, 6.0, 10.0, 6.0));
        lbl_sel_app_ = sel_card->body()->add<Label>(pal, i18n_->t("Select an opened app to inspect or close"), 11.5, false, true, true);
        lbl_sel_app_->set_ellipsize(true);

        stack_->add_page("apps", std::move(page));
    }

    // ---- Tab 1: Processes ----
    {
        auto page = std::make_unique<Box>(pal, Orientation::Vertical, 8.0);
        auto* toolbar = page->add<Box>(pal, Orientation::Horizontal, 8.0);
        toolbar->set_cross_align(Align::Center);

        search_proc_ = toolbar->add<TextInput>(pal, i18n_->t("Filter process, user, PID..."));
        search_proc_->set_flex_grow(1.0);
        search_proc_->set_on_change([this](const std::string& txt) {
            filter_text_ = to_lower_str(txt);
            rebuild_process_list(true);
        });

        btn_tree_ = toolbar->add<Button>(pal, i18n_->t("Tree"), ButtonVariant::Chip);
        btn_tree_->set_active(tree_mode_);
        btn_tree_->set_on_click([this]() {
            tree_mode_ = !tree_mode_;
            btn_tree_->set_active(tree_mode_);
            rebuild_process_list(true);
        });

        btn_pause_ = toolbar->add<Button>(pal, i18n_->t("Pause"), ButtonVariant::Chip);
        btn_pause_->set_on_click([this]() {
            paused_ = !paused_;
            btn_pause_->set_active(paused_);
            btn_pause_->set_label(paused_ ? i18n_->t("Resume") : i18n_->t("Pause"));
        });

        btn_end_proc_ = toolbar->add<Button>(pal, i18n_->t("End Process"), ButtonVariant::Default);
        btn_end_proc_->set_enabled(false);
        btn_end_proc_->set_on_click([this]() { kill_selected(SIGTERM); });

        btn_kill_proc_ = toolbar->add<Button>(pal, i18n_->t("Force Kill"), ButtonVariant::Default);
        btn_kill_proc_->set_enabled(false);
        btn_kill_proc_->set_on_click([this]() { kill_selected(SIGKILL); });

        proc_table_ = page->add<ProcessTableWidget>(pal, i18n_);
        proc_table_->set_on_select([this](int pid) {
            selected_pid_ = pid;
            update_selected_bar();
        });
        proc_table_->set_on_sort([this](int col) {
            if (sort_col_ == col) sort_desc_ = !sort_desc_;
            else {
                sort_col_ = col;
                sort_desc_ = (col == 4 || col == 5 || col == 6);
            }
            rebuild_process_list(true);
        });
        proc_table_->set_on_toggle_collapse([this](int pid) {
            if (collapsed_pids_.count(pid)) collapsed_pids_.erase(pid);
            else collapsed_pids_.insert(pid);
            rebuild_process_list(true);
        });
        proc_table_->set_on_context([this](int pid, double x, double y) {
            selected_pid_ = pid;
            update_selected_bar();
            if (!outer_ || !outer_->root()) return;
            int cur_nice = 0;
            for (const auto& p : live_.processes) {
                if (p.pid == pid) {
                    cur_nice = p.nice;
                    break;
                }
            }
            std::vector<std::pair<std::string, std::string>> items = {
                {"term", i18n_->t("End Process")},
                {"kill", i18n_->t("Force Kill")},
                {"prio:-10", i18n_->t("Priority: Very High (-10)")},
                {"prio:-5", i18n_->t("Priority: High (-5)")},
                {"prio:0", i18n_->t("Priority: Normal (0)")},
                {"prio:5", i18n_->t("Priority: Below Normal (+5)")},
                {"prio:10", i18n_->t("Priority: Low (+10)")},
                {"prio:19", i18n_->t("Priority: Very Low (+19)")},
            };
            std::string cur_id = "prio:" + std::to_string(cur_nice);
            outer_->root()->show_context_menu({x, y, 1.0, 1.0}, items, cur_id,
                [this, pid](const std::string& choice) {
                    if (choice == "term") {
                        kill_selected(SIGTERM);
                    } else if (choice == "kill") {
                        kill_selected(SIGKILL);
                    } else if (choice.rfind("prio:", 0) == 0) {
                        int nv = std::atoi(choice.c_str() + 5);
                        std::string err;
                        bool need_root = false;
                        if (SysMonitor::set_process_priority(pid, nv, err, &need_root)) {
                            if (act_.show_toast) {
                                char msg[96];
                                std::snprintf(msg, sizeof(msg), "PID %d: nice %d", pid, nv);
                                act_.show_toast(msg, false);
                            }
                            tick();
                        } else if (need_root && act_.elevate_priority) {
                            act_.elevate_priority({pid}, nv, "PID " + std::to_string(pid));
                        } else if (act_.show_toast) {
                            act_.show_toast("Priority failed: " + err, true);
                        }
                    }
                });
        });

        auto* sel_card = page->add<Card>(pal, "", "", HeroTint::None, true);
        sel_card->set_padding(Insets(10.0, 6.0, 10.0, 6.0));
        lbl_sel_proc_ = sel_card->body()->add<Label>(pal, i18n_->t("Select a process to inspect or terminate"), 11.5, false, true, true);
        lbl_sel_proc_->set_ellipsize(true);

        stack_->add_page("procs", std::move(page));
    }

    // ---- Tab 2: Performance ----
    {
        auto scroll_owned = std::make_unique<ScrollView>(pal);
        perf_scroll_ = scroll_owned.get();
        auto body_owned = std::make_unique<Box>(pal, Orientation::Vertical, 10.0, Insets(0.0, 0.0, 4.0, 8.0));
        Box* pbody = body_owned.get();
        perf_scroll_->set_content(std::move(body_owned));

        auto* top_grid = pbody->add<ResponsiveGrid>(pal, 3, 300.0, 10.0, 10.0, true);

        // CPU Card
        {
            auto* card = top_grid->add<Card>(pal, i18n_->t("CPU"), "", HeroTint::Cpu, false);
            card->set_hero_header_style(true);
            auto* row = card->body()->add<Box>(pal, Orientation::Horizontal, 10.0);
            row->set_cross_align(Align::Center);
            ring_cpu_ = row->add<RingGauge>(pal, 50);
            auto* meta = row->add<Box>(pal, Orientation::Vertical, 2.0);
            meta->set_flex_grow(1.0);
            lbl_cpu_val_ = meta->add<Label>(pal, "—", 16.0, true, true, false);
            lbl_cpu_sub_ = meta->add<Label>(pal, "—", 11.0, false, true, true);
            chart_cpu_ = card->body()->add<TimeChart>(pal, "%", 0.0, 25.0, true);
        }

        // Memory Card
        {
            auto* card = top_grid->add<Card>(pal, i18n_->t("Memory"), "", HeroTint::Pwr, false);
            card->set_hero_header_style(true);
            auto* row = card->body()->add<Box>(pal, Orientation::Horizontal, 10.0);
            row->set_cross_align(Align::Center);
            ring_mem_ = row->add<RingGauge>(pal, 50);
            auto* meta = row->add<Box>(pal, Orientation::Vertical, 2.0);
            meta->set_flex_grow(1.0);
            lbl_mem_val_ = meta->add<Label>(pal, "—", 16.0, true, true, false);
            lbl_mem_sub_ = meta->add<Label>(pal, "—", 11.0, false, true, true);
            chart_mem_ = card->body()->add<TimeChart>(pal, "%", 0.0, 25.0, true);
            lbl_mem_detail_ = card->body()->add<Label>(pal, "—", 11.0, false, true, true);
        }

        // GPU Card
        {
            auto* card = top_grid->add<Card>(pal, i18n_->t("GPU"), "", HeroTint::Gpu, false);
            card->set_hero_header_style(true);
            sw_gpu_poll_ = card->header_right()->add<SwitchToggle>(pal, false);
            sw_gpu_poll_->set_tooltip(i18n_->t("Auto-Poll GPU"));
            sw_gpu_poll_->set_on_toggle([this](bool on) {
                if (act_.update_prefs) act_.update_prefs(Json(JsonObject{{"gpu_poll", on}}));
            });
            auto* btn_gpu = card->header_right()->add<Button>(pal, "↻", ButtonVariant::Chip);
            btn_gpu->set_tooltip(i18n_->t("Read GPU"));
            btn_gpu->set_on_click([this]() {
                if (act_.read_gpu) act_.read_gpu();
            });
            auto* row = card->body()->add<Box>(pal, Orientation::Horizontal, 10.0);
            row->set_cross_align(Align::Center);
            ring_gpu_ = row->add<RingGauge>(pal, 50);
            auto* meta = row->add<Box>(pal, Orientation::Vertical, 2.0);
            meta->set_flex_grow(1.0);
            lbl_gpu_val_ = meta->add<Label>(pal, "—", 16.0, true, true, false);
            lbl_gpu_sub_ = meta->add<Label>(pal, "—", 11.0, false, true, true);
            chart_gpu_ = card->body()->add<TimeChart>(pal, "%", 0.0, 25.0, true);
            lbl_gpu_detail_ = card->body()->add<Label>(pal, "—", 11.0, false, true, true);
        }

        // Per-Core Utilization Card
        {
            auto* card = pbody->add<Card>(pal, i18n_->t("Logical Cores"), "", HeroTint::Cpu, false);
            core_bars_ = card->body()->add<CoreBarsWidget>(pal);
        }

        // Network & Disk Grid
        auto* io_grid = pbody->add<ResponsiveGrid>(pal, 2, 380.0, 10.0, 10.0, false);

        {
            auto* card = io_grid->add<Card>(pal, i18n_->t("Network"), "", HeroTint::Fan, false);
            lbl_net_val_ = card->header_right()->add<Label>(pal, "—", 11.5, true, true, false);
            chart_net_ = card->body()->add<TimeChart>(pal, "KiB/s", 0.0, 100.0, true);
            net_list_box_ = card->body()->add<Box>(pal, Orientation::Vertical, 4.0);
        }

        {
            auto* card = io_grid->add<Card>(pal, i18n_->t("Disks & Storage"), "", HeroTint::None, false);
            lbl_disk_val_ = card->header_right()->add<Label>(pal, "—", 11.5, true, true, false);
            chart_disk_ = card->body()->add<TimeChart>(pal, "MiB/s", 0.0, 10.0, true);
            disk_list_box_ = card->body()->add<Box>(pal, Orientation::Vertical, 4.0);
            card->body()->add<Separator>(pal, Orientation::Horizontal);
            mount_list_box_ = card->body()->add<Box>(pal, Orientation::Vertical, 4.0);
        }

        stack_->add_page("perf", std::move(scroll_owned));
    }

    // ---- Tab 3: Hardware ----
    {
        auto scroll_owned = std::make_unique<ScrollView>(pal);
        hw_scroll_ = scroll_owned.get();
        auto body_owned = std::make_unique<Box>(pal, Orientation::Vertical, 10.0, Insets(0.0, 0.0, 4.0, 8.0));
        hw_body_ = body_owned.get();
        hw_scroll_->set_content(std::move(body_owned));

        auto* hdr_row = hw_body_->add<Box>(pal, Orientation::Horizontal, 8.0);
        hdr_row->set_cross_align(Align::Center);
        auto* hw_lbl = hdr_row->add<Label>(pal, i18n_->t("Complete Hardware Inventory"), 13.0, true, false, false);
        hw_lbl->set_flex_grow(1.0);
        auto* btn_rescan = hdr_row->add<Button>(pal, i18n_->t("Refresh Hardware"), ButtonVariant::Chip);
        btn_rescan->set_on_click([this]() { ensure_hardware_scanned(true); });

        auto* hw_grid = hw_body_->add<ResponsiveGrid>(pal, 2, 380.0, 10.0, 10.0, false);
        hw_sys_box_ = hw_grid->add<Card>(pal, i18n_->t("System & BIOS"), "", HeroTint::None, false)->body();
        hw_cpu_box_ = hw_grid->add<Card>(pal, i18n_->t("Processor & Power Limits"), "", HeroTint::Cpu, false)->body();

        auto* ccd_card = hw_body_->add<Card>(pal, i18n_->t("CCD0 & CCD1 Status & Kernel PBO"), "", HeroTint::Cpu, false);
        auto* btn_read_pbo = ccd_card->header_right()->add<Button>(pal, i18n_->t("Read Kernel PBO (Root)"), ButtonVariant::Chip);
        btn_read_pbo->set_on_click([this]() {
            if (act_.pbo_read) act_.pbo_read();
        });
        hw_ccd_box_ = ccd_card->body();

        auto* hw_grid2 = hw_body_->add<ResponsiveGrid>(pal, 2, 380.0, 10.0, 10.0, false);
        hw_gpu_box_ = hw_grid2->add<Card>(pal, i18n_->t("Graphics & Display"), "", HeroTint::Gpu, false)->body();
        hw_power_box_ = hw_grid2->add<Card>(pal, i18n_->t("Battery, Power & Cooling"), "", HeroTint::Fan, false)->body();

        hw_sensor_box_ = hw_body_->add<Card>(pal, i18n_->t("All Hardware Sensors (hwmon)"), "", HeroTint::None, false)->body();
        auto* bus_grid = hw_body_->add<ResponsiveGrid>(pal, 2, 380.0, 10.0, 10.0, false);
        hw_pci_box_ = bus_grid->add<Card>(pal, i18n_->t("PCI Devices"), "", HeroTint::None, false)->body();
        hw_usb_box_ = bus_grid->add<Card>(pal, i18n_->t("USB Devices"), "", HeroTint::None, false)->body();

        stack_->add_page("hw", std::move(scroll_owned));
    }

    stack_->set_active(active_tab_);
}

void MonitorView::tick() {
    if (!paused_) {
        live_ = sysmon_.tick_live();
        push_hist(hist_cpu_, live_.timestamp_ms, live_.cpu_pct);
        double mem_pct = (live_.mem_total_kib > 0)
                             ? (100.0 * static_cast<double>(live_.mem_used_kib) / static_cast<double>(live_.mem_total_kib))
                             : 0.0;
        push_hist(hist_mem_, live_.timestamp_ms, mem_pct);

        double gpu_u = 0.0;
        if (live_.nv_gpu.active && live_.nv_gpu.util_pct >= 0.0) {
            gpu_u = live_.nv_gpu.util_pct;
        } else if (state_ && state_->gpu_live.util) {
            gpu_u = *state_->gpu_live.util;
        } else {
            for (const auto& g : live_.drm_gpus) {
                if (g.busy_pct >= 0.0) {
                    gpu_u = g.busy_pct;
                    break;
                }
            }
        }
        push_hist(hist_gpu_, live_.timestamp_ms, gpu_u);

        push_hist(hist_net_, live_.timestamp_ms, (live_.total_net_rx_bps + live_.total_net_tx_bps) / 1024.0);
        push_hist(hist_disk_, live_.timestamp_ms, (live_.total_disk_read_bps + live_.total_disk_write_bps) / (1024.0 * 1024.0));
    }

    // Update top summary strip
    char buf[96];
    std::snprintf(buf, sizeof(buf), "CPU: %.1f%%", live_.cpu_pct);
    lbl_sum_cpu_->set_text(buf);

    std::snprintf(buf, sizeof(buf), "RAM: %s / %s",
                  SysMonitor::format_bytes(live_.mem_used_kib * 1024ULL).c_str(),
                  SysMonitor::format_bytes(live_.mem_total_kib * 1024ULL).c_str());
    lbl_sum_mem_->set_text(buf);

    if (lbl_sum_gpu_) {
        if (live_.nv_gpu.active && live_.nv_gpu.power_draw_w >= 0.0) {
            if (live_.nv_gpu.util_pct >= 0.0) {
                std::snprintf(buf, sizeof(buf), "GPU: %.0f%% · %.1f W", live_.nv_gpu.util_pct, live_.nv_gpu.power_draw_w);
            } else {
                std::snprintf(buf, sizeof(buf), "GPU: %.1f W", live_.nv_gpu.power_draw_w);
            }
            lbl_sum_gpu_->set_text(buf);
        } else {
            const DrmGpuInfo* drm_live = nullptr;
            for (const auto& g : live_.drm_gpus) {
                if (g.power_w >= 0.0 || g.busy_pct >= 0.0) {
                    drm_live = &g;
                    break;
                }
            }
            if (drm_live && drm_live->power_w >= 0.0) {
                if (drm_live->busy_pct >= 0.0) {
                    std::snprintf(buf, sizeof(buf), "GPU: %.0f%% · %.1f W", drm_live->busy_pct, drm_live->power_w);
                } else {
                    std::snprintf(buf, sizeof(buf), "GPU: %.1f W", drm_live->power_w);
                }
                lbl_sum_gpu_->set_text(buf);
            } else if (drm_live && drm_live->busy_pct >= 0.0) {
                std::snprintf(buf, sizeof(buf), "GPU: %.0f%%", drm_live->busy_pct);
                lbl_sum_gpu_->set_text(buf);
            } else {
                lbl_sum_gpu_->set_text(std::string("GPU: ") + i18n_->t("Suspended"));
            }
        }
    }

    std::snprintf(buf, sizeof(buf), "%s: %zu (%d %s)",
                  i18n_->t("Procs"), live_.processes.size(), live_.total_threads, i18n_->t("threads"));
    lbl_sum_procs_->set_text(buf);

    lbl_sum_disk_->set_text(std::string("Disk: ") + SysMonitor::format_rate(live_.total_disk_read_bps + live_.total_disk_write_bps));
    lbl_sum_net_->set_text(std::string("Net: ↓") + SysMonitor::format_rate(live_.total_net_rx_bps) +
                           " ↑" + SysMonitor::format_rate(live_.total_net_tx_bps));

    if (active_tab_ == "apps" && !paused_) {
        rebuild_apps_list();
        update_selected_app_bar();
    } else if (active_tab_ == "procs" && !paused_) {
        rebuild_process_list();
        update_selected_bar();
    } else if (active_tab_ == "perf") {
        refresh_performance();
    }
}

void MonitorView::refresh_from_state() {
    if (active_tab_ == "perf") refresh_performance();
    if (active_tab_ == "hw" && hw_scanned_) ensure_hardware_scanned(true);
}

void MonitorView::redraw_charts() {
    if (chart_cpu_) chart_cpu_->queue_redraw();
    if (chart_mem_) chart_mem_->queue_redraw();
    if (chart_gpu_) chart_gpu_->queue_redraw();
    if (chart_net_) chart_net_->queue_redraw();
    if (chart_disk_) chart_disk_->queue_redraw();
}

void MonitorView::rebuild_apps_list(bool force_reorder) {
    std::vector<ProcessInfo> rows;
    rows.reserve(live_.opened_apps.size());
    int sel_pid = -1;
    for (const auto& a : live_.opened_apps) {
        if (!app_filter_text_.empty()) {
            std::string pid_s = std::to_string(a.main_pid);
            if (to_lower_str(a.app_name).find(app_filter_text_) == std::string::npos &&
                to_lower_str(a.exec_name).find(app_filter_text_) == std::string::npos &&
                to_lower_str(a.user).find(app_filter_text_) == std::string::npos &&
                pid_s.find(app_filter_text_) == std::string::npos) {
                continue;
            }
        }
        ProcessInfo p;
        p.pid = a.main_pid;
        p.ppid = static_cast<int>(a.pids.size()); // Process count in apps_mode
        p.user = a.user;
        p.name = a.app_name;
        p.icon = a.icon;
        p.cpu_pct = a.cpu_pct;
        p.rss_kib = a.rss_kib;
        p.threads = a.threads;
        if (a.app_name == selected_app_name_) sel_pid = a.main_pid;
        rows.push_back(std::move(p));
    }

    if (!force_reorder && app_table_->is_pointer_over()) {
        app_table_->update_in_place(rows, live_.mem_total_kib, sel_pid);
        return;
    }

    std::sort(rows.begin(), rows.end(), [this](const ProcessInfo& a, const ProcessInfo& b) {
        bool less = false;
        switch (app_sort_col_) {
            case 0: less = to_lower_str(a.name) < to_lower_str(b.name); break;
            case 1: less = a.pid < b.pid; break;
            case 2: less = a.user < b.user; break;
            case 3: less = a.ppid < b.ppid; break;
            case 4: less = a.cpu_pct < b.cpu_pct; break;
            case 5: less = a.rss_kib < b.rss_kib; break;
            case 6: less = a.threads < b.threads; break;
            default: less = a.cpu_pct < b.cpu_pct; break;
        }
        if (app_sort_desc_) {
            if (less) return false;
            bool eq = false;
            switch (app_sort_col_) {
                case 0: eq = to_lower_str(a.name) == to_lower_str(b.name); break;
                case 1: eq = a.pid == b.pid; break;
                case 2: eq = a.user == b.user; break;
                case 3: eq = a.ppid == b.ppid; break;
                case 4: eq = a.cpu_pct == b.cpu_pct; break;
                case 5: eq = a.rss_kib == b.rss_kib; break;
                case 6: eq = a.threads == b.threads; break;
                default: break;
            }
            return eq ? (a.pid < b.pid) : true;
        }
        return less;
    });

    app_table_->set_data(std::move(rows), live_.mem_total_kib, app_sort_col_, app_sort_desc_, sel_pid);
}

void MonitorView::update_selected_app_bar() {
    const OpenedAppInfo* found = nullptr;
    for (const auto& a : live_.opened_apps) {
        if (a.app_name == selected_app_name_) {
            found = &a;
            break;
        }
    }
    btn_end_app_->set_enabled(found != nullptr && found->main_pid > 1);
    btn_kill_app_->set_enabled(found != nullptr && !found->pids.empty());
    if (!found) {
        lbl_sel_app_->set_text(i18n_->t("Select an opened app to inspect or close"));
        return;
    }
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "%s (%s) · Main PID %d · Nice %d · %zu procs · %d thr · CPU %.1f%% · RAM %s",
                  found->app_name.c_str(), found->exec_name.c_str(), found->main_pid,
                  found->nice, found->pids.size(), found->threads, found->cpu_pct,
                  SysMonitor::format_bytes(found->rss_kib * 1024ULL).c_str());
    lbl_sel_app_->set_text(buf);
}

void MonitorView::kill_selected_app(int sig) {
    const OpenedAppInfo* found = nullptr;
    for (const auto& a : live_.opened_apps) {
        if (a.app_name == selected_app_name_) {
            found = &a;
            break;
        }
    }
    if (!found) return;
    std::string err;
    bool ok = (sig == SIGKILL)
                  ? SysMonitor::signal_app(found->pids, SIGKILL, err)
                  : SysMonitor::signal_process(found->main_pid, sig, err);
    if (ok) {
        if (act_.show_toast) {
            act_.show_toast("Closed " + found->app_name, false);
        }
        tick();
    } else if (act_.show_toast) {
        act_.show_toast("Failed: " + err, true);
    }
}

void MonitorView::build_process_tree(const std::vector<ProcessInfo>& procs,
                                     const std::string& filter_lower,
                                     int sort_col, bool sort_desc,
                                     const std::unordered_set<int>& collapsed_pids,
                                     std::vector<ProcessInfo>& out_rows,
                                     std::vector<ProcessTreeMeta>& out_meta) {
    out_rows.clear();
    out_meta.clear();
    const size_t n = procs.size();
    if (n == 0) return;

    std::unordered_map<int, size_t> pid_to_idx;
    pid_to_idx.reserve(n);
    for (size_t i = 0; i < n; ++i) pid_to_idx[procs[i].pid] = i;

    std::vector<bool> direct_match(n, true);
    std::vector<bool> keep(n, true);
    if (!filter_lower.empty()) {
        std::fill(direct_match.begin(), direct_match.end(), false);
        std::fill(keep.begin(), keep.end(), false);
        for (size_t i = 0; i < n; ++i) {
            const auto& p = procs[i];
            std::string pid_s = std::to_string(p.pid);
            if (to_lower_str(p.name).find(filter_lower) != std::string::npos ||
                to_lower_str(p.user).find(filter_lower) != std::string::npos ||
                to_lower_str(p.cmdline).find(filter_lower) != std::string::npos ||
                pid_s.find(filter_lower) != std::string::npos) {
                direct_match[i] = true;
                size_t cur = i;
                for (int depth = 0; depth < 64; ++depth) {
                    if (keep[cur]) break;
                    keep[cur] = true;
                    int pp = procs[cur].ppid;
                    if (pp <= 0 || pp == procs[cur].pid) break;
                    auto pit = pid_to_idx.find(pp);
                    if (pit == pid_to_idx.end()) break;
                    cur = pit->second;
                }
            }
        }
    }

    std::vector<std::vector<size_t>> children(n);
    std::vector<size_t> roots;
    for (size_t i = 0; i < n; ++i) {
        if (!keep[i]) continue;
        int pp = procs[i].ppid;
        auto pit = (pp > 0 && pp != procs[i].pid) ? pid_to_idx.find(pp) : pid_to_idx.end();
        if (pit != pid_to_idx.end() && keep[pit->second]) {
            children[pit->second].push_back(i);
        } else {
            roots.push_back(i);
        }
    }

    // Break any synthetic ppid cycles so every kept node is reachable from roots
    std::vector<uint8_t> vis_reach(n, 0);
    std::function<void(size_t)> mark_reach = [&](size_t u) {
        if (vis_reach[u]) return;
        vis_reach[u] = 1;
        for (size_t c : children[u]) mark_reach(c);
    };
    for (size_t r : roots) mark_reach(r);
    for (size_t i = 0; i < n; ++i) {
        if (keep[i] && !vis_reach[i]) {
            roots.push_back(i);
            mark_reach(i);
        }
    }

    // Aggregate subtree metrics so heavy trees bubble to the top when sorting by CPU / Memory / Threads
    std::vector<double> sub_cpu(n, 0.0);
    std::vector<uint64_t> sub_rss(n, 0);
    std::vector<int> sub_thr(n, 0);
    std::vector<int> desc_cnt(n, 0);
    std::vector<uint8_t> vis_agg(n, 0);
    std::function<void(size_t)> calc_agg = [&](size_t u) {
        if (vis_agg[u]) return;
        vis_agg[u] = 1;
        sub_cpu[u] = procs[u].cpu_pct;
        sub_rss[u] = procs[u].rss_kib;
        sub_thr[u] = procs[u].threads;
        desc_cnt[u] = 0;
        for (size_t c : children[u]) {
            if (vis_agg[c]) continue;
            calc_agg(c);
            sub_cpu[u] += sub_cpu[c];
            sub_rss[u] += sub_rss[c];
            sub_thr[u] += sub_thr[c];
            desc_cnt[u] += 1 + desc_cnt[c];
        }
    };
    for (size_t r : roots) calc_agg(r);

    auto cmp_idx = [&](size_t ia, size_t ib) -> bool {
        const auto& a = procs[ia];
        const auto& b = procs[ib];
        auto cmp_vals = [&](auto va, auto vb) -> int {
            if (va < vb) return -1;
            if (vb < va) return 1;
            return 0;
        };
        int c = 0;
        switch (sort_col) {
            case 0: c = cmp_vals(to_lower_str(a.name), to_lower_str(b.name)); break;
            case 1: c = cmp_vals(a.pid, b.pid); break;
            case 2: c = cmp_vals(a.user, b.user); break;
            case 3: c = cmp_vals(a.state, b.state); break;
            case 4: c = cmp_vals(sub_cpu[ia], sub_cpu[ib]); break;
            case 5: c = cmp_vals(sub_rss[ia], sub_rss[ib]); break;
            case 6: c = cmp_vals(sub_thr[ia], sub_thr[ib]); break;
            default: c = cmp_vals(sub_cpu[ia], sub_cpu[ib]); break;
        }
        if (c != 0) return sort_desc ? (c > 0) : (c < 0);
        return a.pid < b.pid;
    };

    std::sort(roots.begin(), roots.end(), cmp_idx);
    for (auto& ch : children) {
        if (ch.size() > 1) std::sort(ch.begin(), ch.end(), cmp_idx);
    }

    out_rows.reserve(n);
    out_meta.reserve(n);
    std::vector<uint8_t> vis_emit(n, 0);
    std::function<void(size_t, int, uint64_t, bool)> emit = [&](size_t u, int depth, uint64_t mask, bool is_last) {
        if (vis_emit[u]) return;
        vis_emit[u] = 1;

        std::vector<size_t> valid_ch;
        valid_ch.reserve(children[u].size());
        for (size_t c : children[u]) {
            if (!vis_emit[c]) valid_ch.push_back(c);
        }

        ProcessTreeMeta meta;
        meta.depth = depth;
        meta.guide_mask = mask;
        meta.is_last = is_last;
        meta.has_children = !valid_ch.empty();
        meta.collapsed = meta.has_children && filter_lower.empty() && collapsed_pids.count(procs[u].pid) > 0;
        meta.filter_context = !filter_lower.empty() && !direct_match[u];
        meta.descendant_count = desc_cnt[u];

        out_rows.push_back(procs[u]);
        out_meta.push_back(meta);

        if (meta.collapsed) return;
        uint64_t child_mask = mask;
        if (depth >= 1 && !is_last && (depth - 1) < 64) {
            child_mask |= (1ULL << (depth - 1));
        }
        for (size_t k = 0; k < valid_ch.size(); ++k) {
            emit(valid_ch[k], depth + 1, child_mask, (k + 1 == valid_ch.size()));
        }
    };

    for (size_t k = 0; k < roots.size(); ++k) {
        emit(roots[k], 0, 0ULL, (k + 1 == roots.size()));
    }
}

void MonitorView::rebuild_process_list(bool force_reorder) {
    if (!force_reorder && proc_table_->is_pointer_over()) {
        proc_table_->update_in_place(live_.processes, live_.mem_total_kib, selected_pid_);
        return;
    }

    if (tree_mode_) {
        std::vector<ProcessInfo> tree_rows;
        std::vector<ProcessTreeMeta> tree_meta;
        build_process_tree(live_.processes, filter_text_, sort_col_, sort_desc_, collapsed_pids_,
                           tree_rows, tree_meta);
        proc_table_->set_data(std::move(tree_rows), live_.mem_total_kib, sort_col_, sort_desc_,
                              selected_pid_, std::move(tree_meta));
        return;
    }

    std::vector<ProcessInfo> filtered;
    filtered.reserve(live_.processes.size());
    for (const auto& p : live_.processes) {
        if (!filter_text_.empty()) {
            std::string pid_s = std::to_string(p.pid);
            if (to_lower_str(p.name).find(filter_text_) == std::string::npos &&
                to_lower_str(p.user).find(filter_text_) == std::string::npos &&
                to_lower_str(p.cmdline).find(filter_text_) == std::string::npos &&
                pid_s.find(filter_text_) == std::string::npos) {
                continue;
            }
        }
        filtered.push_back(p);
    }

    std::sort(filtered.begin(), filtered.end(), [this](const ProcessInfo& a, const ProcessInfo& b) {
        bool less = false;
        switch (sort_col_) {
            case 0: less = to_lower_str(a.name) < to_lower_str(b.name); break;
            case 1: less = a.pid < b.pid; break;
            case 2: less = a.user < b.user; break;
            case 3: less = a.state < b.state; break;
            case 4: less = a.cpu_pct < b.cpu_pct; break;
            case 5: less = a.rss_kib < b.rss_kib; break;
            case 6: less = a.threads < b.threads; break;
            default: less = a.cpu_pct < b.cpu_pct; break;
        }
        if (sort_desc_) {
            if (less) return false;
            // tie-break
            return a.pid < b.pid && [&]() {
                switch (sort_col_) {
                    case 0: return to_lower_str(a.name) == to_lower_str(b.name);
                    case 1: return a.pid == b.pid;
                    case 2: return a.user == b.user;
                    case 3: return a.state == b.state;
                    case 4: return a.cpu_pct == b.cpu_pct;
                    case 5: return a.rss_kib == b.rss_kib;
                    case 6: return a.threads == b.threads;
                    default: return false;
                }
            }() ? false : true;
        }
        return less;
    });

    proc_table_->set_data(std::move(filtered), live_.mem_total_kib, sort_col_, sort_desc_, selected_pid_);
}

void MonitorView::update_selected_bar() {
    const ProcessInfo* found = nullptr;
    for (const auto& p : live_.processes) {
        if (p.pid == selected_pid_) {
            found = &p;
            break;
        }
    }
    btn_end_proc_->set_enabled(found != nullptr && found->pid > 1);
    btn_kill_proc_->set_enabled(found != nullptr && found->pid > 1);
    if (!found) {
        lbl_sel_proc_->set_text(i18n_->t("Select a process to inspect or terminate"));
        return;
    }
    std::string parent_str = "PPID " + std::to_string(found->ppid);
    for (const auto& p : live_.processes) {
        if (p.pid == found->ppid) {
            parent_str = p.name + " #" + std::to_string(p.pid);
            break;
        }
    }
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "PID %d (%s) · %s · %c · Nice %d · %d thr · Mem %s · VSZ %s · %s",
                  found->pid, parent_str.c_str(), found->user.c_str(), found->state, found->nice,
                  found->threads,
                  SysMonitor::format_bytes(found->rss_kib * 1024ULL).c_str(),
                  SysMonitor::format_bytes(found->vsz_kib * 1024ULL).c_str(),
                  found->cmdline.c_str());
    lbl_sel_proc_->set_text(buf);
}

void MonitorView::kill_selected(int sig) {
    if (selected_pid_ <= 1) return;
    std::string err;
    if (SysMonitor::signal_process(selected_pid_, sig, err)) {
        if (act_.show_toast) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "Sent signal %d to PID %d", sig, selected_pid_);
            act_.show_toast(buf, false);
        }
        tick();
    } else {
        if (act_.show_toast) {
            act_.show_toast("Failed: " + err, true);
        }
    }
}

void MonitorView::refresh_performance() {
    const ThemePalette* pal = theme_->palette_ptr();
    char buf[128];

    // CPU
    std::snprintf(buf, sizeof(buf), "%.0f%%", live_.cpu_pct);
    ring_cpu_->set_value(live_.cpu_pct / 100.0, buf);
    std::snprintf(buf, sizeof(buf), "%.1f%% · %d MHz", live_.cpu_pct, live_.cpu_avg_mhz);
    lbl_cpu_val_->set_text(buf);
    std::snprintf(buf, sizeof(buf), "Load %.2f %.2f %.2f · %llu ctxt/s",
                  live_.load_1m, live_.load_5m, live_.load_15m,
                  static_cast<unsigned long long>(live_.ctxt_per_sec));
    lbl_cpu_sub_->set_text(buf);
    chart_cpu_->update(hist_cpu_);
    core_bars_->set_cores(live_.cores);

    // Memory
    double mem_pct = (live_.mem_total_kib > 0)
                         ? (100.0 * static_cast<double>(live_.mem_used_kib) / static_cast<double>(live_.mem_total_kib))
                         : 0.0;
    std::snprintf(buf, sizeof(buf), "%.0f%%", mem_pct);
    ring_mem_->set_value(mem_pct / 100.0, buf);
    lbl_mem_val_->set_text(SysMonitor::format_bytes(live_.mem_used_kib * 1024ULL) + " / " +
                           SysMonitor::format_bytes(live_.mem_total_kib * 1024ULL));
    lbl_mem_sub_->set_text(std::string(i18n_->t("Available")) + ": " +
                           SysMonitor::format_bytes(live_.mem_avail_kib * 1024ULL));
    chart_mem_->update(hist_mem_);
    std::snprintf(buf, sizeof(buf), "Cache %s · Buf %s · Swap %s / %s",
                  SysMonitor::format_bytes(live_.mem_cached_kib * 1024ULL).c_str(),
                  SysMonitor::format_bytes(live_.mem_buffers_kib * 1024ULL).c_str(),
                  SysMonitor::format_bytes(live_.swap_used_kib * 1024ULL).c_str(),
                  SysMonitor::format_bytes(live_.swap_total_kib * 1024ULL).c_str());
    lbl_mem_detail_->set_text(buf);

    // GPU — strictly read real-time power from kernel (NVML ioctl / DRM hwmon sysfs), never software target records
    if (state_) sw_gpu_poll_->set_active(state_->prefs["gpu_poll"].as_bool(false), false);
    const DrmGpuInfo* active_drm = nullptr;
    for (const auto& g : live_.drm_gpus) {
        if (g.busy_pct >= 0.0 || g.power_w >= 0.0 || g.temp_c >= 0.0) {
            active_drm = &g;
            break;
        }
    }
    if (!active_drm && !live_.drm_gpus.empty()) active_drm = &live_.drm_gpus[0];

    if (live_.nv_gpu.active) {
        double u = std::max(0.0, live_.nv_gpu.util_pct);
        std::snprintf(buf, sizeof(buf), live_.nv_gpu.util_pct >= 0.0 ? "%.0f%%" : "ON", u);
        ring_gpu_->set_value(u / 100.0, buf);

        std::string val_line;
        if (live_.nv_gpu.util_pct >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%.0f%%", live_.nv_gpu.util_pct);
            val_line += buf;
        }
        if (live_.nv_gpu.temp_c >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%s%.0f°C", val_line.empty() ? "" : " · ", live_.nv_gpu.temp_c);
            val_line += buf;
        }
        if (live_.nv_gpu.power_draw_w >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%s%.1f W", val_line.empty() ? "" : " · ", live_.nv_gpu.power_draw_w);
            val_line += buf;
        } else {
            val_line += (val_line.empty() ? "— W" : " · — W");
        }
        lbl_gpu_val_->set_text(val_line);

        std::string sub_line = !live_.nv_gpu.name.empty()
                                   ? live_.nv_gpu.name
                                   : (state_ && !state_->gpu_live.name.empty() ? state_->gpu_live.name : "NVIDIA GPU");
        if (live_.nv_gpu.power_cap_w > 0.0) {
            std::snprintf(buf, sizeof(buf), i18n_->zh ? " · 内核上限 %.0f W" : " · HW Cap %.0f W", live_.nv_gpu.power_cap_w);
            sub_line += buf;
        }
        lbl_gpu_sub_->set_text(sub_line);

        std::string det;
        if (live_.nv_gpu.mem_used_mib >= 0.0 && live_.nv_gpu.mem_total_mib > 0.0) {
            std::snprintf(buf, sizeof(buf), "VRAM %.0f / %.0f MiB", live_.nv_gpu.mem_used_mib, live_.nv_gpu.mem_total_mib);
            det += buf;
        }
        if (live_.nv_gpu.sm_clock_mhz >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%sSM %.0f MHz", det.empty() ? "" : " · ", live_.nv_gpu.sm_clock_mhz);
            det += buf;
        }
        if (live_.nv_gpu.mem_clock_mhz >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%sMem %.0f MHz", det.empty() ? "" : " · ", live_.nv_gpu.mem_clock_mhz);
            det += buf;
        }
        lbl_gpu_detail_->set_text(det.empty() ? "—" : det);
    } else if (state_ && state_->gpu_live.available &&
               (state_->gpu_live.util || state_->gpu_live.power_draw_w || state_->gpu_live.temp_c)) {
        double u = state_->gpu_live.util.value_or(0.0);
        std::snprintf(buf, sizeof(buf), "%.0f%%", u);
        ring_gpu_->set_value(u / 100.0, buf);
        std::string val_line;
        std::snprintf(buf, sizeof(buf), "%.0f%%", u);
        val_line += buf;
        if (state_->gpu_live.temp_c) {
            std::snprintf(buf, sizeof(buf), " · %.0f°C", *state_->gpu_live.temp_c);
            val_line += buf;
        }
        if (state_->gpu_live.power_draw_w) {
            std::snprintf(buf, sizeof(buf), " · %.1f W", *state_->gpu_live.power_draw_w);
            val_line += buf;
        } else {
            val_line += " · — W";
        }
        lbl_gpu_val_->set_text(val_line);
        lbl_gpu_sub_->set_text(state_->gpu_live.name);
        if (state_->gpu_live.mem_used_mib && state_->gpu_live.mem_total_mib) {
            std::snprintf(buf, sizeof(buf), "VRAM %.0f / %.0f MiB · SM %.0f MHz",
                          *state_->gpu_live.mem_used_mib, *state_->gpu_live.mem_total_mib,
                          state_->gpu_live.sm_clock_mhz.value_or(0.0));
            lbl_gpu_detail_->set_text(buf);
        } else {
            lbl_gpu_detail_->set_text("—");
        }
    } else if (active_drm) {
        const auto& g = *active_drm;
        double u = std::max(0.0, g.busy_pct);
        std::snprintf(buf, sizeof(buf), g.busy_pct >= 0.0 ? "%.0f%%" : "—", u);
        ring_gpu_->set_value(u / 100.0, buf);

        std::string val_line;
        if (g.busy_pct >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%.0f%%", g.busy_pct);
            val_line += buf;
        }
        if (g.temp_c >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%s%.0f°C", val_line.empty() ? "" : " · ", g.temp_c);
            val_line += buf;
        }
        if (g.power_w >= 0.0) {
            std::snprintf(buf, sizeof(buf), "%s%.1f W", val_line.empty() ? "" : " · ", g.power_w);
            val_line += buf;
        }
        lbl_gpu_val_->set_text(val_line.empty() ? (g.vendor + " (" + g.driver + ")") : val_line);
        std::snprintf(buf, sizeof(buf), "%s (%s) · %s · %s",
                      g.vendor.c_str(), g.driver.c_str(), g.card.c_str(), g.slot.c_str());
        lbl_gpu_sub_->set_text(buf);
        if (g.vram_total_bytes > 0) {
            lbl_gpu_detail_->set_text("VRAM " + SysMonitor::format_bytes(g.vram_used_bytes) +
                                      " / " + SysMonitor::format_bytes(g.vram_total_bytes));
        } else {
            lbl_gpu_detail_->set_text("—");
        }
    } else {
        ring_gpu_->set_value(0.0, "—");
        lbl_gpu_val_->set_text("—");
        lbl_gpu_sub_->set_text(i18n_->t("Sleeping / No active GPU telemetry"));
        lbl_gpu_detail_->set_text("—");
    }
    chart_gpu_->update(hist_gpu_);

    // Network
    lbl_net_val_->set_text("↓ " + SysMonitor::format_rate(live_.total_net_rx_bps) +
                           "  ↑ " + SysMonitor::format_rate(live_.total_net_tx_bps));
    chart_net_->update(hist_net_);
    net_list_box_->clear_children();
    for (const auto& ni : live_.net_ifaces) {
        std::string right = ni.state + " · ↓" + SysMonitor::format_rate(ni.rx_bps) +
                            " ↑" + SysMonitor::format_rate(ni.tx_bps);
        if (ni.speed_mbps > 0) right += " (" + std::to_string(ni.speed_mbps) + " Mbps)";
        add_detail_row(net_list_box_, pal, ni.name + (ni.driver.empty() ? "" : " [" + ni.driver + "]"), right);
    }

    // Disks & Mounts
    lbl_disk_val_->set_text("R " + SysMonitor::format_rate(live_.total_disk_read_bps) +
                            "  W " + SysMonitor::format_rate(live_.total_disk_write_bps));
    chart_disk_->update(hist_disk_);
    disk_list_box_->clear_children();
    for (const auto& d : live_.disks) {
        std::string lbl = d.name + " (" + d.kind + ", " + SysMonitor::format_bytes(d.size_bytes) + ")";
        if (!d.model.empty()) lbl = d.model + " [" + d.name + "]";
        std::string right = "R " + SysMonitor::format_rate(d.read_bps) + " · W " + SysMonitor::format_rate(d.write_bps);
        add_detail_row(disk_list_box_, pal, lbl, right);
    }
    mount_list_box_->clear_children();
    for (const auto& m : live_.mounts) {
        std::snprintf(buf, sizeof(buf), "%s / %s (%.0f%%)",
                      SysMonitor::format_bytes(m.used_bytes).c_str(),
                      SysMonitor::format_bytes(m.total_bytes).c_str(),
                      m.used_pct);
        add_detail_row(mount_list_box_, pal, m.mountpoint + " (" + m.fstype + ")", buf);
    }
}

void MonitorView::ensure_hardware_scanned(bool force) {
    if (hw_scanned_ && !force) return;
    hw_ = sysmon_.scan_hardware();
    hw_scanned_ = true;

    const ThemePalette* pal = theme_->palette_ptr();
    char buf[256];

    // System & BIOS
    hw_sys_box_->clear_children();
    add_detail_row(hw_sys_box_, pal, i18n_->t("Hostname"), hw_.system.hostname);
    add_detail_row(hw_sys_box_, pal, "OS", hw_.system.os_name);
    add_detail_row(hw_sys_box_, pal, i18n_->t("Kernel"), hw_.system.kernel + " (" + hw_.system.arch + ")");
    add_detail_row(hw_sys_box_, pal, i18n_->t("Vendor / Product"), hw_.system.sys_vendor + " " + hw_.system.product_name);
    add_detail_row(hw_sys_box_, pal, i18n_->t("Motherboard"), hw_.system.board_name);
    add_detail_row(hw_sys_box_, pal, "BIOS", hw_.system.bios_version + " (" + hw_.system.bios_date + ")");
    add_detail_row(hw_sys_box_, pal, i18n_->t("Uptime"), SysMonitor::format_uptime(live_.uptime_sec));

    // CPU & Power Limits
    hw_cpu_box_->clear_children();
    add_detail_row(hw_cpu_box_, pal, i18n_->t("Model"), hw_.cpu.model);
    std::snprintf(buf, sizeof(buf), "%d Cores / %d Threads", hw_.cpu.physical_cores, hw_.cpu.logical_threads);
    add_detail_row(hw_cpu_box_, pal, i18n_->t("Topology"), buf);
    add_detail_row(hw_cpu_box_, pal, i18n_->t("Caches"), hw_.cpu.caches);
    add_detail_row(hw_cpu_box_, pal, i18n_->t("ISA Features"), hw_.cpu.features);
    if (state_ && !state_->cpu_live.empty()) {
        const auto& p0 = state_->cpu_live[0];
        add_detail_row(hw_cpu_box_, pal, i18n_->t("Governor"), p0.governor + (p0.epp.empty() ? "" : " · EPP " + p0.epp));
        std::snprintf(buf, sizeof(buf), "%d – %d MHz (Boost: %s)", p0.min_mhz, p0.max_mhz, p0.boost ? "ON" : "OFF");
        add_detail_row(hw_cpu_box_, pal, i18n_->t("Freq Bounds"), buf);
    }
    if (state_ && state_->smu_live.enabled) {
        std::string summary;
        for (size_t i = 0; i < CpuPower::fields.size(); ++i) {
            if (auto mw = state_->smu_last[CpuPower::fields[i]].opt_int()) {
                static constexpr const char* labels[] = {"STAPM", "Slow", "Fast"};
                std::snprintf(buf, sizeof(buf), "%s%s %.1fW", summary.empty() ? "" : " · ", labels[i], *mw / 1000.0);
                summary += buf;
            }
        }
        if (auto temp = state_->smu_last["tctlTemp"].opt_int()) {
            if (!summary.empty()) summary += " · ";
            summary += "Tctl " + std::to_string(*temp) + "°C";
        }
        if (!summary.empty()) add_detail_row(hw_cpu_box_, pal, "AMD SMU", summary);
    }

    // CCD0 & CCD1 Status & Kernel PBO (from sysfs + ryzen_smu_drv)
    hw_ccd_box_->clear_children();
    if (hw_.ryzen_smu.loaded) {
        std::snprintf(buf, sizeof(buf), "%s (ID %s) · drv %s · MP1 %s",
                      hw_.ryzen_smu.codename.c_str(), hw_.ryzen_smu.codename_id.c_str(),
                      hw_.ryzen_smu.drv_version.c_str(), hw_.ryzen_smu.mp1_if_version.c_str());
        add_detail_row(hw_ccd_box_, pal, i18n_->t("Kernel ryzen_smu_drv"), buf);
    } else {
        add_detail_row(hw_ccd_box_, pal, i18n_->t("Kernel ryzen_smu_drv"), i18n_->t("Not loaded"));
    }

    const bool has_kernel_pbo = state_ && state_->pbo_hw.is_obj() && !state_->pbo_hw.as_obj().empty();
    if (has_kernel_pbo) {
        std::string fmax_s = state_->pbo_hw["fmax_mhz"].is_num()
            ? (std::to_string(state_->pbo_hw["fmax_mhz"].as_int()) + " MHz") : "—";
        std::string scal_s = state_->pbo_hw["scalar"].is_num()
            ? (std::to_string(state_->pbo_hw["scalar"].as_int()) + "x") : "—";
        add_detail_row(hw_ccd_box_, pal, i18n_->t("Kernel PBO FMax / Scalar"), fmax_s + " · " + scal_s);
    } else {
        add_detail_row(hw_ccd_box_, pal, i18n_->t("Kernel PBO Mailbox"),
                       i18n_->t("Root-only — click Read Kernel PBO (Root)"));
    }

    for (const auto& ccd : hw_.ccds) {
        double sum_load = 0.0;
        long sum_mhz = 0;
        int peak_mhz = 0;
        int cnt = 0;
        for (int tid : ccd.cpu_threads) {
            if (tid >= 0 && tid < static_cast<int>(live_.cores.size())) {
                sum_load += live_.cores[tid].pct;
                int m = live_.cores[tid].mhz;
                if (m > 0) {
                    sum_mhz += m;
                    if (m > peak_mhz) peak_mhz = m;
                }
                ++cnt;
            }
        }
        double avg_load = (cnt > 0) ? (sum_load / cnt) : 0.0;
        int avg_mhz = (cnt > 0) ? static_cast<int>(sum_mhz / cnt) : 0;

        std::string ccd_lbl = "CCD" + std::to_string(ccd.ccd_id);
        std::snprintf(buf, sizeof(buf), "%d cores / %d thr%s%s",
                      ccd.core_count, ccd.thread_count,
                      ccd.l3_cache.empty() ? "" : " · L3 ",
                      ccd.l3_cache.c_str());
        add_detail_row(hw_ccd_box_, pal, ccd_lbl + " " + i18n_->t("Topology"), buf);

        std::snprintf(buf, sizeof(buf), "Load %.1f%% · Avg %d MHz · Peak %d MHz · %s (%d–%d MHz)",
                      avg_load, avg_mhz, peak_mhz,
                      ccd.governor.empty() ? "—" : ccd.governor.c_str(),
                      ccd.min_mhz, ccd.max_mhz);
        add_detail_row(hw_ccd_box_, pal, ccd_lbl + " " + i18n_->t("Live"), buf);

        if (has_kernel_pbo) {
            bool co_ok = state_->pbo_hw["co_readable"].as_bool(false);
            if (!co_ok) {
                add_detail_row(hw_ccd_box_, pal, ccd_lbl + " " + i18n_->t("Kernel CO"),
                               "Write-only on this BIOS");
            } else {
                const auto& co_arr = state_->pbo_hw["per_core_co"].as_arr();
                std::string co_str;
                for (int cidx : ccd.core_indices) {
                    if (!co_str.empty()) co_str += "  ";
                    co_str += "C" + std::to_string(cidx) + ":";
                    if (cidx >= 0 && cidx < static_cast<int>(co_arr.size()) && co_arr[cidx].is_num()) {
                        co_str += std::to_string(co_arr[cidx].as_int());
                    } else {
                        co_str += "—";
                    }
                }
                add_detail_row(hw_ccd_box_, pal, ccd_lbl + " " + i18n_->t("Kernel CO"), co_str);
            }
        }
    }

    // Graphics & Display
    hw_gpu_box_->clear_children();
    for (const auto& g : live_.drm_gpus) {
        std::string vstr = g.vendor + " [" + g.device_id + "] · " + g.driver;
        if (g.vram_total_bytes > 0) vstr += " · VRAM " + SysMonitor::format_bytes(g.vram_total_bytes);
        if (g.temp_c >= 0.0) {
            std::snprintf(buf, sizeof(buf), " · %.0f°C", g.temp_c);
            vstr += buf;
        }
        if (g.power_w >= 0.0) {
            std::snprintf(buf, sizeof(buf), " · %.1f W", g.power_w);
            vstr += buf;
        }
        add_detail_row(hw_gpu_box_, pal, g.card + " (" + g.slot + ")", vstr);
    }
    if (state_) {
        const auto& nv = state_->telemetry["nvidia_runtime"];
        std::string nv_rt = nv.is_str() ? nv.as_str() : (nv.is_obj() ? nv["status"].as_str() : "");
        if (!nv_rt.empty()) {
            add_detail_row(hw_gpu_box_, pal, "NVIDIA Runtime", nv_rt);
        }
        if (live_.nv_gpu.active || state_->gpu_live.available) {
            std::string gname = !live_.nv_gpu.name.empty() ? live_.nv_gpu.name : state_->gpu_live.name;
            double draw_w = live_.nv_gpu.active && live_.nv_gpu.power_draw_w >= 0.0
                                ? live_.nv_gpu.power_draw_w
                                : state_->gpu_live.power_draw_w.value_or(-1.0);
            double cap_w = live_.nv_gpu.active && live_.nv_gpu.power_cap_w > 0.0
                               ? live_.nv_gpu.power_cap_w
                               : state_->gpu_live.enforced_power_limit_w.value_or(-1.0);
            std::string pstr;
            if (draw_w >= 0.0) {
                std::snprintf(buf, sizeof(buf), "%.1f W", draw_w);
                pstr += buf;
            } else {
                pstr += i18n_->t("Suspended");
            }
            if (cap_w > 0.0) {
                std::snprintf(buf, sizeof(buf), " / HW %.0f W", cap_w);
                pstr += buf;
            }
            if (state_->gpu_live.available) {
                std::snprintf(buf, sizeof(buf), " (Range %d–%d W)",
                              state_->gpu_live.power_min_w, state_->gpu_live.power_max_w);
                pstr += buf;
            }
            add_detail_row(hw_gpu_box_, pal, gname.empty() ? "NVIDIA GPU" : gname, pstr);
        }
    }

    // Battery, Power & Cooling
    hw_power_box_->clear_children();
    if (state_) {
        for (const auto& b : state_->telemetry["batteries"].as_arr()) {
            std::string name = b["name"].as_str("BAT");
            std::string st = b["status"].as_str("—");
            double pct = b["capacity_pct"].as_num(0);
            double pw = b["power_w"].as_num(0);
            std::snprintf(buf, sizeof(buf), "%s · %.0f%% · %.1fW", st.c_str(), pct, pw);
            add_detail_row(hw_power_box_, pal, name, buf);
        }
        for (const auto& f : state_->telemetry["fans"].as_arr()) {
            std::string lbl = f["chip"].as_str() + " " + f["label"].as_str("Fan");
            std::snprintf(buf, sizeof(buf), "%lld RPM", static_cast<long long>(f["rpm"].as_int(0)));
            add_detail_row(hw_power_box_, pal, lbl, buf);
        }
        if (state_->cooler["connected"].as_bool(false)) {
            add_detail_row(hw_power_box_, pal, "Liquid Cooler",
                           state_->cooler["name"].as_str("Connected") + " · " +
                               state_->cooler["pump"].as_str("—"));
        }
    }

    // All Hardware Sensors (hwmon)
    hw_sensor_box_->clear_children();
    for (const auto& s : hw_.hwmon_readings) {
        add_detail_row(hw_sensor_box_, pal, s.chip + " · " + s.label, s.value_str);
    }

    // PCI Devices
    hw_pci_box_->clear_children();
    for (const auto& pd : hw_.pci_devices) {
        add_detail_row(hw_pci_box_, pal, pd.slot + " · " + pd.category,
                       pd.vendor_device + (pd.driver.empty() ? "" : " (" + pd.driver + ")"));
    }

    // USB Devices
    hw_usb_box_->clear_children();
    for (const auto& ud : hw_.usb_devices) {
        std::string left = ud.port + " · " + ud.id;
        std::string right = ud.product;
        if (!ud.speed_mbps.empty()) right += " (" + ud.speed_mbps + "M)";
        add_detail_row(hw_usb_box_, pal, left, right);
    }
}

} // namespace rc
