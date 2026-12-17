#include "full_view.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace rc {

static const char* MAC_ACCENTS[] = {
    "#0A84FF", "#BF5AF2", "#FF375F", "#FF9F0A", "#30D158", "#64D2FF"
};
static const char* RGB_SWATCHES[] = {
    "#FF3B30", "#FF9500", "#FFCC00", "#30D158", "#32D4FF", "#0A84FF", "#AF52DE", "#FF2D55", "#FFFFFF"
};

namespace {

class DiffBarBox : public Box {
public:
    explicit DiffBarBox(const ThemePalette* pal)
        : Box(pal, Orientation::Horizontal, 8.0, Insets(12.0, 6.0, 12.0, 6.0)) {
        set_cross_align(Align::Center);
    }

    void paint(cairo_t* cr, const Rect& dirty) override {
        cairo_set_source_rgba(cr, pal_->diff_bg.r, pal_->diff_bg.g, pal_->diff_bg.b, pal_->diff_bg.a);
        cairo_rectangle(cr, bounds_.x, bounds_.y, bounds_.w, bounds_.h);
        cairo_fill(cr);

        cairo_set_source_rgba(cr, pal_->divider.r, pal_->divider.g, pal_->divider.b, pal_->divider.a);
        cairo_rectangle(cr, bounds_.x, bounds_.y + bounds_.h - 1.0, bounds_.w, 1.0);
        cairo_fill(cr);

        Box::paint(cr, dirty);
    }
};

bool pbo_baseline_co(const AppState& st, int ncores, std::vector<int>& out) {
    out.assign(ncores, 0);
    if (!st.pbo_last.is_obj()) return false;
    const auto& arr = st.pbo_last["per_core_co"].as_arr();
    if (!arr.empty()) {
        bool any = false;
        for (int i = 0; i < ncores && i < static_cast<int>(arr.size()); ++i) {
            if (arr[i].is_num()) {
                out[i] = std::clamp(static_cast<int>(arr[i].as_int(0)), -50, 30);
                any = true;
            }
        }
        if (any) return true;
    }
    if (st.pbo_last["all_co"].is_num()) {
        int v = std::clamp(static_cast<int>(st.pbo_last["all_co"].as_int(0)), -50, 30);
        out.assign(ncores, v);
        return true;
    }
    return false;
}

} // namespace

FullView::FullView(AppState* state, I18n* i18n, ThemeEngine* theme, AppActions actions)
    : state_(state), i18n_(i18n), theme_(theme), act_(std::move(actions)) {
    build();
}

void FullView::sync_chip_group(ChipGroup& grp,
                               const std::vector<std::pair<std::string, std::string>>& opts,
                               const std::string& active_id,
                               std::function<void(const std::string&)> on_pick) {
    if (!grp.box) return;
    std::string sig;
    for (const auto& [id, lbl] : opts) {
        sig += id + ":" + lbl + "|";
    }
    if (sig != grp.last_sig) {
        grp.last_sig = sig;
        grp.box->clear_children();
        grp.items.clear();
        const ThemePalette* pal = theme_->palette_ptr();
        for (const auto& [id, lbl] : opts) {
            auto* b = grp.box->add<Button>(pal, lbl, ButtonVariant::Chip);
            std::string cid = id;
            b->set_on_click([this, cid, on_pick]() {
                if (syncing_) return;
                if (on_pick) on_pick(cid);
            });
            grp.items.emplace_back(id, b);
        }
    }
    for (auto& [id, b] : grp.items) {
        b->set_active(id == active_id);
    }
}

void FullView::build() {
    const ThemePalette* pal = theme_->palette_ptr();

    outer_owned_ = std::make_unique<Box>(pal, Orientation::Vertical, 0.0);
    outer_ = outer_owned_.get();

    // Contextual Pending Diff Banner only (0px when idle)
    diff_bar_ = outer_->add<DiffBarBox>(pal);
    diff_bar_->set_visible(false);
    lbl_diff_ = diff_bar_->add<Label>(pal, "", 11.5, false, true, false);
    lbl_diff_->set_flex_grow(1.0);
    lbl_diff_->set_ellipsize(true);
    btn_diff_disc_ = diff_bar_->add<Button>(pal, i18n_->t("Discard"), ButtonVariant::Default);
    btn_diff_disc_->set_on_click([this]() {
        if (act_.discard_tuning) act_.discard_tuning();
    });
    btn_diff_apply_ = diff_bar_->add<Button>(pal, i18n_->t("Apply Tuning (Root)"), ButtonVariant::Primary);
    btn_diff_apply_->set_on_click([this]() {
        if (!state_->pending_tuning_diffs().empty()) {
            if (act_.apply_tuning) act_.apply_tuning(true);
        } else if (!state_->tuning_error.empty() && act_.ensure_tuning) {
            act_.ensure_tuning();
        }
    });

    scroll_ = outer_->add<ScrollView>(pal);
    scroll_->set_flex_grow(1.0);

    auto body_owned = std::make_unique<Box>(pal, Orientation::Vertical, 10.0, Insets(12.0, 8.0, 12.0, 16.0));
    body_ = body_owned.get();
    scroll_->set_content(std::move(body_owned));

    // ==================== 1. HERO TELEMETRY BENTO DECK ====================
    sec_overview_ = body_->add<Box>(pal, Orientation::Vertical, 8.0);
    {
        auto* heroes = sec_overview_->add<ResponsiveGrid>(pal, 4, 200.0, 10.0, 10.0, true);

        auto add_bento_hero = [&](HeroTint tint, const char* title, RingGauge*& ring_out,
                                  Label*& num_out, Label*& sub_out, TimeChart*& spark_out,
                                  const char* unit, double min_floor, double step,
                                  std::function<void(Box*)> build_extra_hdr = nullptr) {
            auto* card = heroes->add<Card>(pal, i18n_->t(title), "", tint, false);
            card->set_hero_header_style(true);
            card->set_padding(Insets(11.0, 9.0, 11.0, 9.0));
            card->set_spacing(4.0);
            if (build_extra_hdr) build_extra_hdr(card->header_right());

            auto* top = card->body()->add<Box>(pal, Orientation::Horizontal, 8.0);
            top->set_cross_align(Align::Center);
            ring_out = top->add<RingGauge>(pal, 44);

            auto* meta = top->add<Box>(pal, Orientation::Vertical, 1.0);
            meta->set_flex_grow(1.0);
            meta->set_align_v(Align::Center);

            num_out = meta->add<Label>(pal, "—", 16.0, true, true, false);
            num_out->set_ellipsize(true);
            sub_out = meta->add<Label>(pal, "—", 11.0, false, false, true);
            sub_out->set_ellipsize(true);

            spark_out = card->body()->add<TimeChart>(pal, unit, min_floor, step, true);
        };

        add_bento_hero(HeroTint::Cpu, "CPU TEMP", ring_cpu_, lbl_cpu_hero_, lbl_cpu_sub_,
                       chart_cpu_temp_, "°C", 20.0, 20.0);
        add_bento_hero(HeroTint::Pwr, "CPU LOAD", ring_cpu_load_, lbl_cpu_load_hero_, lbl_mem_sub_,
                       chart_cpu_load_, "%", 0.0, 25.0);
        add_bento_hero(HeroTint::Gpu, "RTX GPU", ring_gpu_, lbl_gpu_hero_, lbl_gpu_sub_,
                       chart_gpu_util_, "%", 0.0, 25.0,
                       [this, pal](Box* hdr_r) {
                           sw_gpu_poll_ = hdr_r->add<SwitchToggle>(pal, false);
                           sw_gpu_poll_->set_tooltip(i18n_->t("Auto-Poll GPU"));
                           sw_gpu_poll_->set_on_toggle([this](bool on) {
                               if (syncing_) return;
                               if (act_.update_prefs) act_.update_prefs(Json(JsonObject{{"gpu_poll", on}}));
                           });
                           auto* btn_read_gpu = hdr_r->add<Button>(pal, "↻", ButtonVariant::Chip);
                           btn_read_gpu->set_tooltip(i18n_->t("Read GPU"));
                           btn_read_gpu->set_on_click([this]() {
                               if (act_.read_gpu) act_.read_gpu();
                           });
                       });
        add_bento_hero(HeroTint::Fan, "COOLING", ring_fan_, lbl_cool_hero_, lbl_bat_sub_,
                       chart_power_w_, "W", 0.0, 15.0,
                       [this, pal](Box* hdr_r) {
                           lbl_usbc_ = hdr_r->add<Label>(pal, "USB-C: —", 10.5, false, false, true);
                           lbl_usbc_->set_ellipsize(true);
                       });

        // Slim Single-Strip Presets Bar
        auto* p_card = sec_overview_->add<Card>(pal, "", "", HeroTint::None, true);
        p_card->set_padding(Insets(10.0, 6.0, 10.0, 6.0));
        auto* p_bar = p_card->body()->add<Box>(pal, Orientation::Horizontal, 10.0);
        p_bar->set_cross_align(Align::Center);

        p_bar->add<Label>(pal, i18n_->t("Presets"), 12.0, true, false, false);

        presets_box_ = p_bar->add<WrapBox>(pal, 6.0, 4.0);
        presets_box_->set_flex_grow(1.0);

        auto* p_save_grp = p_bar->add<Box>(pal, Orientation::Horizontal, 6.0);
        p_save_grp->set_cross_align(Align::Center);
        entry_preset_ = p_save_grp->add<TextInput>(pal, i18n_->t("Preset Name..."));
        entry_preset_->set_width_chars(9);
        auto submit_preset = [this](const std::string& name) {
            if (!name.empty() && act_.save_preset) {
                act_.save_preset(name);
                entry_preset_->set_text("", false);
            }
        };
        entry_preset_->set_on_submit(submit_preset);
        auto* btn_psave = p_save_grp->add<Button>(pal, i18n_->t("+ Save"), ButtonVariant::Chip);
        btn_psave->set_on_click([this, submit_preset]() {
            submit_preset(entry_preset_->text());
        });
    }

    // ==================== 2. 3-COLUMN SINGLE-PAGE HARDWARE COCKPIT ====================
    auto* cockpit = body_->add<ResponsiveGrid>(pal, 3, 270.0, 12.0, 12.0, false);

    // Column 1: Power, CPU & PBO
    sec_tuning_ = cockpit->add<Box>(pal, Orientation::Vertical, 10.0);
    // Column 2: Thermal & Cooling
    sec_cooling_ = cockpit->add<Box>(pal, Orientation::Vertical, 10.0);
    // Column 3: GPU, Display & RGB
    auto* col2 = cockpit->add<Box>(pal, Orientation::Vertical, 10.0);

    // --- Column 1 Content ---
    {
        sec_tuning_->add<Label>(pal, i18n_->t("Power, CPU & PBO"), 11.5, true, false, true);

        // Card 1A: Power Profile & CPU
        auto* cpu_card = sec_tuning_->add<Card>(pal, i18n_->t("Power & CPU"));

        seg_sys_pwr_ = cpu_card->body()->add<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"power-saver", i18n_->t("Saver")},
            {"balanced", i18n_->t("Balanced")},
            {"performance", i18n_->t("Perf")}
        }, true, true);
        seg_sys_pwr_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            if (act_.set_power_profile) act_.set_power_profile(sid);
        });

        auto* sw_pair = cpu_card->body()->add<Box>(pal, Orientation::Horizontal, 6.0);
        auto* c_boost = sw_pair->add<Card>(pal, "", "", HeroTint::None, true);
        c_boost->set_flex_grow(1.0);
        c_boost->set_padding(Insets(8.0, 5.0, 8.0, 5.0));
        sw_cpu_boost_ = add_kv_row(c_boost->body(), pal, i18n_->t("CPU Boost"),
                                   std::make_unique<SwitchToggle>(pal, true));
        sw_cpu_boost_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            for (auto& p : state_->cpu_draft) {
                if (state_->cpu_scope == "all" || state_->cpu_scope == p.id) p.boost = on;
            }
            refresh_diff_bar();
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });

        auto* c_tbat = sw_pair->add<Card>(pal, "", "", HeroTint::None, true);
        c_tbat->set_flex_grow(1.0);
        c_tbat->set_padding(Insets(8.0, 5.0, 8.0, 5.0));
        sw_sys_turbo_ = add_kv_row(c_tbat->body(), pal, i18n_->t("Bat Turbo"),
                                   std::make_unique<SwitchToggle>(pal, false));
        sw_sys_turbo_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            if (act_.set_turbo_on_battery) act_.set_turbo_on_battery(on);
        });

        slider_cpu_max_ = cpu_card->body()->add<CapsuleSlider>(pal, i18n_->t("Max Freq"), 400.0, 5600.0, 50.0, CapsuleTone::Accent);
        slider_cpu_max_->set_on_change([this](double v) {
            int mhz = static_cast<int>(std::llround(v));
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%d MHz", mhz);
            slider_cpu_max_->set_value_text(buf);
            if (syncing_) return;
            for (auto& p : state_->cpu_draft) {
                if (state_->cpu_scope == "all" || state_->cpu_scope == p.id) {
                    p.max_mhz = mhz;
                    if (p.min_mhz > mhz) p.min_mhz = mhz;
                }
            }
            refresh_diff_bar();
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });

        slider_cpu_min_ = cpu_card->body()->add<CapsuleSlider>(pal, i18n_->t("Min Freq"), 400.0, 5600.0, 50.0, CapsuleTone::Accent);
        slider_cpu_min_->set_on_change([this](double v) {
            int mhz = static_cast<int>(std::llround(v));
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%d MHz", mhz);
            slider_cpu_min_->set_value_text(buf);
            if (syncing_) return;
            for (auto& p : state_->cpu_draft) {
                if (state_->cpu_scope == "all" || state_->cpu_scope == p.id) {
                    p.min_mhz = mhz;
                    if (p.max_mhz < mhz) p.max_mhz = mhz;
                }
            }
            refresh_diff_bar();
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });

        cpu_card->body()->add<Label>(pal, i18n_->t("Governor"), 11.5, false, false, true);
        seg_gov_.box = cpu_card->body()->add<WrapBox>(pal, 4.0, 4.0);

        cpu_card->body()->add<Label>(pal, i18n_->t("Energy Perf Preference (EPP)"), 11.5, false, false, true);
        seg_epp_.box = cpu_card->body()->add<WrapBox>(pal, 5.0, 4.0);

        // Collapsible Advanced CPU & AMD SMU Power Limits
        auto* adv_cpu_exp = cpu_card->body()->add<Expander>(pal, i18n_->t("CPU Scope, amd_pstate & SMU Limits"), false);
        auto adv_cpu_owned = std::make_unique<Box>(pal, Orientation::Vertical, 6.0, Insets(0.0, 4.0, 0.0, 0.0));
        auto* adv_cpu_box = adv_cpu_owned.get();

        drop_cpu_scope_ = add_kv_row(adv_cpu_box, pal, i18n_->t("All Policies"), std::make_unique<Dropdown>(pal));
        drop_cpu_scope_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            state_->cpu_scope = sid;
            refresh();
        });

        auto amd_wrap_owned = std::make_unique<WrapBox>(pal, 4.0, 4.0);
        seg_amd_pstate_.box = amd_wrap_owned.get();
        add_kv_row(adv_cpu_box, pal, "amd_pstate", std::move(amd_wrap_owned), &row_amd_pstate_);
        sync_chip_group(seg_amd_pstate_, {
            {"active", "active"}, {"passive", "passive"}, {"guided", "guided"}, {"disabled", "disabled"}
        }, "active", [this](const std::string& sid) {
            if (!state_->amd_pstate_available) return;
            state_->amd_status_draft = sid;
            refresh_diff_bar();
            for (auto& [aid, ab] : seg_amd_pstate_.items) ab->set_active(aid == state_->amd_status_draft);
        });

        entry_dyn_epp_ = add_kv_row(adv_cpu_box, pal, "dynamic_epp",
                                    std::make_unique<TextInput>(pal, "balancer_power_density"), &row_dyn_epp_);
        entry_dyn_epp_->set_width_chars(10);
        entry_dyn_epp_->set_on_change([this](const std::string& txt) {
            if (syncing_ || !state_->dynamic_epp_available) return;
            state_->dynamic_epp_draft = txt;
            refresh_diff_bar();
        });

        adv_cpu_box->add<Separator>(pal);

        auto* smu_hdr = adv_cpu_box->add<Box>(pal, Orientation::Horizontal, 6.0);
        smu_hdr->set_cross_align(Align::Center);
        cpu_power_label_ = smu_hdr->add<Label>(pal, i18n_->t("AMD SMU Power"), 12.5, true, false, false);
        cpu_power_label_->set_flex_grow(1.0);
        pill_smu_ = smu_hdr->add<Pill>(pal, "—", PillKind::Muted);
        sw_smu_en_ = smu_hdr->add<SwitchToggle>(pal, false);
        sw_smu_en_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            state_->smu_draft.enabled = on;
            refresh();
            refresh_diff_bar();
        });

        auto add_smu_slider = [&](const char* title, double lo, double hi, const char* fmt,
                                  CapsuleTone tone, int SmuDraft::*field) {
            auto* sl = adv_cpu_box->add<CapsuleSlider>(pal, i18n_->t(title), lo, hi, 1.0, tone);
            sl->set_on_change([this, sl, fmt, field](double v) {
                int iv = static_cast<int>(std::llround(v));
                char buf[24];
                std::snprintf(buf, sizeof(buf), fmt, iv);
                sl->set_value_text(buf);
                if (syncing_) return;
                state_->smu_draft.*field = iv;
                refresh_diff_bar();
            });
            return sl;
        };
        for (size_t i = 0; i < cpu_power_sliders_.size(); ++i) {
            auto* slider = adv_cpu_box->add<CapsuleSlider>(pal, "", 10.0, 250.0, 0.1, CapsuleTone::Amber);
            cpu_power_sliders_[i] = slider;
            slider->set_on_change([this, slider, i](double watts) {
                if (syncing_) return;
                auto& limit = state_->cpu_power.limits[i];
                limit.draft = std::clamp<int64_t>(std::llround(watts * 1000), limit.min_mw, limit.max_mw);
                char text[24];
                std::snprintf(text, sizeof(text), "%.1f W", *limit.draft / 1000.0);
                slider->set_value_text(text);
                refresh_diff_bar();
            });
        }
        slider_smu_stime_  = add_smu_slider("STAPM Time",     1.0, 120.0, "%d s",  CapsuleTone::Accent, &SmuDraft::stapm_time);
        slider_smu_sltime_ = add_smu_slider("Slow Time",      1.0, 120.0, "%d s",  CapsuleTone::Accent, &SmuDraft::slow_time);
        slider_smu_tctl_   = add_smu_slider("Tctl Temp Cap", 60.0, 105.0, "%d °C", CapsuleTone::Amber,  &SmuDraft::tctl_temp);

        adv_cpu_exp->set_content(std::move(adv_cpu_owned));

        // Card 1B: AMD PBO & Per-Core Curve Optimizer
        auto* pbo_card = sec_tuning_->add<Card>(pal, i18n_->t("AMD PBO & CO"));
        pbo_card->set_flex_grow(1.0);
        pill_pbo_ = pbo_card->header_right()->add<Pill>(pal, "—", PillKind::Muted);

        auto* pbo_act_flow = pbo_card->body()->add<WrapBox>(pal, 5.0, 4.0);
        btn_pbo_read_ = pbo_act_flow->add<Button>(pal, i18n_->t("Read"), ButtonVariant::Chip);
        btn_pbo_read_->set_on_click([this]() {
            pbo_multi_mode_ = false;
            pbo_core_selected_.clear();
            if (act_.pbo_read) act_.pbo_read();
        });
        auto* btn_pbo_reset = pbo_act_flow->add<Button>(pal, i18n_->t("Reset 0"), ButtonVariant::Chip);
        btn_pbo_reset->set_on_click([this]() {
            pbo_multi_mode_ = false;
            pbo_core_selected_.clear();
            state_->pbo_draft.all_co = 0;
            state_->pbo_draft.co_loaded = true;
            int n = std::clamp(state_->pbo_draft.physical_cores, 1, 64);
            state_->pbo_draft.per_core_co.assign(n, 0);
            refresh();
        });
        btn_pbo_discard_ = pbo_act_flow->add<Button>(pal, i18n_->t("Discard"), ButtonVariant::Chip);
        btn_pbo_discard_->set_enabled(false);
        btn_pbo_discard_->set_on_click([this]() {
            pbo_multi_mode_ = false;
            pbo_core_selected_.clear();
            int n = std::clamp(state_->pbo_draft.physical_cores, 1, 64);
            std::vector<int> base;
            if (pbo_baseline_co(*state_, n, base)) {
                state_->pbo_draft.per_core_co = std::move(base);
                state_->pbo_draft.all_co = state_->pbo_draft.per_core_co[0];
                state_->pbo_draft.co_loaded = true;
            } else {
                state_->pbo_draft.per_core_co.assign(n, 0);
                state_->pbo_draft.all_co = 0;
                state_->pbo_draft.co_loaded = false;
            }
            refresh();
        });
        btn_pbo_apply_ = pbo_act_flow->add<Button>(pal, i18n_->t("Apply PBO"), ButtonVariant::Primary);
        btn_pbo_apply_->set_on_click([this]() {
            if (!act_.pbo_apply) return;
            const auto& p = state_->pbo_draft;
            Json cfg = Json::object();
            if (p.co_loaded && !p.per_core_co.empty()) {
                Json arr = Json::array();
                for (int v : p.per_core_co) arr.mut_arr().emplace_back(static_cast<int64_t>(v));
                cfg["per_core_co"] = std::move(arr);
            } else if (p.co_loaded) {
                cfg["all_co"] = p.all_co;
            }
            if (p.apply_fmax) cfg["fmax_mhz"] = p.fmax_mhz;
            if (p.apply_scalar) cfg["scalar"] = p.scalar;
            if (p.apply_limits) {
                cfg["ppt_w"] = p.ppt_w;
                cfg["tdc_a"] = p.tdc_a;
                cfg["edc_a"] = p.edc_a;
                cfg["chtc_c"] = p.chtc_c;
            }
            act_.pbo_apply(cfg);
        });

        auto* chip_flow = pbo_card->body()->add<WrapBox>(pal, 4.0, 4.0);
        pbo_co_chips_.clear();
        for (int preset_co : {0, -10, -15, -20, -25, -30}) {
            auto* b = chip_flow->add<Button>(pal, std::to_string(preset_co), ButtonVariant::Chip);
            b->set_on_click([this, preset_co]() {
                if (pbo_multi_mode_) {
                    pbo_multi_val_ = preset_co;
                    spin_pbo_all_co_->set_value(preset_co, false);
                    refresh();
                    return;
                }
                state_->pbo_draft.all_co = preset_co;
                state_->pbo_draft.co_loaded = true;
                int n = std::clamp(state_->pbo_draft.physical_cores, 1, 64);
                state_->pbo_draft.per_core_co.assign(n, preset_co);
                refresh();
            });
            pbo_co_chips_.emplace_back(preset_co, b);
        }

        auto* co_row = pbo_card->body()->add<Box>(pal, Orientation::Horizontal, 8.0);
        co_row->set_cross_align(Align::Center);
        lbl_pbo_co_row_ = co_row->add<Label>(pal, i18n_->t("All-Core CO"), 11.5, false, false, true);
        lbl_pbo_co_row_->set_flex_grow(1.0);
        lbl_pbo_co_row_->set_ellipsize(true);

        auto* all_row = co_row->add<Box>(pal, Orientation::Horizontal, 4.0);
        all_row->set_cross_align(Align::Center);
        spin_pbo_all_co_ = all_row->add<Stepper>(pal, -50, 30, 1, 0);
        spin_pbo_all_co_->set_on_change([this](int v) {
            if (syncing_) return;
            if (pbo_multi_mode_) {
                pbo_multi_val_ = v;
                for (auto& [cv, cb] : pbo_co_chips_) {
                    cb->set_active(cv == pbo_multi_val_);
                }
            }
        });
        btn_pbo_set_all_ = all_row->add<Button>(pal, i18n_->t("Set All"), ButtonVariant::Chip);
        btn_pbo_set_all_->set_on_click([this]() {
            int v = spin_pbo_all_co_->value();
            state_->pbo_draft.all_co = v;
            state_->pbo_draft.co_loaded = true;
            int n = std::clamp(state_->pbo_draft.physical_cores, 1, 64);
            state_->pbo_draft.per_core_co.assign(n, v);
            refresh();
        });
        btn_pbo_multi_ = all_row->add<Button>(pal, i18n_->t("Set Multiple"), ButtonVariant::Chip);
        btn_pbo_multi_->set_on_click([this]() {
            pbo_multi_mode_ = true;
            int n = std::clamp(state_->pbo_draft.physical_cores, 1, 64);
            pbo_core_selected_.assign(n, false);
            pbo_multi_val_ = spin_pbo_all_co_->value();
            refresh();
        });
        btn_pbo_confirm_ = all_row->add<Button>(pal, i18n_->t("Confirm"), ButtonVariant::Primary);
        btn_pbo_confirm_->set_visible(false);
        btn_pbo_confirm_->set_on_click([this]() {
            if (!pbo_multi_mode_) return;
            int n = std::clamp(state_->pbo_draft.physical_cores, 1, 64);
            int v = std::clamp(pbo_multi_val_, -50, 30);
            bool any = false;
            for (int c = 0; c < n && c < static_cast<int>(pbo_core_selected_.size()); ++c) {
                if (pbo_core_selected_[c]) { any = true; break; }
            }
            if (!any) return;
            state_->pbo_draft.co_loaded = true;
            if (static_cast<int>(state_->pbo_draft.per_core_co.size()) != n) {
                state_->pbo_draft.per_core_co.assign(n, 0);
            }
            for (int c = 0; c < n && c < static_cast<int>(pbo_core_selected_.size()); ++c) {
                if (pbo_core_selected_[c]) state_->pbo_draft.per_core_co[c] = v;
            }
            pbo_multi_mode_ = false;
            pbo_core_selected_.clear();
            refresh();
        });
        btn_pbo_cancel_ = all_row->add<Button>(pal, i18n_->t("Cancel"), ButtonVariant::Chip);
        btn_pbo_cancel_->set_visible(false);
        btn_pbo_cancel_->set_on_click([this]() {
            pbo_multi_mode_ = false;
            pbo_core_selected_.clear();
            refresh();
        });

        pbo_multi_bar_ = pbo_card->body()->add<Box>(pal, Orientation::Horizontal, 4.0);
        pbo_multi_bar_->set_cross_align(Align::Center);
        pbo_multi_bar_->set_visible(false);
        auto* multi_hint = pbo_multi_bar_->add<Label>(pal, i18n_->t("Click CCD or cores"), 11.0, false, false, true);
        multi_hint->set_flex_grow(1.0);
        multi_hint->set_ellipsize(true);
        auto* btn_sel_all = pbo_multi_bar_->add<Button>(pal, i18n_->t("Select All"), ButtonVariant::Chip);
        btn_sel_all->set_on_click([this]() {
            if (!pbo_multi_mode_) return;
            pbo_core_selected_.assign(pbo_core_tiles_.size(), true);
            refresh();
        });
        auto* btn_sel_none = pbo_multi_bar_->add<Button>(pal, i18n_->t("Clear"), ButtonVariant::Chip);
        btn_sel_none->set_on_click([this]() {
            if (!pbo_multi_mode_) return;
            pbo_core_selected_.assign(pbo_core_tiles_.size(), false);
            refresh();
        });

        pbo_ccds_box_ = pbo_card->body()->add<Box>(pal, Orientation::Vertical, 6.0);

        auto fmax_row_owned = std::make_unique<Box>(pal, Orientation::Horizontal, 6.0);
        auto* fmax_row = fmax_row_owned.get();
        fmax_row->set_cross_align(Align::Center);
        sw_pbo_fmax_ = fmax_row->add<SwitchToggle>(pal, false);
        spin_pbo_fmax_ = fmax_row->add<Stepper>(pal, 2000, 7500, 25, 5700);
        spin_pbo_fmax_->set_enabled(false);
        sw_pbo_fmax_->set_on_toggle([this](bool on) {
            spin_pbo_fmax_->set_enabled(on);
            if (!syncing_) state_->pbo_draft.apply_fmax = on;
        });
        spin_pbo_fmax_->set_on_change([this](int v) {
            if (!syncing_) state_->pbo_draft.fmax_mhz = v;
        });
        add_kv_row(pbo_card->body(), pal, i18n_->t("FMax (MHz)"), std::move(fmax_row_owned));

        auto* pbo_adv_exp = pbo_card->body()->add<Expander>(pal, i18n_->t("PBO Scalar & RSMU Power Limits"), false);
        auto pbo_adv_owned = std::make_unique<Box>(pal, Orientation::Vertical, 6.0, Insets(0.0, 4.0, 0.0, 0.0));
        auto* pbo_adv_box = pbo_adv_owned.get();

        auto sc_row_owned = std::make_unique<Box>(pal, Orientation::Horizontal, 6.0);
        auto* sc_row = sc_row_owned.get();
        sc_row->set_cross_align(Align::Center);
        sw_pbo_scalar_ = sc_row->add<SwitchToggle>(pal, false);
        spin_pbo_scalar_ = sc_row->add<Stepper>(pal, 1, 10, 1, 1);
        spin_pbo_scalar_->set_enabled(false);
        sw_pbo_scalar_->set_on_toggle([this](bool on) {
            spin_pbo_scalar_->set_enabled(on);
            if (!syncing_) state_->pbo_draft.apply_scalar = on;
        });
        spin_pbo_scalar_->set_on_change([this](int v) {
            if (!syncing_) state_->pbo_draft.scalar = v;
        });
        add_kv_row(pbo_adv_box, pal, i18n_->t("PBO Scalar"), std::move(sc_row_owned));

        sw_pbo_limits_ = add_kv_row(pbo_adv_box, pal, i18n_->t("RSMU Power Limits"),
                                    std::make_unique<SwitchToggle>(pal, false));
        sw_pbo_limits_->set_on_toggle([this](bool on) {
            for (Stepper* sp : {spin_pbo_ppt_, spin_pbo_tdc_, spin_pbo_edc_, spin_pbo_chtc_}) {
                sp->set_enabled(on);
            }
            if (!syncing_) state_->pbo_draft.apply_limits = on;
        });

        auto* lim_grid = pbo_adv_box->add<ResponsiveGrid>(pal, 2, 90.0, 6.0, 4.0, false);
        lim_grid->set_fixed_cols(2);
        auto add_lim_cell = [&](const char* lbl, int lo, int hi, int def, int PboDraft::*field) {
            auto* cell = lim_grid->add<Box>(pal, Orientation::Horizontal, 4.0);
            cell->set_cross_align(Align::Center);
            cell->add<Label>(pal, lbl, 11.0, false, false, true);
            auto* sp = cell->add<Stepper>(pal, lo, hi, 5, def);
            sp->set_flex_grow(1.0);
            sp->set_enabled(false);
            sp->set_on_change([this, field](int v) {
                if (!syncing_) state_->pbo_draft.*field = v;
            });
            return sp;
        };
        spin_pbo_ppt_  = add_lim_cell("PPT", 10, 500, 120, &PboDraft::ppt_w);
        spin_pbo_tdc_  = add_lim_cell("TDC", 10, 400, 100, &PboDraft::tdc_a);
        spin_pbo_edc_  = add_lim_cell("EDC", 10, 500, 160, &PboDraft::edc_a);
        spin_pbo_chtc_ = add_lim_cell("°C",  50, 115,  95, &PboDraft::chtc_c);

        pbo_adv_exp->set_content(std::move(pbo_adv_owned));
    }

    // --- Column 2 Content: Thermal & Cooling ---
    {
        sec_cooling_->add<Label>(pal, i18n_->t("Thermal & Cooling"), 11.5, true, false, true);

        // Built-in Laptop Fans
        auto* fan_card = sec_cooling_->add<Card>(pal, i18n_->t("Built-in Fans"));
        auto* btn_fan_apply = fan_card->header_right()->add<Button>(pal, i18n_->t("Apply"), ButtonVariant::Primary);
        btn_fan_apply->set_on_click([this]() { act_.apply_fan_mode(*state_); });
        pill_fan_ = fan_card->header_right()->add<Pill>(pal, i18n_->t("BIOS Auto"), PillKind::Muted);
        seg_fan_mode_ = fan_card->body()->add<SegmentedBar>(pal, fan_mode_options(*state_, *i18n_), true, false);
        seg_fan_mode_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            state_->fan_mode = sid;
            act_.apply_fan_mode(*state_);
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });

        seg_fan_chan_ = fan_card->body()->add<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{}, true, true);
        seg_fan_chan_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            state_->fan_channel = sid;
            state_->sync_selected_fan(true);
            refresh();
        });

        auto seg_fsrc_owned = std::make_unique<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"cpu", "CPU"}, {"gpu", "GPU"}
        }, true, true);
        seg_fan_src_ = add_kv_row(fan_card->body(), pal, i18n_->t("Temp Source"), std::move(seg_fsrc_owned));
        seg_fan_src_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            state_->fan_source = sid;
            if (state_->fan_mode == "curve" && act_.fan_curve) {
                std::string ch = state_->fan_channel.empty() ? "tuxedo/fan1" : state_->fan_channel;
                act_.fan_curve(ch, state_->fan_source, state_->fan_points, true);
            }
        });

        fan_curve_ = fan_card->body()->add<FanCurveWidget>(pal, [this](const std::vector<CurvePt>& pts, int sel) {
            bool changed = (pts != state_->fan_points);
            state_->fan_points = pts;
            if (sel >= 0 && sel < static_cast<int>(pts.size())) {
                syncing_ = true;
                spin_fan_c_->set_value(pts[sel].c, false);
                spin_fan_d_->set_value(pts[sel].duty, false);
                syncing_ = false;
            }
            if (changed && state_->fan_mode == "curve" && act_.fan_curve) {
                std::string ch = state_->fan_channel.empty() ? "tuxedo/fan1" : state_->fan_channel;
                act_.fan_curve(ch, state_->fan_source, state_->fan_points, false);
            }
        }, 180);

        auto* pt_row = fan_card->body()->add<WrapBox>(pal, 5.0, 4.0);
        auto* c_pair = pt_row->add<Box>(pal, Orientation::Horizontal, 3.0);
        c_pair->set_cross_align(Align::Center);
        c_pair->add<Label>(pal, "°C:", 11.5, false, false, true);
        spin_fan_c_ = c_pair->add<Stepper>(pal, 20, 105, 1, 40);
        spin_fan_c_->set_on_change([this](int v) {
            if (syncing_) return;
            int idx = fan_curve_->selected();
            if (idx >= 0 && idx < static_cast<int>(state_->fan_points.size())) {
                int lo = idx > 0 ? state_->fan_points[idx - 1].c + 1 : 20;
                int hi = idx + 1 < static_cast<int>(state_->fan_points.size()) ? state_->fan_points[idx + 1].c - 1 : 105;
                int clamped = std::clamp(v, lo, hi);
                if (clamped == state_->fan_points[idx].c) return;
                state_->fan_points[idx].c = clamped;
                fan_curve_->set_data(state_->fan_points,
                                     state_->fan_curve_temp(),
                                     false);
                if (state_->fan_mode == "curve" && act_.fan_curve) {
                    std::string ch = state_->fan_channel.empty() ? "tuxedo/fan1" : state_->fan_channel;
                    act_.fan_curve(ch, state_->fan_source, state_->fan_points, false);
                }
            }
        });

        auto* d_pair = pt_row->add<Box>(pal, Orientation::Horizontal, 3.0);
        d_pair->set_cross_align(Align::Center);
        d_pair->add<Label>(pal, "%:", 11.5, false, false, true);
        spin_fan_d_ = d_pair->add<Stepper>(pal, 0, 100, 1, 40);
        spin_fan_d_->set_on_change([this](int v) {
            if (syncing_) return;
            int idx = fan_curve_->selected();
            if (idx >= 0 && idx < static_cast<int>(state_->fan_points.size())) {
                if (v == state_->fan_points[idx].duty) return;
                state_->fan_points[idx].duty = v;
                fan_curve_->set_data(state_->fan_points,
                                     state_->fan_curve_temp(),
                                     false);
                if (state_->fan_mode == "curve" && act_.fan_curve) {
                    std::string ch = state_->fan_channel.empty() ? "tuxedo/fan1" : state_->fan_channel;
                    act_.fan_curve(ch, state_->fan_source, state_->fan_points, false);
                }
            }
        });

        auto add_tpl = [&](const char* lbl, std::vector<CurvePt> tpl) {
            auto* b = pt_row->add<Button>(pal, i18n_->t(lbl), ButtonVariant::Chip);
            b->set_on_click([this, tpl]() {
                state_->fan_points = tpl;
                fan_curve_->set_data(state_->fan_points,
                                     state_->fan_curve_temp(),
                                     false);
                if (state_->fan_mode == "curve" && act_.fan_curve) {
                    std::string ch = state_->fan_channel.empty() ? "tuxedo/fan1" : state_->fan_channel;
                    act_.fan_curve(ch, state_->fan_source, state_->fan_points, true);
                }
                refresh();
            });
        };
        add_tpl("Quiet", {{40, 25}, {60, 35}, {75, 50}, {90, 75}});
        add_tpl("Balanced", {{35, 30}, {50, 40}, {65, 58}, {80, 82}, {92, 100}});
        add_tpl("Performance", {{30, 40}, {50, 55}, {65, 75}, {80, 100}});

        slider_fan_manual_ = fan_card->body()->add<CapsuleSlider>(pal, i18n_->t("Manual Duty"), AppState::min_fan_duty, 100.0, 1.0, CapsuleTone::Cyan);
        slider_fan_manual_->set_on_change([this](double v) {
            int d = static_cast<int>(std::llround(v));
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d%%", d);
            slider_fan_manual_->set_value_text(buf);
            if (syncing_) return;
            state_->fan_manual_duty = d;
            state_->fan_mode = "manual";
            if (act_.fan_manual) {
                std::string ch = state_->fan_channel.empty() ? "tuxedo/fan1" : state_->fan_channel;
                act_.fan_manual(ch, d, false);
            }
        });

        // Collapsible EC RAM calibration
        auto* ec_exp = fan_card->body()->add<Expander>(pal, i18n_->t("EC Calibration (Advanced)"), false);
        auto ec_box_owned = std::make_unique<Box>(pal, Orientation::Vertical, 6.0, Insets(0.0, 4.0, 0.0, 0.0));
        auto* ec_box = ec_box_owned.get();

        entry_ec_ = ec_box->add<TextInput>(pal, "2C,,1,0,2E,FF");
        entry_ec_->set_width_chars(10);
        entry_ec_->set_mono(true);

        auto* ec_row = ec_box->add<WrapBox>(pal, 4.0, 4.0);
        auto* b_dump = ec_row->add<Button>(pal, i18n_->t("Dump EC"), ButtonVariant::Chip);
        b_dump->set_on_click([this]() { if (act_.fan_ec_dump) act_.fan_ec_dump(); });
        auto* b_write = ec_row->add<Button>(pal, i18n_->t("Write EC"), ButtonVariant::Chip);
        b_write->set_on_click([this]() {
            const std::string& cfg = entry_ec_->text();
            if (!cfg.empty()) {
                if (act_.fan_ec_save) act_.fan_ec_save(cfg);
                if (act_.fan_ec_apply) act_.fan_ec_apply(cfg, state_->fan_mode, state_->fan_points, state_->fan_source, state_->fan_manual_duty);
            }
        });
        auto* b_rest = ec_row->add<Button>(pal, i18n_->t("Restore EC"), ButtonVariant::Chip);
        b_rest->set_on_click([this]() { if (act_.fan_ec_restore) act_.fan_ec_restore(); });

        lbl_ec_note_ = ec_box->add<Label>(pal, "", 11.0, false, false, true);
        lbl_ec_note_->set_wrap(true);
        txt_ec_hex_ = ec_box->add<HexTextView>(pal, 120.0);
        ec_exp->set_content(std::move(ec_box_owned));

        // External Liquid Cooler Card
        auto* cl_card = sec_cooling_->add<Card>(pal, i18n_->t("External Liquid Cooler"));
        cl_card->set_flex_grow(1.0);
        lbl_cooler_fw_ = cl_card->header_right()->add<Label>(pal, "", 11.0, false, true, true);
        pill_cooler_ = cl_card->header_right()->add<Pill>(pal, i18n_->t("Disconnected"), PillKind::Muted);

        auto* cl_bar = cl_card->body()->add<Box>(pal, Orientation::Horizontal, 5.0);
        cl_bar->set_cross_align(Align::Center);
        drop_cooler_dev_ = cl_bar->add<Dropdown>(pal);
        drop_cooler_dev_->set_flex_grow(1.0);
        auto* btn_cscan = cl_bar->add<Button>(pal, i18n_->t("Scan"), ButtonVariant::Chip);
        btn_cscan->set_on_click([this]() {
            if (act_.cooler_scan) act_.cooler_scan();
        });
        btn_cooler_conn_ = cl_bar->add<Button>(pal, i18n_->t("Connect"), ButtonVariant::Primary);
        btn_cooler_conn_->set_on_click([this]() {
            if (state_->cooler["connected"].as_bool()) {
                if (act_.cooler_disconnect) act_.cooler_disconnect();
            } else {
                int idx = drop_cooler_dev_->selected_index();
                std::string path = (idx >= 0 && idx < static_cast<int>(cooler_dev_paths_.size()))
                    ? cooler_dev_paths_[idx] : "";
                if (path.empty() && act_.cooler_scan) act_.cooler_scan();
                else if (!path.empty() && act_.cooler_connect) act_.cooler_connect(path);
            }
        });

        sw_cooler_auto_ = add_kv_row(cl_card->body(), pal, i18n_->t("Auto-Reconnect"),
                                      std::make_unique<SwitchToggle>(pal, true));
        sw_cooler_auto_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            if (act_.update_prefs) act_.update_prefs(Json(JsonObject{{"cooler_auto_reconnect", on}}));
        });

        seg_cooler_pump_.box = cl_card->body()->add<WrapBox>(pal, 4.0, 4.0);
        sync_chip_group(seg_cooler_pump_, {
            {"7v", "7V"}, {"8v", "8V"}, {"11v", "11V"}, {"12v", "12V"}, {"off", "Off"}
        }, "7v", [this](const std::string& sid) {
            int d = 45;
            if (sid == "8v") d = 60;
            else if (sid == "11v") d = 80;
            else if (sid == "12v") d = 100;
            else if (sid == "off") d = 0;
            state_->cooler_pump = sid;
            state_->cooler_pump_duty = d;
            if (d > 0) {
                syncing_ = true;
                slider_pump_pwm_->set_value(d, false);
                char pbuf[16];
                std::snprintf(pbuf, sizeof(pbuf), "%d%%", d);
                slider_pump_pwm_->set_value_text(pbuf);
                syncing_ = false;
            }
            if (act_.cooler_pump) act_.cooler_pump(sid, d);
            refresh();
        });

        slider_pump_pwm_ = cl_card->body()->add<CapsuleSlider>(pal, i18n_->t("Pump PWM"), 25.0, 100.0, 1.0, CapsuleTone::Accent);
        slider_pump_pwm_->set_on_change([this](double v) {
            int d = static_cast<int>(std::llround(v));
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d%%", d);
            slider_pump_pwm_->set_value_text(buf);
            if (syncing_) return;
            if (state_->cooler_pump == "off") {
                state_->cooler_pump = "7v";
                for (auto& [pid, pb] : seg_cooler_pump_.items) pb->set_active(pid == "7v");
            }
            state_->cooler_pump_duty = d;
            if (act_.cooler_pump) act_.cooler_pump(state_->cooler_pump, d);
        });

        auto* cfm_row = cl_card->body()->add<WrapBox>(pal, 6.0, 4.0);
        seg_cooler_fan_mode_ = cfm_row->add<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"manual", i18n_->t("Manual")}, {"curve", i18n_->t("Curve")}
        }, true, true);
        seg_cooler_fan_mode_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            bool curve_on = (sid == "curve");
            state_->cooler_curve_enabled = curve_on;
            if (act_.cooler_curve) act_.cooler_curve(curve_on, state_->cooler_curve_source, state_->cooler_points);
            refresh();
        });

        seg_cooler_src_ = cfm_row->add<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"cpu", "CPU"}, {"gpu", "GPU"}
        }, true, true);
        seg_cooler_src_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            state_->cooler_curve_source = sid;
            if (state_->cooler_curve_enabled && act_.cooler_curve) {
                act_.cooler_curve(true, state_->cooler_curve_source, state_->cooler_points);
            }
            refresh();
        });

        slider_cooler_fan_ = cl_card->body()->add<CapsuleSlider>(pal, i18n_->t("Cooler Fan"), 0.0, 100.0, 1.0, CapsuleTone::Cyan);
        slider_cooler_fan_->set_on_change([this](double v) {
            int d = static_cast<int>(std::llround(v));
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d%%", d);
            slider_cooler_fan_->set_value_text(buf);
            if (syncing_) return;
            state_->cooler_fan_duty = d;
            if (act_.cooler_fan) act_.cooler_fan(d);
        });

        auto* cl_adv_exp = cl_card->body()->add<Expander>(pal, i18n_->t("Cooler Curve & Tank / Radiator RGB"), false);
        auto cl_adv_owned = std::make_unique<Box>(pal, Orientation::Vertical, 6.0, Insets(0.0, 4.0, 0.0, 0.0));
        auto* cl_adv_box = cl_adv_owned.get();

        cooler_curve_ = cl_adv_box->add<FanCurveWidget>(pal, [this](const std::vector<CurvePt>& pts, int) {
            bool changed = (pts != state_->cooler_points);
            state_->cooler_points = pts;
            if (changed && state_->cooler_curve_enabled && act_.cooler_curve) {
                act_.cooler_curve(true, state_->cooler_curve_source, state_->cooler_points);
            }
        }, 145);

        auto* tank_hdr = cl_adv_box->add<Box>(pal, Orientation::Horizontal, 6.0);
        tank_hdr->set_cross_align(Align::Center);
        auto* tlbl = tank_hdr->add<Label>(pal, i18n_->t("Tank Light"), 11.5, false, false, true);
        tlbl->set_flex_grow(1.0);
        btn_tank_color_ = tank_hdr->add<ColorButton>(pal, state_->cooler_tank_color);
        btn_tank_color_->set_on_change([this](const std::string& hex) {
            if (syncing_) return;
            state_->cooler_tank_color = hex;
            if (act_.cooler_light) act_.cooler_light("tank", state_->cooler_tank_mode, state_->cooler_tank_color);
        });
        seg_tank_mode_.box = cl_adv_box->add<WrapBox>(pal, 4.0, 4.0);
        sync_chip_group(seg_tank_mode_, {
            {"static", "Solid"}, {"breathe", "Breath"}, {"rainbow", "Flow"}, {"off", "Off"}
        }, "static", [this](const std::string& sid) {
            state_->cooler_tank_mode = sid;
            if (act_.cooler_light) act_.cooler_light("tank", sid, state_->cooler_tank_color);
            refresh();
        });

        auto* rad_hdr = cl_adv_box->add<Box>(pal, Orientation::Horizontal, 6.0);
        rad_hdr->set_cross_align(Align::Center);
        auto* radlbl = rad_hdr->add<Label>(pal, i18n_->t("Radiator Light"), 11.5, false, false, true);
        radlbl->set_flex_grow(1.0);
        btn_rad_color_ = rad_hdr->add<ColorButton>(pal, state_->cooler_rad_color);
        btn_rad_color_->set_on_change([this](const std::string& hex) {
            if (syncing_) return;
            state_->cooler_rad_color = hex;
            if (act_.cooler_light) act_.cooler_light("radiator", state_->cooler_rad_mode, state_->cooler_rad_color);
        });
        seg_rad_mode_.box = cl_adv_box->add<WrapBox>(pal, 4.0, 4.0);
        sync_chip_group(seg_rad_mode_, {
            {"static", "Solid"}, {"breathe", "Breath"}, {"rainbow", "Flow"}, {"off", "Off"}
        }, "static", [this](const std::string& sid) {
            state_->cooler_rad_mode = sid;
            if (act_.cooler_light) act_.cooler_light("radiator", sid, state_->cooler_rad_color);
            refresh();
        });

        cl_adv_exp->set_content(std::move(cl_adv_owned));
    }

    // --- Column 3 Content: GPU, Display & RGB ---
    {
        col2->add<Label>(pal, i18n_->t("GPU, Display & RGB"), 11.5, true, false, true);

        // Card 3A: NVIDIA RTX GPU
        auto* gpu_card = col2->add<Card>(pal, i18n_->t("NVIDIA RTX GPU"));
        pill_gpu_tun_ = gpu_card->header_right()->add<Pill>(pal, "—", PillKind::Muted);
        btn_gpu_apply_ = gpu_card->header_right()->add<Button>(pal, i18n_->t("Apply"), ButtonVariant::Primary);
        btn_gpu_apply_->set_visible(false);
        btn_gpu_apply_->set_on_click([this]() {
            if (state_->has_pending_gpu_diffs()) {
                if (act_.apply_tuning) act_.apply_tuning(true);
            } else if (state_->pending_tuning_diffs().empty() && state_->can_retry_gpu_power() && act_.retry_gpu_power) {
                act_.retry_gpu_power();
            }
        });

        lbl_gpu_live_info_ = gpu_card->body()->add<Label>(pal, "", 11.0, false, true, true);
        lbl_gpu_live_info_->set_ellipsize(true);
        lbl_gpu_live_info_->set_visible(false);

        slider_gpu_pl_ = gpu_card->body()->add<CapsuleSlider>(pal, i18n_->t("Power Limit"), 5.0, 175.0, 1.0, CapsuleTone::Amber);
        slider_gpu_pl_->set_on_change([this](double v) {
            int w = static_cast<int>(std::llround(v));
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d W", w);
            slider_gpu_pl_->set_value_text(buf);
            if (syncing_) return;
            state_->gpu_draft.power_w = w;
            refresh_diff_bar();
        });

        auto* sw_gpair = gpu_card->body()->add<Box>(pal, Orientation::Horizontal, 6.0);
        auto* cp_pers = sw_gpair->add<Card>(pal, "", "", HeroTint::None, true);
        cp_pers->set_flex_grow(1.0);
        cp_pers->set_padding(Insets(8.0, 5.0, 8.0, 5.0));
        sw_gpu_persist_ = add_kv_row(cp_pers->body(), pal, i18n_->t("Persist"),
                                     std::make_unique<SwitchToggle>(pal, false));
        sw_gpu_persist_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            state_->gpu_draft.persistence = on;
            refresh_diff_bar();
        });

        auto* cp_lock = sw_gpair->add<Card>(pal, "", "", HeroTint::None, true);
        cp_lock->set_flex_grow(1.0);
        cp_lock->set_padding(Insets(8.0, 5.0, 8.0, 5.0));
        sw_gpu_lock_ = add_kv_row(cp_lock->body(), pal, i18n_->t("Clock Lock"),
                                  std::make_unique<SwitchToggle>(pal, false));
        sw_gpu_lock_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            state_->gpu_draft.lock_core = on;
            if (on && gpu_adv_exp_) gpu_adv_exp_->set_expanded(true, false);
            refresh();
            refresh_diff_bar();
        });

        gpu_adv_exp_ = gpu_card->body()->add<Expander>(pal, i18n_->t("Core Range & Memory Clock Lock"), true);
        auto gpu_adv_owned = std::make_unique<Box>(pal, Orientation::Vertical, 6.0, Insets(0.0, 4.0, 0.0, 0.0));
        auto* gpu_adv_box = gpu_adv_owned.get();

        slider_gpu_cmin_ = gpu_adv_box->add<CapsuleSlider>(pal, i18n_->t("Min Clock"), 210.0, 3200.0, 15.0, CapsuleTone::Accent);
        slider_gpu_cmin_->set_on_change([this](double v) {
            int m = static_cast<int>(std::llround(v));
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%d MHz", m);
            slider_gpu_cmin_->set_value_text(buf);
            if (syncing_) return;
            state_->gpu_draft.lock_core = true;
            state_->gpu_draft.lock_min_mhz = m;
            bool prev = syncing_;
            syncing_ = true;
            sw_gpu_lock_->set_active(true, false);
            if (state_->gpu_draft.lock_max_mhz < m) {
                state_->gpu_draft.lock_max_mhz = m;
                slider_gpu_cmax_->set_value(m, false);
                slider_gpu_cmax_->set_value_text(buf);
            }
            syncing_ = prev;
            refresh_diff_bar();
        });

        slider_gpu_cmax_ = gpu_adv_box->add<CapsuleSlider>(pal, i18n_->t("Max Clock"), 210.0, 3200.0, 15.0, CapsuleTone::Accent);
        slider_gpu_cmax_->set_on_change([this](double v) {
            int m = static_cast<int>(std::llround(v));
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%d MHz", m);
            slider_gpu_cmax_->set_value_text(buf);
            if (syncing_) return;
            state_->gpu_draft.lock_core = true;
            state_->gpu_draft.lock_max_mhz = m;
            bool prev = syncing_;
            syncing_ = true;
            sw_gpu_lock_->set_active(true, false);
            if (state_->gpu_draft.lock_min_mhz > m) {
                state_->gpu_draft.lock_min_mhz = m;
                slider_gpu_cmin_->set_value(m, false);
                slider_gpu_cmin_->set_value_text(buf);
            }
            syncing_ = prev;
            refresh_diff_bar();
        });

        gpu_adv_box->add<Label>(pal, i18n_->t("Memory Clock Lock"), 11.5, false, false, true);
        seg_gpu_mem_.box = gpu_adv_box->add<WrapBox>(pal, 6.0, 4.0);
        lbl_gpu_mem_note_ = gpu_adv_box->add<Label>(pal, "", 11.0, false, false, true);
        lbl_gpu_mem_note_->set_ellipsize(true);

        auto* btn_reset_gpu = gpu_adv_box->add<Button>(pal, i18n_->t("Reset Clocks"), ButtonVariant::Default);
        btn_reset_gpu->set_on_click([this]() {
            state_->gpu_draft.lock_core = false;
            state_->gpu_draft.lock_min_mhz = 210;
            state_->gpu_draft.lock_max_mhz = state_->gpu_draft.sm_max_mhz;
            state_->gpu_draft.mem_lock_mhz = 0;
            refresh();
            refresh_diff_bar();
        });
        gpu_adv_exp_->set_content(std::move(gpu_adv_owned));

        // Card 3B: Display & Input
        auto* dcard = col2->add<Card>(pal, i18n_->t("Display & Input"));
        dcard->header_right()->add<Label>(pal, i18n_->t("Touchpad"), 11.5, false, false, true);
        sw_sys_tp_ = dcard->header_right()->add<SwitchToggle>(pal, true);
        sw_sys_tp_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            if (act_.set_touchpad) act_.set_touchpad(on);
        });

        drop_sys_mon_ = add_kv_row(dcard->body(), pal, i18n_->t("Monitor"), std::make_unique<Dropdown>(pal));
        drop_sys_mon_->set_on_change([this](const std::string&) {
            if (!syncing_) refresh();
        });

        slider_sys_br_ = dcard->body()->add<CapsuleSlider>(pal, i18n_->t("Brightness"), 1.0, 100.0, 1.0, CapsuleTone::Accent);
        slider_sys_br_->set_on_change([this](double v) {
            int val = static_cast<int>(std::llround(v));
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d%%", val);
            slider_sys_br_->set_value_text(buf);
            if (syncing_) return;
            if (act_.set_brightness) act_.set_brightness(val);
        });

        dcard->body()->add<Label>(pal, i18n_->t("Refresh Rate"), 11.5, false, false, true);
        seg_sys_rate_.box = dcard->body()->add<WrapBox>(pal, 6.0, 4.0);

        // Card 3C: RGB Lighting (Unified: Keyboard + Logo & Light Line)
        sec_lighting_ = col2->add<Box>(pal, Orientation::Vertical, 10.0);
        sec_lighting_->set_flex_grow(1.0);
        auto* lcard = sec_lighting_->add<Card>(pal, i18n_->t("Lighting"));
        lcard->set_flex_grow(1.0);
        pill_light_ = lcard->header_right()->add<Pill>(pal, "Idle", PillKind::Muted);

        auto* l_act = lcard->body()->add<Box>(pal, Orientation::Horizontal, 6.0);
        btn_light_auth_ = l_act->add<Button>(pal, i18n_->t("Authorize & Connect"), ButtonVariant::Primary);
        btn_light_auth_->set_on_click([this]() {
            if (act_.lighting_connect) act_.lighting_connect(true);
        });
        btn_light_read_ = l_act->add<Button>(pal, i18n_->t("Read Device"), ButtonVariant::Chip);
        btn_light_read_->set_on_click([this]() {
            if (act_.lighting_read) act_.lighting_read();
        });

        seg_light_zone_ = lcard->body()->add<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{}, true, true);
        seg_light_zone_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            active_light_zone_ = sid;
            if (stack_light_zone_) stack_light_zone_->set_active(sid);
        });

        stack_light_zone_ = lcard->body()->add<StackBox>(pal);

        auto kbd_page_owned = std::make_unique<Box>(pal, Orientation::Vertical, 6.0);
        kbd_page_ = kbd_page_owned.get();

        slider_kbd_br_ = kbd_page_->add<CapsuleSlider>(pal, i18n_->t("Brightness"), 0.0, 50.0, 1.0, CapsuleTone::Accent);
        slider_kbd_br_->set_on_change([this](double v) {
            int lv = static_cast<int>(std::llround(v));
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%d / 50", lv);
            slider_kbd_br_->set_value_text(buf);
            if (syncing_) return;
            state_->kbd_brightness = lv;
            if (act_.lighting_send) act_.lighting_send("brightness", Json(JsonObject{{"action", "brightness"}, {"level", lv}}));
        });

        seg_kbd_eff_.box = kbd_page_->add<WrapBox>(pal, 5.0, 4.0);

        kbd_swatches_box_ = kbd_page_->add<WrapBox>(pal, 6.0, 5.0);
        for (const char* hex : RGB_SWATCHES) {
            auto* dot = kbd_swatches_box_->add<Button>(pal, "", ButtonVariant::Swatch);
            dot->set_swatch_color(parse_hex_color(hex));
            std::string h(hex);
            dot->set_on_click([this, h]() {
                state_->kbd_color = h;
                syncing_ = true;
                btn_kbd_color_->set_hex(h, false);
                syncing_ = false;
                if (act_.lighting_send) {
                    act_.lighting_send("effect", Json(JsonObject{
                        {"action", "effect"}, {"name", state_->kbd_effect}, {"color", state_->kbd_color},
                        {"speed", state_->kbd_speed}, {"direction", state_->kbd_direction}
                    }));
                }
                refresh();
            });
            kbd_swatches_.emplace_back(h, dot);
        }
        btn_kbd_color_ = kbd_swatches_box_->add<ColorButton>(pal, state_->kbd_color);
        btn_kbd_color_->set_on_change([this](const std::string& hex) {
            if (syncing_) return;
            state_->kbd_color = hex;
            if (act_.lighting_send) {
                act_.lighting_send("effect", Json(JsonObject{
                    {"action", "effect"}, {"name", state_->kbd_effect}, {"color", state_->kbd_color},
                    {"speed", state_->kbd_speed}, {"direction", state_->kbd_direction}
                }));
            }
            refresh();
        });

        auto* rgb_adv_exp = kbd_page_->add<Expander>(pal, i18n_->t("Speed & Direction"), false);
        auto rgb_adv_owned = std::make_unique<Box>(pal, Orientation::Vertical, 6.0, Insets(0.0, 4.0, 0.0, 0.0));
        auto* rgb_adv_box = rgb_adv_owned.get();

        auto seg_spd_owned = std::make_unique<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"8", i18n_->t("Slow")}, {"5", i18n_->t("Medium")}, {"2", i18n_->t("Fast")}
        }, true, true);
        seg_kbd_spd_ = add_kv_row(rgb_adv_box, pal, i18n_->t("Speed"), std::move(seg_spd_owned));
        seg_kbd_spd_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            state_->kbd_speed = std::atoi(sid.c_str());
            if (act_.lighting_send) {
                act_.lighting_send("effect", Json(JsonObject{
                    {"action", "effect"}, {"name", state_->kbd_effect}, {"color", state_->kbd_color},
                    {"speed", state_->kbd_speed}, {"direction", state_->kbd_direction}
                }));
            }
        });

        auto seg_dir_owned = std::make_unique<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"1", "→"}, {"2", "←"}, {"3", "↑"}, {"4", "↓"}
        }, true, true);
        seg_kbd_dir_ = add_kv_row(rgb_adv_box, pal, i18n_->t("Direction"), std::move(seg_dir_owned));
        seg_kbd_dir_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            state_->kbd_direction = std::atoi(sid.c_str());
            if (act_.lighting_send) {
                act_.lighting_send("effect", Json(JsonObject{
                    {"action", "effect"}, {"name", state_->kbd_effect}, {"color", state_->kbd_color},
                    {"speed", state_->kbd_speed}, {"direction", state_->kbd_direction}
                }));
            }
        });

        rgb_adv_exp->set_content(std::move(rgb_adv_owned));
        stack_light_zone_->add_page("kbd", std::move(kbd_page_owned));
    }

    // ==================== 3. BOTTOM FULL-WIDTH KERNEL SENSORS ====================
    sec_sensors_ = body_->add<Box>(pal, Orientation::Vertical, 10.0);
    {
        auto* s_card = sec_sensors_->add<Card>(pal, i18n_->t("Kernel Sensors"));
        search_sensors_ = s_card->header_right()->add<TextInput>(pal, i18n_->t("Search sensors..."));
        search_sensors_->set_width_chars(14);
        search_sensors_->set_on_change([this](const std::string&) {
            rebuild_sensors();
        });

        sensors_grid_ = s_card->body()->add<ResponsiveGrid>(pal, 6, 150.0, 8.0, 6.0, false);
    }

    // ==================== 4. APPEARANCE & BEHAVIOR ====================
    sec_system_ = body_->add<Box>(pal, Orientation::Vertical, 10.0);
    {
        auto* acard = sec_system_->add<Card>(pal, i18n_->t("Appearance & Behavior"));
        auto* pref_flow = acard->body()->add<ResponsiveGrid>(pal, 3, 240.0, 12.0, 10.0, false);

        auto* col_a = pref_flow->add<Box>(pal, Orientation::Vertical, 6.0);
        seg_pref_theme_.box = col_a->add<WrapBox>(pal, 4.0, 4.0);
        sync_chip_group(seg_pref_theme_, {
            {"dark", i18n_->t("Dark")}, {"light", i18n_->t("Light")}, {"system", i18n_->t("System")}
        }, "dark", [this](const std::string& sid) {
            if (act_.update_prefs) act_.update_prefs(Json(JsonObject{{"theme", sid}}));
        });

        auto acc_box_owned = std::make_unique<WrapBox>(pal, 6.0, 5.0);
        auto* acc_box = acc_box_owned.get();
        for (const char* hex : MAC_ACCENTS) {
            auto* dot = acc_box->add<Button>(pal, "", ButtonVariant::Swatch);
            dot->set_swatch_color(parse_hex_color(hex));
            std::string h(hex);
            dot->set_on_click([this, h]() {
                if (act_.update_prefs) act_.update_prefs(Json(JsonObject{{"accent", h}}));
            });
            accent_swatches_.emplace_back(h, dot);
        }
        add_kv_row(col_a, pal, i18n_->t("Accent Color"), std::move(acc_box_owned));

        auto* col_b = pref_flow->add<Box>(pal, Orientation::Vertical, 6.0);
        seg_pref_lang_.box = col_b->add<WrapBox>(pal, 4.0, 4.0);
        sync_chip_group(seg_pref_lang_, {
            {"system", i18n_->t("System")}, {"en", "English"}, {"zh-CN", "简体中文"}
        }, "system", [this](const std::string& sid) {
            if (act_.update_prefs) act_.update_prefs(Json(JsonObject{{"language", sid}}));
        });

        seg_pref_poll_.box = col_b->add<WrapBox>(pal, 4.0, 4.0);
        sync_chip_group(seg_pref_poll_, {
            {"1000", "1s"}, {"2000", "2s"}, {"3000", "3s"}, {"5000", "5s"}, {"10000", "10s"}
        }, "3000", [this](const std::string& sid) {
            if (act_.update_prefs) act_.update_prefs(Json(JsonObject{{"poll_ms", std::atoi(sid.c_str())}}));
        });

        auto* col_c = pref_flow->add<Box>(pal, Orientation::Vertical, 6.0);
        auto seg_pmode_owned = std::make_unique<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"compact", i18n_->t("Compact")}, {"full", i18n_->t("Full")}, {"monitor", i18n_->t("Tasks")}
        }, true, true);
        seg_pref_mode_ = add_kv_row(col_c, pal, i18n_->t("Default View"), std::move(seg_pmode_owned));
        seg_pref_mode_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            if (act_.switch_mode) act_.switch_mode(sid);
        });

        sw_pref_tray_ = add_kv_row(col_c, pal, i18n_->t("Close to Tray"),
                                    std::make_unique<SwitchToggle>(pal, true));
        sw_pref_tray_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            if (act_.update_prefs) act_.update_prefs(Json(JsonObject{{"close_to_tray", on}}));
        });

        auto* quit_row = col_c->add<Box>(pal, Orientation::Horizontal, 6.0);
        auto* btn_cmode = quit_row->add<Button>(pal, i18n_->t("Compact Mode"), ButtonVariant::Chip);
        btn_cmode->set_on_click([this]() {
            if (act_.switch_mode) act_.switch_mode("compact");
        });
        auto* btn_quit = quit_row->add<Button>(pal, i18n_->t("Quit Everything"), ButtonVariant::Chip);
        btn_quit->set_on_click([this]() {
            if (act_.quit_all) act_.quit_all();
        });
    }
}

void FullView::refresh_diff_bar() {
    auto diffs = state_->pending_tuning_diffs();
    bool busy = state_->tuning_busy;
    bool has_err = !state_->tuning_error.empty();
    diff_bar_->set_visible(!diffs.empty() || busy || has_err);
    if (busy) {
        lbl_diff_->clear_color();
        lbl_diff_->set_text(i18n_->t("Applying..."));
    } else if (has_err) {
        lbl_diff_->set_color(theme_->palette().danger_rgba);
        lbl_diff_->set_text(state_->tuning_error);
    } else if (!diffs.empty()) {
        lbl_diff_->clear_color();
        std::string text;
        for (size_t i = 0; i < diffs.size(); ++i) {
            if (i) text += ", ";
            text += diffs[i];
        }
        lbl_diff_->set_text(text);
    }
    if (btn_diff_disc_) btn_diff_disc_->set_enabled(!busy && (!diffs.empty() || has_err));
    if (btn_diff_apply_) {
        btn_diff_apply_->set_enabled(!busy && (!diffs.empty() || has_err));
        btn_diff_apply_->set_label(i18n_->t(busy ? "Applying..." : "Apply Tuning (Root)"));
    }
    if (btn_gpu_apply_) {
        bool gpu_dirty = state_->has_pending_gpu_diffs();
        bool retry = diffs.empty() && state_->can_retry_gpu_power();
        btn_gpu_apply_->set_visible(gpu_dirty || retry || busy);
        btn_gpu_apply_->set_enabled(!busy && (gpu_dirty || retry));
        btn_gpu_apply_->set_label(i18n_->t(busy ? "Applying..." : retry ? "Retry Power" : "Apply"));
    }
}

void FullView::rebuild_presets() {
    std::string sig;
    const auto& arr = state_->presets["presets"].as_arr();
    for (const auto& p : arr) sig += p["id"].as_str() + ":" + p["name"].as_str() + "|";
    if (sig == last_presets_sig_) return;
    last_presets_sig_ = sig;

    presets_box_->clear_children();
    const ThemePalette* pal = theme_->palette_ptr();
    for (const auto& p : arr) {
        std::string pid = p["id"].as_str();
        std::string name = p["name"].as_str();
        auto* pill = presets_box_->add<Box>(pal, Orientation::Horizontal, 2.0);
        pill->set_cross_align(Align::Center);

        auto* b_apply = pill->add<Button>(pal, name, ButtonVariant::Chip);
        b_apply->set_tooltip(i18n_->t("Apply"));
        b_apply->set_on_click([this, pid]() {
            if (act_.apply_preset) act_.apply_preset(pid);
        });

        auto* b_load = pill->add<Button>(pal, "↓", ButtonVariant::Chip);
        b_load->set_tooltip(i18n_->t("Load"));
        b_load->set_on_click([this, pid]() {
            if (act_.load_preset) act_.load_preset(pid);
        });

        auto* b_del = pill->add<Button>(pal, "×", ButtonVariant::Chip);
        b_del->set_tooltip(i18n_->t("Delete"));
        b_del->set_on_click([this, pid]() {
            if (act_.delete_preset) act_.delete_preset(pid);
        });
    }
}

void FullView::rebuild_sensors() {
    std::string q = search_sensors_ ? search_sensors_->text() : "";
    std::transform(q.begin(), q.end(), q.begin(), [](unsigned char c) { return std::tolower(c); });

    struct SensorEntry {
        std::string top;
        double celsius;
    };
    std::vector<SensorEntry> items;
    std::string sig = q + "|";
    for (const auto& s : state_->telemetry["temperatures"].as_arr()) {
        std::string chip = s["chip"].as_str();
        std::string lbl = s["label"].as_str(s["channel"].as_str());
        std::string dev = s["device"].as_str();
        std::string haystack = chip + " " + lbl + " " + dev;
        std::string lower = haystack;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
        if (!q.empty() && lower.find(q) == std::string::npos) continue;
        std::string top = chip + " · " + lbl;
        sig += top + "|" + dev + ";";
        items.push_back({std::move(top), s["celsius"].as_num()});
    }

    if (sig == last_sensor_sig_ && sensor_val_lbls_.size() == items.size()) {
        for (size_t i = 0; i < items.size(); ++i) {
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%.1f °C", items[i].celsius);
            if (sensor_val_lbls_[i]->text() != buf) {
                sensor_val_lbls_[i]->set_text(buf);
            }
        }
        return;
    }

    last_sensor_sig_ = std::move(sig);
    sensor_val_lbls_.clear();
    sensors_grid_->clear_children();
    const ThemePalette* pal = theme_->palette_ptr();
    for (const auto& item : items) {
        auto* tile = sensors_grid_->add<Card>(pal, "", "", HeroTint::None, true);
        tile->set_padding(Insets(9.0, 6.0, 9.0, 6.0));
        tile->set_spacing(2.0);
        auto* t1 = tile->body()->add<Label>(pal, item.top, 11.0, false, false, true);
        t1->set_ellipsize(true);
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%.1f °C", item.celsius);
        auto* t2 = tile->body()->add<Label>(pal, buf, 12.0, true, true, false);
        sensor_val_lbls_.push_back(t2);
    }
}

void FullView::send_chassis_zone(const std::string& zid) {
    if (!act_.lighting_send) return;
    act_.lighting_send("chassis:" + zid, AppState::make_chassis_request(zid, state_->chassis_draft[zid]));
}

void FullView::sync_chassis_zone(const std::string& zid) {
    auto it = chassis_widgets_.find(zid);
    if (it == chassis_widgets_.end()) return;
    const auto& zd = state_->chassis_draft[zid];
    auto& zw = it->second;
    bool prev = syncing_;
    syncing_ = true;
    if (zw.slider_br && !zw.slider_br->is_dragging()) {
        zw.slider_br->set_value(zd.brightness, false);
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", zd.brightness);
        zw.slider_br->set_value_text(buf);
    }
    std::string active_eff = zd.brightness == 0 ? "off" : zd.effect;
    for (auto& [eid, btn] : zw.seg_eff.items) {
        btn->set_active(eid == active_eff);
    }
    if (zw.seg_spd) zw.seg_spd->set_active(std::to_string(zd.speed), false);
    if (zw.btn_color) zw.btn_color->set_hex(zd.color, false);
    for (auto& [hex, dot] : zw.swatches) {
        dot->set_active(hex == zd.color);
    }
    syncing_ = prev;
}

void FullView::rebuild_chassis_zones() {
    if (!stack_light_zone_) return;
    const auto& zones = state_->lighting["chassis_probe"]["zones"].as_arr();
    std::string stage = state_->lighting["stage"].as_str("idle");
    std::string pstatus = state_->lighting["chassis_probe"]["status"].as_str("pending");
    bool needs_auth = state_->lighting["needs_auth"].as_bool(false);
    int cap = static_cast<int>(state_->lighting["chassis_probe"]["capability"].as_int(-1));
    std::string sig = stage + "|" + pstatus + "|" + (needs_auth ? "1" : "0") + "|" + std::to_string(cap) + "|"
        + std::to_string(state_->catalog["chassis"].as_arr().size()) + "|" + (i18n_->zh ? "zh" : "en") + "|";
    for (const auto& z : zones) sig += z.as_str() + ",";
    if (sig == last_chassis_sig_) return;
    last_chassis_sig_ = sig;

    chassis_widgets_.clear();

    bool ready = (stage == "ready");
    std::vector<std::pair<std::string, const char*>> all_zones = {
        {"logo", i18n_->t("Lid Logo")},
        {"front", i18n_->t("Front Light Bar")},
        {"rear", i18n_->t("Rear Vent")}
    };
    std::vector<std::pair<std::string, std::string>> zone_tabs = {
        {"kbd", i18n_->t("Keyboard")}
    };

    const ThemePalette* pal = theme_->palette_ptr();
    bool has_rear = false;
    for (const auto& [zid, zlabel] : all_zones) {
        bool avail = false;
        for (const auto& z : zones) if (z.as_str() == zid) avail = true;
        if (zid == "rear") {
            if (!(ready && avail)) continue;
            has_rear = true;
        }
        zone_tabs.emplace_back(zid, zlabel);

        // Reuse existing StackBox page if already created (prevents stale StackBox::pages_!)
        Box* page_box = dynamic_cast<Box*>(stack_light_zone_->page(zid));
        if (!page_box) {
            auto page_owned = std::make_unique<Box>(pal, Orientation::Vertical, 6.0);
            page_box = page_owned.get();
            stack_light_zone_->add_page(zid, std::move(page_owned));
        } else {
            page_box->clear_children();
        }

        ChassisZoneWidgets zw;
        zw.box = page_box;

        auto* hdr = zw.box->add<Box>(pal, Orientation::Horizontal, 6.0);
        hdr->set_cross_align(Align::Center);
        auto* t = hdr->add<Label>(pal, zlabel, 12.0, true, false, false);
        t->set_flex_grow(1.0);
        const char* ptxt = !ready
            ? (needs_auth ? i18n_->t("Auth Needed") : i18n_->t("Disconnected"))
            : (avail ? i18n_->t("Connected") : i18n_->t("Unavailable"));
        PillKind pkind = (ready && avail) ? PillKind::Good : (!ready && needs_auth ? PillKind::Warn : PillKind::Muted);
        zw.pill = hdr->add<Pill>(pal, ptxt, pkind);

        zw.ctrl_box = zw.box->add<Box>(pal, Orientation::Vertical, 6.0);
        zw.ctrl_box->set_enabled(ready && avail);

        auto& zd_init = state_->chassis_draft[zid];
        zw.slider_br = zw.ctrl_box->add<CapsuleSlider>(pal, i18n_->t("Brightness"), 0.0, 100.0, 1.0, CapsuleTone::Accent);
        zw.slider_br->set_value(zd_init.brightness, false);
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", zd_init.brightness);
        zw.slider_br->set_value_text(buf);
        zw.slider_br->set_on_change([this, zid](double v) {
            int br = static_cast<int>(std::llround(v));
            auto it = chassis_widgets_.find(zid);
            if (it != chassis_widgets_.end() && it->second.slider_br) {
                char b[16];
                std::snprintf(b, sizeof(b), "%d%%", br);
                it->second.slider_br->set_value_text(b);
            }
            if (syncing_) return;
            auto& zd = state_->chassis_draft[zid];
            zd.set_brightness(br);
            if (it != chassis_widgets_.end()) {
                bool prev = syncing_;
                syncing_ = true;
                std::string eff = zd.brightness == 0 ? "off" : zd.effect;
                for (auto& [eid, btn] : it->second.seg_eff.items) {
                    btn->set_active(eid == eff);
                }
                syncing_ = prev;
            }
            send_chassis_zone(zid);
        });

        std::vector<std::pair<std::string, std::string>> effs;
        for (const auto& e : state_->catalog["chassis"].as_arr()) {
            effs.emplace_back(e["id"].as_str(), i18n_->zh ? e["label_zh"].as_str() : e["label"].as_str());
        }
        zw.seg_eff.box = zw.ctrl_box->add<WrapBox>(pal, 4.0, 4.0);
        sync_chip_group(zw.seg_eff, effs, zd_init.brightness == 0 ? "off" : zd_init.effect,
                        [this, zid](const std::string& eid) {
                            state_->chassis_draft[zid].set_effect(eid);
                            sync_chassis_zone(zid);
                            send_chassis_zone(zid);
                        });

        auto spd_owned = std::make_unique<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"8", i18n_->t("Slow")}, {"5", i18n_->t("Medium")}, {"2", i18n_->t("Fast")}
        }, true, true);
        zw.seg_spd = add_kv_row(zw.ctrl_box, pal, i18n_->t("Speed"), std::move(spd_owned));
        zw.seg_spd->set_active(std::to_string(zd_init.speed), false);
        zw.seg_spd->set_on_change([this, zid](const std::string& sid) {
            if (syncing_) return;
            state_->chassis_draft[zid].speed = std::atoi(sid.c_str());
            send_chassis_zone(zid);
        });

        auto color_flow_owned = std::make_unique<WrapBox>(pal, 5.0, 4.0);
        auto* color_flow = color_flow_owned.get();
        for (const char* hex : RGB_SWATCHES) {
            auto* dot = color_flow->add<Button>(pal, "", ButtonVariant::Swatch);
            dot->set_swatch_color(parse_hex_color(hex));
            std::string h(hex);
            dot->set_on_click([this, zid, h]() {
                state_->chassis_draft[zid].set_color(h);
                sync_chassis_zone(zid);
                send_chassis_zone(zid);
            });
            zw.swatches.emplace_back(h, dot);
        }
        zw.btn_color = color_flow->add<ColorButton>(pal, zd_init.color);
        zw.btn_color->set_on_change([this, zid](const std::string& hex) {
            if (syncing_) return;
            state_->chassis_draft[zid].set_color(hex);
            sync_chassis_zone(zid);
            send_chassis_zone(zid);
        });
        add_kv_row(zw.ctrl_box, pal, i18n_->t("Color"), std::move(color_flow_owned));

        if (ready && !avail) {
            zw.ctrl_box->set_visible(false);
            std::string note = i18n_->t("Not exposed by hardware");
            if (cap >= 0) note += " (cap " + std::to_string(cap) + ")";
            zw.note_lbl = zw.box->add<Label>(pal, note, 11.5, false, false, true);
            zw.note_lbl->set_wrap(true);
        }

        chassis_widgets_.emplace(zid, std::move(zw));
    }

    // Hide rear page if rear is no longer present
    if (Widget* rear_pg = stack_light_zone_->page("rear"); rear_pg && !has_rear) {
        rear_pg->set_visible(false);
    } else if (Widget* rear_pg = stack_light_zone_->page("rear"); rear_pg && has_rear) {
        rear_pg->set_visible(true);
    }

    if (active_light_zone_ == "rear" && !has_rear) active_light_zone_ = "kbd";
    seg_light_zone_->set_options(zone_tabs, active_light_zone_);
    stack_light_zone_->set_active(active_light_zone_);
}

void FullView::redraw_charts() {
    ring_cpu_->queue_redraw();
    ring_cpu_load_->queue_redraw();
    ring_gpu_->queue_redraw();
    ring_fan_->queue_redraw();
    chart_cpu_temp_->queue_redraw();
    chart_cpu_load_->queue_redraw();
    chart_gpu_util_->queue_redraw();
    chart_power_w_->queue_redraw();
    fan_curve_->queue_redraw();
    cooler_curve_->queue_redraw();
}

void FullView::refresh() {
    syncing_ = true;
    char buf[256];

    // Overview Hero Bento Rings & Sparklines
    auto ct = state_->cpu_temp();
    double cmhz = state_->telemetry["cpu_mhz"].as_num(0);
    if (ct) {
        std::snprintf(buf, sizeof(buf), "%.0f°", *ct);
        std::string col = *ct >= 85.0 ? "#FF453A" : (*ct >= 72.0 ? "#FF9F0A" : theme_->palette().accent);
        ring_cpu_->set_value(std::clamp((*ct - 20.0) / 80.0, 0.05, 1.0), buf, col);
        std::snprintf(buf, sizeof(buf), "%.1f °C", *ct);
    } else {
        ring_cpu_->set_value(0.0, "—", theme_->palette().accent);
        std::snprintf(buf, sizeof(buf), "— °C");
    }
    lbl_cpu_hero_->set_text(buf);
    std::snprintf(buf, sizeof(buf), "%.2f GHz · %s",
                  cmhz / 1000.0,
                  state_->telemetry["model"]["product_name"].as_str("CPU").c_str());
    lbl_cpu_sub_->set_text(buf);

    double load_v = state_->cpu_load.value_or(0.0);
    if (state_->cpu_load) {
        std::snprintf(buf, sizeof(buf), "%.0f%%", load_v);
        ring_cpu_load_->set_value(load_v / 100.0, buf, "#30D158");
    } else {
        ring_cpu_load_->set_value(0.0, "—", "#30D158");
        std::snprintf(buf, sizeof(buf), "—%%");
    }
    lbl_cpu_load_hero_->set_text(buf);
    const auto& mem = state_->telemetry["memory"];
    if (!mem.is_null()) {
        double tot = mem["total_kib"].as_num() / 1048576.0;
        double avail = mem["available_kib"].as_num() / 1048576.0;
        std::snprintf(buf, sizeof(buf), "RAM %.1f/%.0f GiB (%lld%%)", tot - avail, tot,
                      static_cast<long long>(mem["used_percent"].as_int()));
        lbl_mem_sub_->set_text(buf);
    }

    std::string gpu_rt = state_->telemetry["nvidia_runtime"].as_str("unknown");
    if (state_->gpu_draft.temp_c) {
        std::snprintf(buf, sizeof(buf), "%.0f°", *state_->gpu_draft.temp_c);
        double u = state_->gpu_draft.util.value_or(0.0) / 100.0;
        ring_gpu_->set_value(std::max(0.08, u > 0 ? u : (*state_->gpu_draft.temp_c / 95.0)), buf, "#FF9F0A");
        if (state_->gpu_draft.power_draw_w) {
            std::snprintf(buf, sizeof(buf), "%.0f °C · %.0f%% · %.1f W", *state_->gpu_draft.temp_c,
                          state_->gpu_draft.util.value_or(0), *state_->gpu_draft.power_draw_w);
        } else {
            std::snprintf(buf, sizeof(buf), "%.0f °C · %.0f%%", *state_->gpu_draft.temp_c,
                          state_->gpu_draft.util.value_or(0));
        }
    } else {
        ring_gpu_->set_value(gpu_rt == "active" ? 0.3 : 0.0,
                             gpu_rt == "active" ? "ON" : "OFF",
                             gpu_rt == "active" ? "#30D158" : "#6E6E73");
        std::snprintf(buf, sizeof(buf), "%s", gpu_rt.c_str());
    }
    lbl_gpu_hero_->set_text(buf);
    if (state_->gpu_draft.mem_used_mib && state_->gpu_draft.mem_total_mib) {
        std::snprintf(buf, sizeof(buf), "%s · %.0f/%.0f MiB", state_->gpu_draft.name.c_str(),
                      *state_->gpu_draft.mem_used_mib, *state_->gpu_draft.mem_total_mib);
    } else {
        std::snprintf(buf, sizeof(buf), "dGPU: %s", gpu_rt.c_str());
    }
    lbl_gpu_sub_->set_text(buf);
    sw_gpu_poll_->set_active(state_->prefs["gpu_poll"].as_bool(), false);

    const auto& fan_act = state_->selected_active_fan();
    std::string fan_k = fan_act.is_obj() ? fan_act["kind"].as_str("auto") : "auto";
    if (auto* status = state_->fan_restore_status()) fan_k = i18n_->t(status);
    int fan_d = static_cast<int>(fan_act["duty"].as_int(state_->live_fan_duty()));
    std::snprintf(buf, sizeof(buf), "%d%%", fan_d);
    ring_fan_->set_value(fan_d / 100.0, buf, "#32D4FF");
    bool cooler_ok = state_->cooler["connected"].as_bool();
    std::snprintf(buf, sizeof(buf), "%s · %d%%%s", fan_k.c_str(), fan_d, cooler_ok ? " · BLE" : "");
    lbl_cool_hero_->set_text(buf);

    const auto& bats = state_->telemetry["batteries"].as_arr();
    if (!bats.empty()) {
        auto dw = bats[0]["discharge_watts"].opt_num();
        double health = bats[0]["health_percent"].as_num(100);
        int bp = static_cast<int>(bats[0]["percent"].as_int());
        if (dw) std::snprintf(buf, sizeof(buf), "Bat %d%% · %.1f W · %.0f%%", bp, *dw, health);
        else std::snprintf(buf, sizeof(buf), "Bat %d%% · %s · %.0f%%", bp,
                           bats[0]["status"].as_str("AC").c_str(), health);
        lbl_bat_sub_->set_text(buf);
    }
    std::string usbc_str = "USB-C:";
    for (const auto& port : state_->telemetry["usb_c_ports"].as_arr()) {
        usbc_str += " " + port["name"].as_str() + "(" +
                    (port["connected"].as_bool() ? port["power_role"].as_str("on") : "off") + ")";
    }
    lbl_usbc_->set_text(usbc_str);

    chart_cpu_temp_->update(state_->cpu_temp_hist);
    chart_cpu_load_->update(state_->cpu_load_hist, "#30D158");
    chart_gpu_util_->update(state_->gpu_util_hist, "#FF9F0A");
    chart_power_w_->update(state_->power_w_hist, "#32D4FF");

    rebuild_sensors();
    rebuild_presets();

    // CPU Scope dropdown (once populated)
    if (scope_ids_.empty() && !state_->cpu_draft.empty()) {
        scope_ids_.push_back("all");
        std::vector<std::pair<std::string, std::string>> items;
        items.emplace_back("all", std::string(i18n_->t("All Policies")) + " (" + std::to_string(state_->cpu_draft.size()) + ")");
        for (const auto& p : state_->cpu_draft) {
            scope_ids_.push_back(p.id);
            items.emplace_back(p.id, p.id + " · CPU " + p.cpus);
        }
        drop_cpu_scope_->set_items(items);
        drop_cpu_scope_->set_selected(state_->cpu_scope, false);
    }

    // Active policy in draft
    if (!state_->cpu_draft.empty()) {
        const PolicyState* active = &state_->cpu_draft[0];
        if (state_->cpu_scope != "all") {
            for (const auto& p : state_->cpu_draft) {
                if (p.id == state_->cpu_scope) { active = &p; break; }
            }
        }
        sw_cpu_boost_->set_active(active->boost, false);
        slider_cpu_min_->set_range(active->bound_min_mhz, active->bound_max_mhz, 50.0);
        slider_cpu_max_->set_range(active->bound_min_mhz, active->bound_max_mhz, 50.0);
        if (!slider_cpu_min_->is_dragging()) {
            slider_cpu_min_->set_value(active->min_mhz, false);
            std::snprintf(buf, sizeof(buf), "%d MHz", active->min_mhz);
            slider_cpu_min_->set_value_text(buf);
        }
        if (!slider_cpu_max_->is_dragging()) {
            slider_cpu_max_->set_value(active->max_mhz, false);
            std::snprintf(buf, sizeof(buf), "%d MHz", active->max_mhz);
            slider_cpu_max_->set_value_text(buf);
        }

        std::vector<std::pair<std::string, std::string>> govs, epps;
        for (const auto& g : active->avail_govs) govs.emplace_back(g, g);
        for (const auto& e : active->avail_epps) epps.emplace_back(e, e);
        sync_chip_group(seg_gov_, govs, active->governor, [this](const std::string& sid) {
            for (auto& p : state_->cpu_draft) {
                if (state_->cpu_scope == "all" || state_->cpu_scope == p.id) p.governor = sid;
            }
            refresh_diff_bar();
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });
        sync_chip_group(seg_epp_, epps, active->epp, [this](const std::string& sid) {
            for (auto& p : state_->cpu_draft) {
                if (state_->cpu_scope == "all" || state_->cpu_scope == p.id) p.epp = sid;
            }
            refresh_diff_bar();
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });
    }
    if (row_amd_pstate_) row_amd_pstate_->set_visible(state_->amd_pstate_available);
    if (row_dyn_epp_) row_dyn_epp_->set_visible(state_->dynamic_epp_available);
    if (state_->amd_pstate_available) {
        for (auto& [aid, ab] : seg_amd_pstate_.items) {
            ab->set_active(aid == state_->amd_status_draft);
        }
    }
    if (entry_dyn_epp_ && (!entry_dyn_epp_->focused() && entry_dyn_epp_->text() != state_->dynamic_epp_draft)) {
        entry_dyn_epp_->set_text(state_->dynamic_epp_draft, false);
    }

    // SMU
    bool smu_avail = state_->tuning["smu"]["available"].as_bool();
    const bool rapl = state_->cpu_power.rapl;
    cpu_power_label_->set_text(i18n_->t(rapl ? "CPU Power" : "AMD SMU Power"));
    pill_smu_->set_pill(rapl ? "RAPL" : smu_avail ?
                        (state_->smu_live.enabled ? "Applied (Boot)" : "Write-Only") : "Unavailable",
                        rapl || smu_avail ? PillKind::Good : PillKind::Warn);
    sw_smu_en_->set_visible(!rapl);
    sw_smu_en_->set_enabled(smu_avail);
    sw_smu_en_->set_active(state_->smu_draft.enabled, false);
    const bool smu_on = smu_avail && state_->smu_draft.enabled;
    static constexpr const char* native[] = {"PL1 · Sustained", "PL2 · Short", "PL Peak · PL4"};
    static constexpr const char* amd[] = {"PL1 · STAPM", "PL2 · Slow PPT", "PL Peak · Fast PPT"};
    for (size_t i = 0; i < cpu_power_sliders_.size(); ++i) {
        const auto& limit = state_->cpu_power.limits[i];
        auto* slider = cpu_power_sliders_[i];
        slider->set_title(i18n_->t(rapl ? native[i] : amd[i]));
        slider->set_enabled(!state_->tuning_busy && (rapl ? limit.index >= 0 : smu_on)
                            && limit.min_mw < limit.max_mw);
        if (slider->is_dragging()) continue;
        slider->set_range(limit.min_mw / 1000.0, limit.max_mw / 1000.0, 0.1);
        if (limit.draft) {
            slider->set_value(*limit.draft / 1000.0, false);
            std::snprintf(buf, sizeof(buf), "%.1f W", *limit.draft / 1000.0);
            slider->set_value_text(buf);
        } else {
            slider->set_unset();
        }
    }
    auto sync_smu_sl = [&](CapsuleSlider* sl, int val, const char* fmt) {
        sl->set_visible(!rapl);
        sl->set_enabled(smu_on && !rapl);
        if (!sl->is_dragging()) {
            sl->set_value(val, false);
            std::snprintf(buf, sizeof(buf), fmt, val);
            sl->set_value_text(buf);
        }
    };
    sync_smu_sl(slider_smu_stime_,  state_->smu_draft.stapm_time, "%d s");
    sync_smu_sl(slider_smu_sltime_, state_->smu_draft.slow_time,  "%d s");
    sync_smu_sl(slider_smu_tctl_,   state_->smu_draft.tctl_temp,  "%d °C");

    // GPU Tuning
    const auto& gd = state_->gpu_draft;
    pill_gpu_tun_->set_pill(gd.available ? gd.name : i18n_->t("Unavailable"),
                            gd.available ? PillKind::Good : PillKind::Warn);
    slider_gpu_pl_->set_enabled(gd.available);
    sw_gpu_persist_->set_enabled(gd.available);
    sw_gpu_lock_->set_enabled(gd.available);
    slider_gpu_cmin_->set_enabled(gd.available);
    slider_gpu_cmax_->set_enabled(gd.available);
    if (seg_gpu_mem_.box) seg_gpu_mem_.box->set_enabled(gd.available);
    if (gd.available) {
        if (lbl_gpu_live_info_) {
            std::string info;
            if (gd.power_draw_w) {
                std::snprintf(buf, sizeof(buf), i18n_->zh ? "内核实时 %.1f W" : "Live %.1f W", *gd.power_draw_w);
                info += buf;
            }
            if (gd.enforced_power_limit_w) {
                std::snprintf(buf, sizeof(buf), i18n_->zh ? "%s硬件上限 %.0f W" : "%sHW Cap %.0f W",
                              info.empty() ? "" : " / ", *gd.enforced_power_limit_w);
                info += buf;
            }
            if (gd.sm_clock_mhz) {
                std::snprintf(buf, sizeof(buf), "%sSM %.0f MHz", info.empty() ? "" : " · ", *gd.sm_clock_mhz);
                info += buf;
            }
            if (gd.mem_clock_mhz) {
                std::snprintf(buf, sizeof(buf), "%sMem %.0f MHz", info.empty() ? "" : " · ", *gd.mem_clock_mhz);
                info += buf;
            }
            lbl_gpu_live_info_->set_text(info);
            lbl_gpu_live_info_->set_visible(!info.empty());
        }
        slider_gpu_pl_->set_range(gd.power_min_w, gd.power_max_w, 1.0);
        if (!slider_gpu_pl_->is_dragging()) {
            slider_gpu_pl_->set_value(gd.power_w, false);
            std::snprintf(buf, sizeof(buf), "%d W", gd.power_w);
            slider_gpu_pl_->set_value_text(buf);
        }
        sw_gpu_persist_->set_active(gd.persistence, false);
        sw_gpu_lock_->set_active(gd.lock_core, false);
        slider_gpu_cmin_->set_range(210.0, gd.sm_max_mhz, 15.0);
        slider_gpu_cmax_->set_range(210.0, gd.sm_max_mhz, 15.0);
        if (!slider_gpu_cmin_->is_dragging()) {
            slider_gpu_cmin_->set_value(gd.lock_min_mhz, false);
            std::snprintf(buf, sizeof(buf), "%d MHz", gd.lock_min_mhz);
            slider_gpu_cmin_->set_value_text(buf);
        }
        if (!slider_gpu_cmax_->is_dragging()) {
            slider_gpu_cmax_->set_value(gd.lock_max_mhz, false);
            std::snprintf(buf, sizeof(buf), "%d MHz", gd.lock_max_mhz);
            slider_gpu_cmax_->set_value_text(buf);
        }

        std::vector<std::pair<std::string, std::string>> mem_opts = {{"0", i18n_->t("Auto")}};
        for (int c : gd.supported_mem) mem_opts.emplace_back(std::to_string(c), std::to_string(c));
        sync_chip_group(seg_gpu_mem_, mem_opts, std::to_string(gd.mem_lock_mhz), [this](const std::string& sid) {
            state_->gpu_draft.mem_lock_mhz = std::atoi(sid.c_str());
            refresh_diff_bar();
            refresh();
        });
        lbl_gpu_mem_note_->set_text(gd.supported_mem.empty()
                                        ? (i18n_->zh ? "驱动暂未返回可用显存频率档位" : "Memory clock caps unavailable from driver")
                                        : "");
    } else if (lbl_gpu_live_info_) {
        lbl_gpu_live_info_->set_visible(false);
    }

    refresh_diff_bar();

    // AMD PBO & Per-Core Curve Optimizer
    {
        auto& pd = state_->pbo_draft;
        int ncores = std::clamp(pd.physical_cores, 1, 64);
        if (static_cast<int>(pd.per_core_co.size()) != ncores) {
            pd.per_core_co.resize(ncores, pd.all_co);
        }

        std::vector<int> base_co;
        bool has_base = pbo_baseline_co(*state_, ncores, base_co);
        bool co_dirty = has_base ? (pd.co_loaded && pd.per_core_co != base_co) : pd.co_loaded;

        bool can_pbo = pd.available && !pd.busy;
        if (btn_pbo_read_) {
            btn_pbo_read_->set_enabled(can_pbo);
            btn_pbo_read_->set_label(pd.busy ? i18n_->t("Reading...") : i18n_->t("Read"));
        }
        if (btn_pbo_discard_) {
            btn_pbo_discard_->set_enabled(co_dirty && !pd.busy);
        }
        if (btn_pbo_apply_) {
            btn_pbo_apply_->set_enabled(can_pbo);
        }

        int uniform_val = 0;
        bool all_same = pd.uniform_co(uniform_val);
        int shown_co = pd.co_loaded ? (all_same ? uniform_val : pd.per_core_co[0]) : 0;

        char pbuf[96];
        const char* cn = pd.codename.empty() ? "SMU" : pd.codename.c_str();
        if (!pd.available) {
            pill_pbo_->set_pill(i18n_->t("Unavailable"), PillKind::Warn);
        } else if (!pd.co_loaded) {
            std::snprintf(pbuf, sizeof(pbuf), "%s · %dC · %s", cn, ncores, i18n_->t("Unread"));
            pill_pbo_->set_pill(pbuf, PillKind::Muted);
        } else if (co_dirty) {
            std::snprintf(pbuf, sizeof(pbuf), "%s · %dC · %s", cn, ncores, i18n_->t("Edited"));
            pill_pbo_->set_pill(pbuf, PillKind::Warn);
        } else {
            const char* rw = pd.co_readable.has_value()
                ? (*pd.co_readable ? " · R/W" : " · Write-Only")
                : "";
            std::snprintf(pbuf, sizeof(pbuf), "%s · %d Cores%s", cn, ncores, rw);
            pill_pbo_->set_pill(pbuf, PillKind::Good);
        }

        const ThemePalette* pal = theme_->palette_ptr();
        if (last_pbo_core_count_ != ncores) {
            last_pbo_core_count_ = ncores;
            pbo_multi_mode_ = false;
            pbo_core_selected_.clear();
            pbo_ccd_groups_.clear();
            pbo_core_tiles_.clear();
            pbo_ccds_box_->clear_children();

            int num_ccds = std::max(1, (ncores + 7) / 8);
            for (int d = 0; d < num_ccds; ++d) {
                int start = d * 8;
                int end = std::min(ncores, start + 8);
                auto* ccd_blk = pbo_ccds_box_->add<Box>(pal, Orientation::Vertical, 4.0);

                auto* hdr = ccd_blk->add<Box>(pal, Orientation::Horizontal, 4.0);
                hdr->set_cross_align(Align::Center);

                PboCcdGroup grp;
                char tbuf[32];
                std::snprintf(tbuf, sizeof(tbuf), "CCD%d · C%d-C%d", d, start, end - 1);
                grp.lbl_title = hdr->add<Label>(pal, tbuf, 11.0, true, false, true);
                grp.lbl_title->set_flex_grow(1.0);
                grp.lbl_title->set_ellipsize(true);

                char dbuf[16];
                std::snprintf(dbuf, sizeof(dbuf), "CCD%d", d);
                grp.btn_toggle = hdr->add<Button>(pal, dbuf, ButtonVariant::Chip);
                grp.btn_toggle->set_visible(false);
                grp.btn_toggle->set_on_click([this, start, end]() {
                    if (!pbo_multi_mode_) return;
                    if (static_cast<int>(pbo_core_selected_.size()) < end) {
                        pbo_core_selected_.resize(pbo_core_tiles_.size(), false);
                    }
                    bool all_sel = true;
                    for (int c = start; c < end; ++c) {
                        if (!pbo_core_selected_[c]) { all_sel = false; break; }
                    }
                    for (int c = start; c < end; ++c) {
                        pbo_core_selected_[c] = !all_sel;
                    }
                    refresh();
                });

                grp.lbl_sel = hdr->add<Label>(pal, "", 11.0, false, true, true);
                grp.lbl_sel->set_flex_grow(1.0);
                grp.lbl_sel->set_visible(false);

                grp.btn_reset = hdr->add<Button>(pal, "↻", ButtonVariant::Chip);
                grp.btn_reset->set_on_click([this, start, end]() {
                    int n = std::clamp(state_->pbo_draft.physical_cores, 1, 64);
                    std::vector<int> base;
                    bool has_b = pbo_baseline_co(*state_, n, base);
                    if (static_cast<int>(state_->pbo_draft.per_core_co.size()) != n) {
                        state_->pbo_draft.per_core_co.assign(n, 0);
                    }
                    for (int c = start; c < end && c < n; ++c) {
                        state_->pbo_draft.per_core_co[c] = has_b ? base[c] : 0;
                    }
                    if (has_b) state_->pbo_draft.co_loaded = true;
                    refresh();
                });

                auto shift_ccd = [this, start, end](int delta) {
                    int n = std::clamp(state_->pbo_draft.physical_cores, 1, 64);
                    state_->pbo_draft.co_loaded = true;
                    if (static_cast<int>(state_->pbo_draft.per_core_co.size()) != n) {
                        state_->pbo_draft.per_core_co.assign(n, 0);
                    }
                    for (int c = start; c < end && c < n; ++c) {
                        state_->pbo_draft.per_core_co[c] = std::clamp(state_->pbo_draft.per_core_co[c] + delta, -50, 30);
                    }
                    refresh();
                };
                grp.btn_dec = hdr->add<Button>(pal, "-", ButtonVariant::Chip);
                grp.btn_dec->set_on_click([shift_ccd]() { shift_ccd(-1); });
                grp.btn_inc = hdr->add<Button>(pal, "+", ButtonVariant::Chip);
                grp.btn_inc->set_on_click([shift_ccd]() { shift_ccd(1); });

                pbo_ccd_groups_.push_back(grp);

                auto* grid = ccd_blk->add<ResponsiveGrid>(pal, 8, 28.0, 3.0, 3.0, false);
                grid->set_fixed_cols(8);
                for (int c = start; c < end; ++c) {
                    char clbl[16];
                    std::snprintf(clbl, sizeof(clbl), "C%d", c);
                    auto* tile = grid->add<Button>(pal, clbl, ButtonVariant::Tile);
                    tile->set_subtitle("—");
                    tile->set_on_click([this, tile, c]() {
                        if (pbo_multi_mode_) {
                            if (c >= 0 && c < static_cast<int>(pbo_core_selected_.size())) {
                                pbo_core_selected_[c] = !pbo_core_selected_[c];
                                refresh();
                            }
                            return;
                        }
                        if (auto* r = tile->root()) {
                            int cur = state_->pbo_draft.co_loaded && c < static_cast<int>(state_->pbo_draft.per_core_co.size())
                                ? state_->pbo_draft.per_core_co[c] : 0;
                            r->show_pbo_popup(tile, c, cur, [this, c](int val) {
                                state_->pbo_draft.co_loaded = true;
                                if (c >= 0 && c < static_cast<int>(state_->pbo_draft.per_core_co.size())) {
                                    state_->pbo_draft.per_core_co[c] = val;
                                }
                                refresh();
                            });
                        }
                    });
                    pbo_core_tiles_.push_back(tile);
                }
            }
        }

        if (pbo_multi_mode_ && static_cast<int>(pbo_core_selected_.size()) != ncores) {
            pbo_core_selected_.resize(ncores, false);
        }
        int sel_cnt = 0;
        if (pbo_multi_mode_) {
            for (bool s : pbo_core_selected_) {
                if (s) ++sel_cnt;
            }
        }

        if (lbl_pbo_co_row_) {
            if (pbo_multi_mode_) {
                char sbuf[40];
                std::snprintf(sbuf, sizeof(sbuf), "%s: %d", i18n_->t("Selected"), sel_cnt);
                lbl_pbo_co_row_->set_text(sbuf);
            } else {
                lbl_pbo_co_row_->set_text(i18n_->t("All-Core CO"));
            }
        }
        if (btn_pbo_set_all_) btn_pbo_set_all_->set_visible(!pbo_multi_mode_);
        if (btn_pbo_multi_) btn_pbo_multi_->set_visible(!pbo_multi_mode_);
        if (btn_pbo_confirm_) {
            btn_pbo_confirm_->set_visible(pbo_multi_mode_);
            btn_pbo_confirm_->set_enabled(pbo_multi_mode_ && sel_cnt > 0 && !pd.busy);
        }
        if (btn_pbo_cancel_) btn_pbo_cancel_->set_visible(pbo_multi_mode_);
        if (pbo_multi_bar_) pbo_multi_bar_->set_visible(pbo_multi_mode_);

        std::string co_sig = pd.co_loaded ? "1:" : "0:";
        for (int v : pd.per_core_co) co_sig += std::to_string(v) + ",";

        if (pbo_multi_mode_) {
            spin_pbo_all_co_->set_value(pbo_multi_val_, false);
            for (auto& [cv, cb] : pbo_co_chips_) {
                cb->set_active(cv == pbo_multi_val_);
            }
        } else {
            if (co_sig != last_pbo_co_sig_) {
                last_pbo_co_sig_ = co_sig;
                spin_pbo_all_co_->set_value(shown_co, false);
            }
            for (auto& [cv, cb] : pbo_co_chips_) {
                cb->set_active(all_same && cv == uniform_val);
            }
        }

        sw_pbo_fmax_->set_active(pd.apply_fmax, false);
        spin_pbo_fmax_->set_enabled(pd.apply_fmax);
        spin_pbo_fmax_->set_value(pd.fmax_mhz, false);

        sw_pbo_scalar_->set_active(pd.apply_scalar, false);
        spin_pbo_scalar_->set_enabled(pd.apply_scalar);
        spin_pbo_scalar_->set_value(pd.scalar, false);

        sw_pbo_limits_->set_active(pd.apply_limits, false);
        for (Stepper* sp : {spin_pbo_ppt_, spin_pbo_tdc_, spin_pbo_edc_, spin_pbo_chtc_}) {
            sp->set_enabled(pd.apply_limits);
        }
        spin_pbo_ppt_->set_value(pd.ppt_w, false);
        spin_pbo_tdc_->set_value(pd.tdc_a, false);
        spin_pbo_edc_->set_value(pd.edc_a, false);
        spin_pbo_chtc_->set_value(pd.chtc_c, false);

        for (int d = 0; d < static_cast<int>(pbo_ccd_groups_.size()); ++d) {
            auto& grp = pbo_ccd_groups_[d];
            int start = d * 8;
            int end = std::min(ncores, start + 8);
            int ccd_len = std::max(0, end - start);
            int ccd_sel = 0;
            if (pbo_multi_mode_) {
                for (int c = start; c < end && c < static_cast<int>(pbo_core_selected_.size()); ++c) {
                    if (pbo_core_selected_[c]) ++ccd_sel;
                }
            }
            grp.lbl_title->set_visible(!pbo_multi_mode_);
            grp.btn_reset->set_visible(!pbo_multi_mode_);
            grp.btn_dec->set_visible(!pbo_multi_mode_);
            grp.btn_inc->set_visible(!pbo_multi_mode_);
            grp.btn_toggle->set_visible(pbo_multi_mode_);
            grp.btn_toggle->set_active(pbo_multi_mode_ && ccd_len > 0 && ccd_sel == ccd_len);
            grp.lbl_sel->set_visible(pbo_multi_mode_);
            if (pbo_multi_mode_) {
                char cbuf[24];
                std::snprintf(cbuf, sizeof(cbuf), "%d/%d", ccd_sel, ccd_len);
                grp.lbl_sel->set_text(cbuf);
            }
        }

        for (int c = 0; c < ncores && c < static_cast<int>(pbo_core_tiles_.size()); ++c) {
            int v = pd.co_loaded ? pd.per_core_co[c] : 0;
            pbo_core_tiles_[c]->set_subtitle(pd.co_loaded ? std::to_string(v) : "—");
            bool sel = pbo_multi_mode_ && c < static_cast<int>(pbo_core_selected_.size()) && pbo_core_selected_[c];
            if (sel) {
                pbo_core_tiles_[c]->clear_custom_colors();
                pbo_core_tiles_[c]->set_active(true);
            } else {
                pbo_core_tiles_[c]->set_active(false);
                auto [bg, br] = co_tile_colors(*pal, v, pd.co_loaded);
                pbo_core_tiles_[c]->set_custom_colors(bg, br);
            }
        }
    }

    // Built-in Fans
    std::string fmode = state_->fan_mode.empty() ? "auto" : state_->fan_mode;
    seg_fan_mode_->set_options(fan_mode_options(*state_, *i18n_), fmode);
    seg_fan_mode_->set_tooltip(state_->fan_channel.rfind("tuxedo/", 0) == 0
        ? i18n_->t("Software Auto uses the Balanced curve for this fan. BIOS Auto returns both fans to firmware.") : "");
    seg_fan_src_->set_active(state_->fan_source, false);
    int live_duty = state_->live_fan_duty();
    if (auto* status = state_->fan_restore_status()) {
        pill_fan_->set_pill(i18n_->t(status), state_->fan["restore_failed"].as_bool() ? PillKind::Danger : PillKind::Warn);
    } else if (!state_->fan_mode_confirmed() && state_->fan["available"].as_bool()) {
        std::snprintf(buf, sizeof(buf), "%s · %s", fan_mode_label(fmode, *i18n_), i18n_->t("Applying..."));
        pill_fan_->set_pill(buf, PillKind::Warn);
    } else {
        int fduty = (fmode == "manual") ? state_->fan_manual_duty : live_duty;
        std::snprintf(buf, sizeof(buf), "%s · %d%%", fan_mode_label(fmode, *i18n_), fduty);
        pill_fan_->set_pill(buf, fmode == "auto" ? PillKind::Muted : PillKind::Good);
    }

    std::vector<std::pair<std::string, std::string>> fan_chans;
    std::string fcsig;
    for (const auto& ch : state_->fan["channels"].as_arr()) {
        std::string cid = ch["id"].as_str();
        std::string clbl = ch["label"].as_str(cid);
        if (state_->fan_channel.empty()) state_->fan_channel = cid;
        fan_chans.emplace_back(cid, clbl);
        fcsig += cid + ":" + clbl + "|";
    }
    if (fcsig != last_fan_chan_sig_) {
        last_fan_chan_sig_ = fcsig;
        seg_fan_chan_->set_options(fan_chans, state_->fan_channel);
    } else {
        seg_fan_chan_->set_active(state_->fan_channel, false);
    }

    auto fan_live_t = state_->fan_curve_temp();
    fan_curve_->set_data(state_->fan_points, fan_live_t, false);
    int fsel = fan_curve_->selected();
    if (fsel >= 0 && fsel < static_cast<int>(state_->fan_points.size())) {
        spin_fan_c_->set_value(state_->fan_points[fsel].c, false);
        spin_fan_d_->set_value(state_->fan_points[fsel].duty, false);
    }
    if (!slider_fan_manual_->is_dragging()) {
        slider_fan_manual_->set_value(state_->fan_manual_duty, false);
        std::snprintf(buf, sizeof(buf), "%d%%", state_->fan_manual_duty);
        slider_fan_manual_->set_value_text(buf);
    }

    if (!state_->fan_ec_config.empty() && entry_ec_->text().empty() && !entry_ec_->focused()) {
        entry_ec_->set_text(state_->fan_ec_config, false);
    }
    if (state_->fan["hex"].is_str()) {
        txt_ec_hex_->set_text(state_->fan["hex"].as_str());
    }
    lbl_ec_note_->set_text(state_->fan["note"].as_str());

    // Cooler
    bool c_conn = state_->cooler["connected"].as_bool();
    auto meter = state_->cooler["meter"].opt_int();
    btn_cooler_conn_->set_label(c_conn ? i18n_->t("Disconnect") : i18n_->t("Connect"));
    if (!c_conn) pill_cooler_->set_pill(i18n_->t("Disconnected"), PillKind::Muted);
    else if (meter == 1 || meter == 2) pill_cooler_->set_pill(i18n_->t("Flow Normal"), PillKind::Good);
    else if (meter == 0) pill_cooler_->set_pill(i18n_->t("No Flow"), PillKind::Warn);
    else pill_cooler_->set_pill(i18n_->t("Waiting Flow"), PillKind::Muted);
    lbl_cooler_fw_->set_text(state_->cooler["firmware"].as_str());
    sw_cooler_auto_->set_active(state_->prefs["cooler_auto_reconnect"].as_bool(true), false);

    const auto& cdevs = state_->cooler["devices"].as_obj();
    bool cdevs_changed = (cdevs.size() != cooler_dev_paths_.size());
    if (!cdevs_changed) {
        size_t idx = 0;
        for (const auto& [path, _] : cdevs) {
            if (cooler_dev_paths_[idx++] != path) {
                cdevs_changed = true;
                break;
            }
        }
    }
    if (cdevs_changed) {
        cooler_dev_paths_.clear();
        std::vector<std::pair<std::string, std::string>> items;
        for (const auto& [path, dev] : cdevs) {
            cooler_dev_paths_.push_back(path);
            items.emplace_back(path, dev["name"].as_str());
        }
        drop_cooler_dev_->set_items(items);
    }

    seg_cooler_pump_.box->set_enabled(c_conn);
    slider_pump_pwm_->set_enabled(c_conn);
    bool flow_blocked = (meter == 0);
    seg_cooler_fan_mode_->set_enabled(c_conn && !flow_blocked);
    slider_cooler_fan_->set_enabled(c_conn && !flow_blocked && !state_->cooler_curve_enabled);
    std::string active_pump = state_->cooler["pump"].as_str(state_->cooler_pump);
    for (auto& [pid, pb] : seg_cooler_pump_.items) pb->set_active(pid == active_pump);
    int cpw = static_cast<int>(state_->cooler["pump_duty"].as_int(state_->cooler_pump_duty));
    if (!slider_pump_pwm_->is_dragging()) {
        slider_pump_pwm_->set_value(cpw, false);
        std::snprintf(buf, sizeof(buf), "%d%%", cpw);
        slider_pump_pwm_->set_value_text(buf);
    }
    bool c_curve = state_->cooler["curve"]["enabled"].as_bool(state_->cooler_curve_enabled);
    state_->cooler_curve_enabled = c_curve;
    seg_cooler_fan_mode_->set_active(c_curve ? "curve" : "manual", false);
    seg_cooler_src_->set_active(state_->cooler_curve_source, false);
    auto clive = (state_->cooler_curve_source == "gpu") ? state_->gpu_hwmon_temp() : state_->cpu_temp();
    cooler_curve_->set_data(state_->cooler_points, clive, !c_conn);
    int cfan = static_cast<int>(state_->cooler["fan"].as_int(state_->cooler_fan_duty));
    if (!slider_cooler_fan_->is_dragging()) {
        slider_cooler_fan_->set_value(cfan, false);
        std::snprintf(buf, sizeof(buf), "%d%%", cfan);
        slider_cooler_fan_->set_value_text(buf);
    }
    for (auto& [mid, mb] : seg_tank_mode_.items) mb->set_active(mid == state_->cooler_tank_mode);
    for (auto& [mid, mb] : seg_rad_mode_.items) mb->set_active(mid == state_->cooler_rad_mode);
    btn_tank_color_->set_hex(state_->cooler_tank_color, false);
    btn_rad_color_->set_hex(state_->cooler_rad_color, false);
    seg_tank_mode_.box->set_enabled(c_conn);
    btn_tank_color_->set_enabled(c_conn);
    bool has_rad = state_->cooler["radiator"].as_bool();
    seg_rad_mode_.box->set_enabled(c_conn && has_rad);
    btn_rad_color_->set_enabled(c_conn && has_rad);

    // RGB Lighting (Unified: Keyboard + Logo & Light Line)
    bool lready = (state_->lighting["stage"].as_str() == "ready");
    bool lneeds_auth = state_->lighting["needs_auth"].as_bool(false);
    size_t n_zones = state_->lighting["chassis_probe"]["zones"].as_arr().size();
    if (lready && n_zones > 0) {
        std::snprintf(buf, sizeof(buf), i18n_->zh ? "已连接 · %zu 灯区" : "Connected · %zu Zones", n_zones);
        pill_light_->set_pill(buf, PillKind::Good);
    } else if (lready) {
        pill_light_->set_pill(i18n_->t("Connected"), PillKind::Good);
    } else {
        pill_light_->set_pill(lneeds_auth ? i18n_->t("Auth Needed") : i18n_->t("Disconnected"),
                              lneeds_auth ? PillKind::Warn : PillKind::Muted);
    }
    btn_light_auth_->set_visible(!lready);
    btn_light_read_->set_visible(lready);
    slider_kbd_br_->set_enabled(lready);
    seg_kbd_eff_.box->set_enabled(lready);
    seg_kbd_spd_->set_enabled(lready);
    seg_kbd_dir_->set_enabled(lready);
    if (kbd_swatches_box_) kbd_swatches_box_->set_enabled(lready);
    btn_kbd_color_->set_enabled(lready);

    std::vector<std::pair<std::string, std::string>> keffs;
    for (const auto& ef : state_->catalog["keyboard"].as_arr()) {
        keffs.emplace_back(ef["id"].as_str(), i18n_->zh ? ef["label_zh"].as_str() : ef["label"].as_str());
    }
    sync_chip_group(seg_kbd_eff_, keffs, state_->kbd_effect, [this](const std::string& sid) {
        state_->kbd_effect = sid;
        if (act_.lighting_send) {
            act_.lighting_send("effect", Json(JsonObject{
                {"action", "effect"}, {"name", state_->kbd_effect}, {"color", state_->kbd_color},
                {"speed", state_->kbd_speed}, {"direction", state_->kbd_direction}
            }));
        }
        refresh();
    });
    if (!slider_kbd_br_->is_dragging()) {
        int kb = (lready && state_->lighting["actual"].is_obj())
            ? static_cast<int>(state_->lighting["actual"]["brightness"].as_int(state_->kbd_brightness))
            : state_->kbd_brightness;
        slider_kbd_br_->set_value(kb, false);
        std::snprintf(buf, sizeof(buf), "%d / 50", kb);
        slider_kbd_br_->set_value_text(buf);
    }
    seg_kbd_spd_->set_active(std::to_string(state_->kbd_speed), false);
    seg_kbd_dir_->set_active(std::to_string(state_->kbd_direction), false);
    btn_kbd_color_->set_hex(state_->kbd_color, false);
    for (auto& [hex, dot] : kbd_swatches_) {
        dot->set_active(hex == state_->kbd_color);
    }

    rebuild_chassis_zones();
    for (const auto& [zid, _] : chassis_widgets_) {
        sync_chassis_zone(zid);
    }

    // System & Preferences
    seg_sys_pwr_->set_active(state_->system["power"]["active"].as_str(), false);
    sw_sys_turbo_->set_active(state_->turbo["preferred"].as_bool(), false);
    auto br = state_->system["brightness"].opt_int();
    if (br && !slider_sys_br_->is_dragging()) {
        slider_sys_br_->set_value(static_cast<double>(*br), false);
        std::snprintf(buf, sizeof(buf), "%lld%%", static_cast<long long>(*br));
        slider_sys_br_->set_value_text(buf);
    }
    slider_sys_br_->set_enabled(br.has_value());
    if (state_->system["touchpad"]["enabled"].is_bool()) {
        sw_sys_tp_->set_active(state_->system["touchpad"]["enabled"].as_bool(), false);
    }

    const auto& disps = state_->system["displays"].as_arr();
    bool mons_changed = (disps.size() != sys_mon_names_.size());
    if (!mons_changed) {
        for (size_t i = 0; i < disps.size(); ++i) {
            if (sys_mon_names_[i] != disps[i]["name"].as_str()) {
                mons_changed = true;
                break;
            }
        }
    }
    if (mons_changed) {
        sys_mon_names_.clear();
        std::vector<std::pair<std::string, std::string>> items;
        for (const auto& d : disps) {
            std::string nm = d["name"].as_str();
            sys_mon_names_.push_back(nm);
            items.emplace_back(nm, d["label"].as_str(nm));
        }
        drop_sys_mon_->set_items(items);
    }
    if (!disps.empty()) {
        int sel_m = std::max(0, drop_sys_mon_->selected_index());
        if (sel_m >= static_cast<int>(disps.size())) sel_m = 0;
        const auto& md = disps[sel_m];
        std::string cur_id = md["current_mode"]["id"].as_str();
        std::string out_name = md["name"].as_str();
        std::vector<std::pair<std::string, std::string>> rates;
        for (const auto& m : md["modes"].as_arr()) {
            char rbuf[24];
            std::snprintf(rbuf, sizeof(rbuf), "%.0f Hz", std::round(m["refreshRate"].as_num()));
            rates.emplace_back(m["id"].as_str(), rbuf);
        }
        sync_chip_group(seg_sys_rate_, rates, cur_id, [this, out_name](const std::string& mid) {
            if (act_.set_refresh_rate) act_.set_refresh_rate(out_name, mid);
        });
    }

    std::string pref_th = state_->prefs["theme"].as_str("dark");
    std::string pref_acc = state_->prefs["accent"].as_str("#0A84FF");
    std::string pref_lang = state_->prefs["language"].as_str("system");
    std::string pref_poll = std::to_string(state_->prefs["poll_ms"].as_int(3000));
    for (auto& [id, b] : seg_pref_theme_.items) b->set_active(id == pref_th);
    for (auto& [hex, dot] : accent_swatches_) dot->set_active(hex == pref_acc);
    for (auto& [id, b] : seg_pref_lang_.items) b->set_active(id == pref_lang);
    for (auto& [id, b] : seg_pref_poll_.items) b->set_active(id == pref_poll);
    seg_pref_mode_->set_active(state_->prefs["mode"].as_str("full"), false);
    sw_pref_tray_->set_active(state_->prefs["close_to_tray"].as_bool(true), false);

    syncing_ = false;
}

} // namespace rc
