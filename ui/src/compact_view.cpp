#include "compact_view.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace rc {

static const char* COMPACT_COLORS[] = {
    "#32D4FF", "#0A84FF", "#30D158", "#BF5AF2", "#FF375F", "#FF9F0A", "#FFFFFF"
};

CompactView::CompactView(AppState* state, I18n* i18n, ThemeEngine* theme, AppActions actions)
    : state_(state), i18n_(i18n), theme_(theme), act_(std::move(actions)) {
    build();
}

void CompactView::sync_chip_group(ChipGroup& grp,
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

void CompactView::build() {
    const ThemePalette* pal = theme_->palette_ptr();

    scroll_owned_ = std::make_unique<ScrollView>(pal);
    scroll_ = scroll_owned_.get();

    auto root_owned = std::make_unique<Box>(pal, Orientation::Vertical, 10.0, Insets(12.0, 10.0, 12.0, 14.0));
    root_ = root_owned.get();
    scroll_->set_content(std::move(root_owned));

    err_card_ = root_->add<Card>(pal, "", "", HeroTint::None, true);
    err_card_->set_padding(Insets(10.0, 8.0, 10.0, 8.0));
    err_card_->set_visible(false);
    lbl_tuning_err_ = err_card_->body()->add<Label>(pal, "", 11.5, true, false, false);
    lbl_tuning_err_->set_wrap(true);
    lbl_tuning_err_->set_ellipsize(false);
    lbl_tuning_err_->set_color(pal->danger_rgba);

    // 1. Live 2x2 Bento Ring Gauge Strip
    {
        auto* grid = root_->add<ResponsiveGrid>(pal, 2, 160.0, 8.0, 8.0, false);
        grid->set_fixed_cols(2);

        auto add_tile = [&](const char* title, HeroTint tint,
                            RingGauge*& ring_out, Label*& sub_out) {
            auto* tile = grid->add<Card>(pal, "", "", tint, false);
            tile->set_padding(Insets(10.0, 8.0, 10.0, 8.0));
            auto* row = tile->body()->add<Box>(pal, Orientation::Horizontal, 8.0);
            row->set_cross_align(Align::Center);
            ring_out = row->add<RingGauge>(pal, 48);

            auto* text_col = row->add<Box>(pal, Orientation::Vertical, 2.0);
            text_col->set_flex_grow(1.0);
            text_col->set_align_v(Align::Center);

            auto* tl = text_col->add<Label>(pal, i18n_->t(title), 12.5, true, false, false);
            tl->set_ellipsize(true);
            sub_out = text_col->add<Label>(pal, "—", 11.0, false, false, true);
            sub_out->set_ellipsize(true);
        };
        add_tile("CPU", HeroTint::Cpu, ring_cpu_, lbl_cpu_sub_);
        add_tile("GPU", HeroTint::Gpu, ring_gpu_, lbl_gpu_sub_);
        add_tile("Memory", HeroTint::Fan, ring_mem_, lbl_mem_sub_);
        add_tile("Battery", HeroTint::Pwr, ring_bat_, lbl_bat_sub_);
    }

    // 2. Quick Presets Card
    {
        auto* card = root_->add<Card>(pal, i18n_->t("Presets & Quick Switch"));
        presets_flow_ = card->body()->add<WrapBox>(pal, 6.0, 5.0);

        auto* save_row = card->body()->add<Box>(pal, Orientation::Horizontal, 6.0);
        entry_preset_ = save_row->add<TextInput>(pal, i18n_->t("Preset Name..."));
        entry_preset_->set_width_chars(9);
        entry_preset_->set_flex_grow(1.0);
        auto submit_preset = [this](const std::string& txt) {
            if (!txt.empty() && act_.save_preset) {
                act_.save_preset(txt);
                entry_preset_->set_text("", false);
            }
        };
        entry_preset_->set_on_submit(submit_preset);

        auto* btn_save = save_row->add<Button>(pal, i18n_->t("Save"), ButtonVariant::Default);
        btn_save->set_on_click([this, submit_preset]() {
            submit_preset(entry_preset_->text());
        });
    }

    // 3. Power & CPU Card
    {
        auto* card = root_->add<Card>(pal, i18n_->t("Power Profile"));
        btn_apply_cpu_ = card->header_right()->add<Button>(pal, i18n_->t("Apply"), ButtonVariant::Primary);
        btn_apply_cpu_->set_visible(false);
        btn_apply_cpu_->set_on_click([this]() {
            if (act_.apply_tuning) act_.apply_tuning(true);
        });

        seg_power_ = card->body()->add<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"power-saver", i18n_->t("Power Saver")},
            {"balanced", i18n_->t("Balanced")},
            {"performance", i18n_->t("Performance")}
        }, true, true);
        seg_power_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            if (act_.set_power_profile) act_.set_power_profile(sid);
        });

        sw_boost_ = add_kv_row(card->body(), pal, i18n_->t("CPU Boost"),
                               std::make_unique<SwitchToggle>(pal, true));
        sw_boost_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            for (auto& p : state_->cpu_draft) p.boost = on;
            update_cpu_apply_btn();
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });

        sw_turbo_bat_ = add_kv_row(card->body(), pal, i18n_->t("Limit Turbo on Battery"),
                                   std::make_unique<SwitchToggle>(pal, false));
        sw_turbo_bat_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            if (act_.set_turbo_on_battery) act_.set_turbo_on_battery(on);
        });

        slider_cpu_max_ = card->body()->add<CapsuleSlider>(pal, i18n_->t("Max Freq"), 400.0, 5600.0, 50.0, CapsuleTone::Accent);
        slider_cpu_max_->set_value_text("— MHz");
        slider_cpu_max_->set_on_change([this](double v) {
            int mhz = static_cast<int>(std::llround(v));
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%d MHz", mhz);
            slider_cpu_max_->set_value_text(buf);
            if (syncing_) return;
            for (auto& p : state_->cpu_draft) {
                p.max_mhz = mhz;
                if (p.min_mhz > mhz) p.min_mhz = mhz;
            }
            update_cpu_apply_btn();
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });

        seg_epp_.box = card->body()->add<WrapBox>(pal, 5.0, 5.0);
    }

    // 3b. Quick AMD PBO & Curve Optimizer Card
    {
        auto* card = root_->add<Card>(pal, i18n_->t("PBO & CO"));
        pill_pbo_ = card->header_right()->add<Pill>(pal, "—", PillKind::Muted);
        btn_pbo_read_ = card->header_right()->add<Button>(pal, i18n_->t("Read"), ButtonVariant::Default);
        btn_pbo_read_->set_on_click([this]() {
            if (act_.pbo_read) act_.pbo_read();
        });
        btn_pbo_apply_ = card->header_right()->add<Button>(pal, i18n_->t("Apply"), ButtonVariant::Primary);
        btn_pbo_apply_->set_on_click([this]() {
            if (!act_.pbo_apply) return;
            Json cfg = Json::object();
            const auto& p = state_->pbo_draft;
            if (p.co_loaded && !p.per_core_co.empty()) {
                Json arr = Json::array();
                for (int v : p.per_core_co) arr.mut_arr().emplace_back(static_cast<int64_t>(v));
                cfg["per_core_co"] = std::move(arr);
            } else if (p.co_loaded) {
                cfg["all_co"] = p.all_co;
            }
            if (p.apply_fmax) cfg["fmax_mhz"] = p.fmax_mhz;
            act_.pbo_apply(cfg);
        });

        spin_pbo_co_ = add_kv_row(card->body(), pal, i18n_->t("All-Core CO"),
                                  std::make_unique<Stepper>(pal, -50, 30, 1, 0));
        spin_pbo_co_->set_min_size(88.0, 26.0);
        spin_pbo_co_->set_on_change([this](int v) {
            if (syncing_) return;
            state_->pbo_draft.all_co = v;
            state_->pbo_draft.co_loaded = true;
            int cores = std::max(1, state_->pbo_draft.physical_cores);
            state_->pbo_draft.per_core_co.assign(cores, v);
            refresh();
        });

        auto* co_chips_flow = card->body()->add<WrapBox>(pal, 5.0, 5.0);
        pbo_co_chips_.clear();
        for (int preset_co : {0, -10, -15, -20, -25, -30}) {
            auto* b = co_chips_flow->add<Button>(pal, std::to_string(preset_co), ButtonVariant::Chip);
            b->set_on_click([this, preset_co]() {
                state_->pbo_draft.all_co = preset_co;
                state_->pbo_draft.co_loaded = true;
                int cores = std::max(1, state_->pbo_draft.physical_cores);
                state_->pbo_draft.per_core_co.assign(cores, preset_co);
                refresh();
            });
            pbo_co_chips_.emplace_back(preset_co, b);
        }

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
        add_kv_row(card->body(), pal, i18n_->t("FMax Override"), std::move(fmax_row_owned));
    }

    // 4. Display & Input Card
    {
        auto* card = root_->add<Card>(pal, i18n_->t("Display & Input"));
        slider_bright_ = card->body()->add<CapsuleSlider>(pal, i18n_->t("Brightness"), 1.0, 100.0, 1.0, CapsuleTone::Accent);
        slider_bright_->set_value_text("—%");
        slider_bright_->set_on_change([this](double v) {
            int val = static_cast<int>(std::llround(v));
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d%%", val);
            slider_bright_->set_value_text(buf);
            if (syncing_) return;
            if (act_.set_brightness) act_.set_brightness(val);
        });

        drop_monitor_ = card->body()->add<Dropdown>(pal);
        drop_monitor_->set_visible(false);
        drop_monitor_->set_on_change([this](const std::string&) {
            if (!syncing_) refresh();
        });

        auto* rlbl = card->body()->add<Label>(pal, i18n_->t("Refresh Rate"), 11.5, false, false, true);
        rlbl->set_ellipsize(true);
        seg_rate_.box = card->body()->add<WrapBox>(pal, 6.0, 5.0);

        sw_touchpad_ = add_kv_row(card->body(), pal, i18n_->t("Touchpad"),
                                  std::make_unique<SwitchToggle>(pal, true));
        sw_touchpad_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            if (act_.set_touchpad) act_.set_touchpad(on);
        });
    }

    // 5. Cooling Card (Built-in Fan + Liquid Cooler)
    {
        auto* card = root_->add<Card>(pal, i18n_->t("Cooling"));
        pill_fan_ = card->header_right()->add<Pill>(pal, i18n_->t("Auto"), PillKind::Muted);

        auto seg_fm_owned = std::make_unique<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"auto", i18n_->t("Auto")},
            {"curve", i18n_->t("Curve")},
            {"manual", i18n_->t("Manual")}
        }, true, true);
        seg_fan_mode_ = add_kv_row(card->body(), pal, i18n_->t("Built-in Fans"), std::move(seg_fm_owned));
        seg_fan_mode_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            state_->fan_mode = sid;
            std::string ch = state_->fan_channel.empty() ? "tuxedo/fan1" : state_->fan_channel;
            if (sid == "auto") {
                if (act_.fan_auto) act_.fan_auto();
            } else if (sid == "curve") {
                if (act_.fan_curve) act_.fan_curve(ch, state_->fan_source, state_->fan_points, true);
            } else {
                if (act_.fan_manual) act_.fan_manual(ch, state_->fan_manual_duty, true);
            }
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });

        slider_fan_duty_ = card->body()->add<CapsuleSlider>(pal, i18n_->t("Manual"), AppState::min_fan_duty, 100.0, 1.0, CapsuleTone::Cyan);
        slider_fan_duty_->set_value(50.0, false);
        slider_fan_duty_->set_value_text("50%");
        slider_fan_duty_->set_on_change([this](double v) {
            int d = static_cast<int>(std::llround(v));
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d%%", d);
            slider_fan_duty_->set_value_text(buf);
            if (syncing_) return;
            state_->fan_manual_duty = d;
            state_->fan_mode = "manual";
            std::string ch = state_->fan_channel.empty() ? "tuxedo/fan1" : state_->fan_channel;
            if (act_.fan_manual) act_.fan_manual(ch, d, false);
        });

        card->body()->add<Separator>(pal);

        cooler_box_ = card->body()->add<Box>(pal, Orientation::Vertical, 8.0);
        auto* chdr = cooler_box_->add<Box>(pal, Orientation::Horizontal, 6.0);
        chdr->set_cross_align(Align::Center);
        auto* clbl = chdr->add<Label>(pal, i18n_->t("External Liquid Cooler"), 11.5, false, false, true);
        clbl->set_flex_grow(1.0);
        clbl->set_ellipsize(true);
        pill_cooler_flow_ = chdr->add<Pill>(pal, i18n_->t("Disconnected"), PillKind::Muted);
        btn_cooler_scan_ = chdr->add<Button>(pal, i18n_->t("Scan"), ButtonVariant::Default);
        btn_cooler_scan_->set_on_click([this]() {
            if (act_.cooler_scan) act_.cooler_scan();
        });
        btn_cooler_conn_ = chdr->add<Button>(pal, i18n_->t("Connect"), ButtonVariant::Default);
        btn_cooler_conn_->set_on_click([this]() {
            bool conn = state_->cooler["connected"].as_bool();
            if (conn) {
                if (act_.cooler_disconnect) act_.cooler_disconnect();
            } else {
                std::string path = state_->cooler["path"].as_str();
                if (path.empty()) {
                    const auto& devs = state_->cooler["devices"].as_obj();
                    if (!devs.empty()) path = devs.begin()->first;
                }
                if (path.empty()) {
                    if (act_.cooler_scan) act_.cooler_scan();
                } else {
                    if (act_.cooler_connect) act_.cooler_connect(path);
                }
            }
        });

        auto seg_pump_owned = std::make_unique<SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
            {"7v", "7V"}, {"8v", "8V"}, {"11v", "11V"}, {"12v", "12V"}, {"off", "Off"}
        }, true, true);
        seg_pump_ = add_kv_row(cooler_box_, pal, i18n_->t("Pump Mode"), std::move(seg_pump_owned));
        seg_pump_->set_on_change([this](const std::string& sid) {
            if (syncing_) return;
            int duty = 45;
            if (sid == "8v") duty = 60;
            else if (sid == "11v") duty = 80;
            else if (sid == "12v") duty = 100;
            else if (sid == "off") duty = 0;
            if (act_.cooler_pump) act_.cooler_pump(sid, duty);
        });

        sw_cooler_curve_ = add_kv_row(cooler_box_, pal, i18n_->t("Curve"),
                                      std::make_unique<SwitchToggle>(pal, false));
        sw_cooler_curve_->set_on_toggle([this](bool on) {
            if (syncing_) return;
            state_->cooler_curve_enabled = on;
            if (act_.cooler_curve) {
                act_.cooler_curve(on, state_->cooler_curve_source, state_->cooler_points);
            }
        });

        slider_cooler_fan_ = cooler_box_->add<CapsuleSlider>(pal, i18n_->t("Cooler Fan"), 0.0, 100.0, 1.0, CapsuleTone::Cyan);
        slider_cooler_fan_->set_value(60.0, false);
        slider_cooler_fan_->set_value_text("60%");
        slider_cooler_fan_->set_on_change([this](double v) {
            int d = static_cast<int>(std::llround(v));
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%d%%", d);
            slider_cooler_fan_->set_value_text(buf);
            if (syncing_) return;
            if (act_.cooler_fan) act_.cooler_fan(d);
        });
    }

    // 6. Lighting Card (Keyboard + Logo & Light Line)
    {
        auto* card = root_->add<Card>(pal, i18n_->t("Lighting"));
        pill_light_ = card->header_right()->add<Pill>(pal, "Idle", PillKind::Muted);
        btn_light_auth_ = card->header_right()->add<Button>(pal, i18n_->t("Authorize & Connect"), ButtonVariant::Default);
        btn_light_auth_->set_on_click([this]() {
            if (act_.lighting_connect) act_.lighting_connect(true);
        });

        card->body()->add<Label>(pal, i18n_->t("Keyboard"), 12.0, true, false, false);

        slider_kbd_bright_ = card->body()->add<CapsuleSlider>(pal, i18n_->t("Brightness"), 0.0, 50.0, 1.0, CapsuleTone::Accent);
        slider_kbd_bright_->set_value(25.0, false);
        slider_kbd_bright_->set_value_text("25 / 50");
        slider_kbd_bright_->set_on_change([this](double v) {
            int lv = static_cast<int>(std::llround(v));
            char buf[24];
            std::snprintf(buf, sizeof(buf), "%d / 50", lv);
            slider_kbd_bright_->set_value_text(buf);
            if (syncing_) return;
            state_->kbd_brightness = lv;
            if (act_.lighting_send) {
                act_.lighting_send("brightness", Json(JsonObject{{"action", "brightness"}, {"level", lv}}));
            }
        });

        drop_kbd_effect_ = add_kv_row(card->body(), pal, i18n_->t("Effect"), std::make_unique<Dropdown>(pal));
        drop_kbd_effect_->set_on_change([this](const std::string& eid) {
            if (syncing_) return;
            state_->kbd_effect = eid;
            if (act_.lighting_send) {
                act_.lighting_send("effect", Json(JsonObject{
                    {"action", "effect"},
                    {"name", state_->kbd_effect},
                    {"color", state_->kbd_color},
                    {"speed", state_->kbd_speed},
                    {"direction", state_->kbd_direction}
                }));
            }
        });

        auto kbd_colors_owned = std::make_unique<WrapBox>(pal, 6.0, 5.0);
        kbd_colors_box_ = kbd_colors_owned.get();
        for (const char* hex : COMPACT_COLORS) {
            auto* dot = kbd_colors_box_->add<Button>(pal, "", ButtonVariant::Swatch);
            dot->set_swatch_color(parse_hex_color(hex));
            std::string h(hex);
            dot->set_on_click([this, h]() {
                state_->kbd_color = h;
                if (act_.lighting_send) {
                    act_.lighting_send("effect", Json(JsonObject{
                        {"action", "effect"},
                        {"name", state_->kbd_effect},
                        {"color", state_->kbd_color},
                        {"speed", state_->kbd_speed},
                        {"direction", state_->kbd_direction}
                    }));
                }
                refresh();
            });
            kbd_swatches_.emplace_back(h, dot);
        }
        add_kv_row(card->body(), pal, i18n_->t("Color"), std::move(kbd_colors_owned));

        auto add_compact_zone = [&](const std::string& zid, const char* title, bool with_sep, bool visible_by_default) {
            CompactZoneWidgets zw;
            if (with_sep) {
                zw.sep = card->body()->add<Separator>(pal);
                zw.sep->set_visible(visible_by_default);
            }
            zw.root = card->body()->add<Box>(pal, Orientation::Vertical, 6.0);
            zw.root->set_visible(visible_by_default);

            auto* zhdr = zw.root->add<Box>(pal, Orientation::Horizontal, 6.0);
            zhdr->set_cross_align(Align::Center);
            auto* zlbl = zhdr->add<Label>(pal, i18n_->t(title), 12.0, true, false, false);
            zlbl->set_flex_grow(1.0);
            zw.pill = zhdr->add<Pill>(pal, i18n_->t("Disconnected"), PillKind::Muted);

            zw.slider_br = zw.root->add<CapsuleSlider>(pal, i18n_->t("Brightness"), 0.0, 100.0, 1.0, CapsuleTone::Accent);
            zw.slider_br->set_value(60.0, false);
            zw.slider_br->set_value_text("60%");
            zw.slider_br->set_on_change([this, zid](double v) {
                int br = static_cast<int>(std::llround(v));
                auto it = chassis_zones_.find(zid);
                if (it != chassis_zones_.end() && it->second.slider_br) {
                    char b[16];
                    std::snprintf(b, sizeof(b), "%d%%", br);
                    it->second.slider_br->set_value_text(b);
                }
                if (syncing_) return;
                state_->chassis_draft[zid].set_brightness(br);
                if (it != chassis_zones_.end() && it->second.drop_eff) {
                    std::string eff = state_->chassis_draft[zid].brightness == 0
                        ? "off"
                        : state_->chassis_draft[zid].effect;
                    syncing_ = true;
                    it->second.drop_eff->set_selected(eff, false);
                    syncing_ = false;
                }
                send_chassis_zone(zid);
            });

            zw.drop_eff = add_kv_row(zw.root, pal, i18n_->t("Effect"), std::make_unique<Dropdown>(pal));
            zw.drop_eff->set_on_change([this, zid](const std::string& eid) {
                if (syncing_) return;
                state_->chassis_draft[zid].set_effect(eid);
                send_chassis_zone(zid);
                refresh();
            });

            auto zcolors_owned = std::make_unique<WrapBox>(pal, 6.0, 5.0);
            zw.colors_box = zcolors_owned.get();
            for (const char* hex : COMPACT_COLORS) {
                auto* dot = zw.colors_box->add<Button>(pal, "", ButtonVariant::Swatch);
                dot->set_swatch_color(parse_hex_color(hex));
                std::string h(hex);
                dot->set_on_click([this, zid, h]() {
                    state_->chassis_draft[zid].set_color(h);
                    send_chassis_zone(zid);
                    refresh();
                });
                zw.swatches.emplace_back(h, dot);
            }
            add_kv_row(zw.root, pal, i18n_->t("Color"), std::move(zcolors_owned));

            chassis_zones_.emplace(zid, std::move(zw));
        };

        add_compact_zone("logo", "Lid Logo", true, true);
        add_compact_zone("front", "Front Light Bar", true, true);
        add_compact_zone("rear", "Rear Vent", true, false);
    }

    // 7. Bottom Expand Footer
    {
        auto* foot = root_->add<Box>(pal, Orientation::Horizontal, 8.0);
        btn_expand_ = foot->add<Button>(pal, i18n_->t("Expand Full View"), ButtonVariant::Primary);
        btn_expand_->set_flex_grow(1.0);
        btn_expand_->set_on_click([this]() {
            if (act_.switch_mode) act_.switch_mode("full");
        });
    }
}

void CompactView::send_chassis_zone(const std::string& zid) {
    if (!act_.lighting_send) return;
    act_.lighting_send("chassis:" + zid, AppState::make_chassis_request(zid, state_->chassis_draft[zid]));
}

void CompactView::rebuild_presets() {
    std::string sig;
    const auto& arr = state_->presets["presets"].as_arr();
    for (const auto& p : arr) {
        sig += p["id"].as_str() + ":" + p["name"].as_str() + "|";
    }
    if (sig == last_presets_sig_) return;
    last_presets_sig_ = sig;

    presets_flow_->clear_children();
    const ThemePalette* pal = theme_->palette_ptr();
    for (const auto& p : arr) {
        std::string pid = p["id"].as_str();
        std::string name = p["name"].as_str();
        auto* btn = presets_flow_->add<Button>(pal, name, ButtonVariant::Chip);
        btn->set_on_click([this, pid]() {
            if (act_.apply_preset) act_.apply_preset(pid);
        });
    }
}

void CompactView::update_cpu_apply_btn() {
    auto diffs = state_->pending_tuning_diffs();
    bool has_cpu = false;
    for (const auto& d : diffs) {
        if (d.rfind("CPU", 0) == 0 || d == "amd_pstate") has_cpu = true;
    }
    bool busy = state_->tuning_busy;
    btn_apply_cpu_->set_visible(has_cpu || busy);
    btn_apply_cpu_->set_enabled(!busy && has_cpu);
    btn_apply_cpu_->set_label(i18n_->t(busy ? "Applying..." : "Apply"));
}

void CompactView::refresh_labels() {
    if (btn_expand_) btn_expand_->set_label(i18n_->t("Expand Full View"));
    if (btn_apply_cpu_) {
        btn_apply_cpu_->set_label(i18n_->t(state_->tuning_busy ? "Applying..." : "Apply"));
    }
}

void CompactView::refresh() {
    syncing_ = true;
    if (err_card_ && lbl_tuning_err_) {
        bool has_err = !state_->tuning_error.empty();
        err_card_->set_visible(has_err);
        if (has_err) {
            lbl_tuning_err_->set_color(theme_->palette().danger_rgba);
            lbl_tuning_err_->set_text(state_->tuning_error);
        }
    }
    char buf[128];

    // Live Ring Gauge Strip
    auto ct = state_->cpu_temp();
    if (ct) {
        std::snprintf(buf, sizeof(buf), "%.0f°", *ct);
        std::string col = *ct >= 85.0 ? "#FF453A" : (*ct >= 72.0 ? "#FF9F0A" : theme_->palette().accent);
        ring_cpu_->set_value(std::clamp((*ct - 20.0) / 80.0, 0.05, 1.0), buf, col);
    } else {
        ring_cpu_->set_value(0.0, "—", theme_->palette().accent);
    }

    double cmhz = state_->telemetry["cpu_mhz"].as_num(0);
    std::string load_s = state_->cpu_load
        ? (std::to_string(static_cast<int>(std::llround(*state_->cpu_load))) + "%")
        : "—%";
    std::snprintf(buf, sizeof(buf), "%s · %.1f GHz", load_s.c_str(), cmhz / 1000.0);
    lbl_cpu_sub_->set_text(buf);

    std::string gpu_rt = state_->telemetry["nvidia_runtime"].as_str("unknown");
    if (state_->gpu_draft.temp_c) {
        std::snprintf(buf, sizeof(buf), "%.0f°", *state_->gpu_draft.temp_c);
        double u = state_->gpu_draft.util.value_or(0.0) / 100.0;
        ring_gpu_->set_value(std::max(0.08, u > 0 ? u : (*state_->gpu_draft.temp_c / 95.0)), buf, "#32D4FF");
        std::snprintf(buf, sizeof(buf), "%.0f%% · %s", state_->gpu_draft.util.value_or(0),
                      state_->gpu_draft.name.empty() ? "dGPU" : state_->gpu_draft.name.c_str());
    } else {
        ring_gpu_->set_value(gpu_rt == "active" ? 0.3 : 0.0,
                             gpu_rt == "active" ? "ON" : "OFF",
                             gpu_rt == "active" ? "#30D158" : "#6E6E73");
        std::snprintf(buf, sizeof(buf), "%s",
                      gpu_rt == "active" ? i18n_->t("Active")
                                         : (gpu_rt == "suspended" ? i18n_->t("Suspended") : gpu_rt.c_str()));
    }
    lbl_gpu_sub_->set_text(buf);

    const auto& mem = state_->telemetry["memory"];
    if (!mem.is_null()) {
        int pct = static_cast<int>(mem["used_percent"].as_int());
        std::snprintf(buf, sizeof(buf), "%d%%", pct);
        ring_mem_->set_value(pct / 100.0, buf, "#5E5CE6");
        double tot = mem["total_kib"].as_num() / 1048576.0;
        double avail = mem["available_kib"].as_num() / 1048576.0;
        std::snprintf(buf, sizeof(buf), "%.1f / %.0f GiB", tot - avail, tot);
        lbl_mem_sub_->set_text(buf);
    }

    const auto& bats = state_->telemetry["batteries"].as_arr();
    if (!bats.empty()) {
        int bp = static_cast<int>(bats[0]["percent"].as_int());
        std::snprintf(buf, sizeof(buf), "%d%%", bp);
        ring_bat_->set_value(bp / 100.0, buf, "#30D158");
        auto dw = bats[0]["discharge_watts"].opt_num();
        if (dw) std::snprintf(buf, sizeof(buf), "%.1f W", *dw);
        else std::snprintf(buf, sizeof(buf), "%s", bats[0]["status"].as_str("AC").c_str());
        lbl_bat_sub_->set_text(buf);
    }

    rebuild_presets();

    // Power & CPU
    std::string active_pwr = state_->system["power"]["active"].as_str();
    seg_power_->set_active(active_pwr, false);
    sw_turbo_bat_->set_active(state_->turbo["preferred"].as_bool(), false);

    if (!state_->cpu_draft.empty()) {
        const auto& p0 = state_->cpu_draft[0];
        sw_boost_->set_active(p0.boost, false);
        slider_cpu_max_->set_range(p0.bound_min_mhz, p0.bound_max_mhz, 50.0);
        if (!slider_cpu_max_->is_dragging()) {
            slider_cpu_max_->set_value(p0.max_mhz, false);
            std::snprintf(buf, sizeof(buf), "%d MHz", p0.max_mhz);
            slider_cpu_max_->set_value_text(buf);
        }

        std::vector<std::pair<std::string, std::string>> epp_opts;
        for (const auto& e : p0.avail_epps) {
            std::string short_lbl = e;
            if (e == "balance_performance") short_lbl = "bal_perf";
            else if (e == "balance_power") short_lbl = "bal_pwr";
            epp_opts.emplace_back(e, short_lbl);
        }
        sync_chip_group(seg_epp_, epp_opts, p0.epp, [this](const std::string& sid) {
            for (auto& p : state_->cpu_draft) p.epp = sid;
            update_cpu_apply_btn();
            if (act_.notify_draft_changed) act_.notify_draft_changed();
        });
    }
    update_cpu_apply_btn();

    // PBO quick controls
    {
        const auto& pd = state_->pbo_draft;
        bool can_pbo = pd.available && !pd.busy;
        if (btn_pbo_read_) {
            btn_pbo_read_->set_enabled(can_pbo);
            btn_pbo_read_->set_label(pd.busy ? i18n_->t("Reading...") : i18n_->t("Read"));
        }
        if (btn_pbo_apply_) {
            btn_pbo_apply_->set_enabled(can_pbo);
        }
        int uniform_val = 0;
        bool all_same = pd.uniform_co(uniform_val);
        int shown_co = 0;
        if (pd.co_loaded) {
            if (all_same) {
                shown_co = uniform_val;
            } else if (!pd.per_core_co.empty()) {
                long long sum = 0;
                for (int v : pd.per_core_co) sum += v;
                shown_co = static_cast<int>(std::llround(static_cast<double>(sum) / pd.per_core_co.size()));
            }
        }
        char pbuf[64];
        const char* cn = pd.codename.empty() ? "SMU" : pd.codename.c_str();
        if (!pd.available) {
            pill_pbo_->set_pill("N/A", PillKind::Muted);
        } else if (!pd.co_loaded) {
            std::snprintf(pbuf, sizeof(pbuf), "%s · %s", cn, i18n_->t("Unread"));
            pill_pbo_->set_pill(pbuf, PillKind::Muted);
        } else if (all_same) {
            std::snprintf(pbuf, sizeof(pbuf), "%s · %dC", cn, pd.physical_cores);
            pill_pbo_->set_pill(pbuf, PillKind::Good);
        } else {
            std::snprintf(pbuf, sizeof(pbuf), "%s · %s", cn, i18n_->t("Mixed"));
            pill_pbo_->set_pill(pbuf, PillKind::Good);
        }
        spin_pbo_co_->set_value(shown_co, false);
        for (auto& [cv, cb] : pbo_co_chips_) {
            cb->set_active(all_same && cv == shown_co);
        }
        sw_pbo_fmax_->set_active(pd.apply_fmax, false);
        spin_pbo_fmax_->set_enabled(pd.apply_fmax);
        spin_pbo_fmax_->set_value(pd.fmax_mhz, false);
    }

    // Display & Touchpad
    auto br = state_->system["brightness"].opt_int();
    if (br && !slider_bright_->is_dragging()) {
        slider_bright_->set_value(static_cast<double>(*br), false);
        std::snprintf(buf, sizeof(buf), "%lld%%", static_cast<long long>(*br));
        slider_bright_->set_value_text(buf);
    }
    slider_bright_->set_enabled(br.has_value());

    const auto& disps = state_->system["displays"].as_arr();
    if (disps.size() > 1) {
        bool mons_changed = (disps.size() != monitor_ids_.size());
        if (!mons_changed) {
            for (size_t i = 0; i < disps.size(); ++i) {
                if (monitor_ids_[i] != disps[i]["name"].as_str()) {
                    mons_changed = true;
                    break;
                }
            }
        }
        if (mons_changed) {
            monitor_ids_.clear();
            std::vector<std::pair<std::string, std::string>> items;
            for (const auto& d : disps) {
                std::string nm = d["name"].as_str();
                monitor_ids_.push_back(nm);
                items.emplace_back(nm, d["label"].as_str(nm));
            }
            drop_monitor_->set_items(items);
        }
        drop_monitor_->set_visible(true);
    } else {
        drop_monitor_->set_visible(false);
    }

    const Json* disp_ptr = nullptr;
    if (disps.size() > 1) {
        int sel_m = std::max(0, drop_monitor_->selected_index());
        if (sel_m < static_cast<int>(disps.size())) disp_ptr = &disps[sel_m];
    } else if (!state_->system["display"].is_null()) {
        disp_ptr = &state_->system["display"];
    } else if (!disps.empty()) {
        disp_ptr = &disps[0];
    }

    if (disp_ptr && (*disp_ptr)["modes"].is_arr()) {
        std::string cur_id = (*disp_ptr)["current_mode"]["id"].as_str();
        std::string out_name = (*disp_ptr)["name"].as_str();
        std::vector<std::pair<std::string, std::string>> rates;
        for (const auto& m : (*disp_ptr)["modes"].as_arr()) {
            double hz = m["refreshRate"].as_num();
            char rbuf[24];
            std::snprintf(rbuf, sizeof(rbuf), "%.0f Hz", std::round(hz));
            rates.emplace_back(m["id"].as_str(), rbuf);
        }
        sync_chip_group(seg_rate_, rates, cur_id, [this, out_name](const std::string& mid) {
            if (act_.set_refresh_rate) act_.set_refresh_rate(out_name, mid);
        });
    }
    if (state_->system["touchpad"]["enabled"].is_bool()) {
        sw_touchpad_->set_active(state_->system["touchpad"]["enabled"].as_bool(), false);
    }

    // Fan
    std::string fmode = state_->fan_mode.empty() ? "auto" : state_->fan_mode;
    seg_fan_mode_->set_active(fmode, false);
    int live_duty = state_->live_fan_duty();
    int fduty = (fmode == "manual") ? state_->fan_manual_duty : live_duty;
    std::snprintf(buf, sizeof(buf), "%s · %d%%", fmode.c_str(), fduty);
    if (auto* status = state_->fan_restore_status()) {
        pill_fan_->set_pill(i18n_->t(status), state_->fan["restore_failed"].as_bool() ? PillKind::Danger : PillKind::Warn);
    } else if (state_->fan["available"].as_bool() &&
               fmode != state_->selected_active_fan()["kind"].as_str("auto")) {
        pill_fan_->set_pill(i18n_->t("Applying..."), PillKind::Warn);
    } else {
        pill_fan_->set_pill(buf, fmode == "auto" ? PillKind::Muted : PillKind::Good);
    }
    if (!slider_fan_duty_->is_dragging()) {
        slider_fan_duty_->set_value(state_->fan_manual_duty, false);
        std::snprintf(buf, sizeof(buf), "%d%%", state_->fan_manual_duty);
        slider_fan_duty_->set_value_text(buf);
    }

    // Cooler
    bool c_conn = state_->cooler["connected"].as_bool();
    auto meter = state_->cooler["meter"].opt_int();
    btn_cooler_conn_->set_label(c_conn ? i18n_->t("Disconnect") : i18n_->t("Connect"));
    if (!c_conn) {
        pill_cooler_flow_->set_pill(i18n_->t("Disconnected"), PillKind::Muted);
    } else if (meter == 1 || meter == 2) {
        pill_cooler_flow_->set_pill(i18n_->t("Flow Normal"), PillKind::Good);
    } else if (meter == 0) {
        pill_cooler_flow_->set_pill(i18n_->t("No Flow"), PillKind::Warn);
    } else {
        pill_cooler_flow_->set_pill(i18n_->t("Waiting Flow"), PillKind::Muted);
    }
    seg_pump_->set_enabled(c_conn);
    bool flow_blocked = (meter == 0);
    slider_cooler_fan_->set_enabled(c_conn && !flow_blocked && !state_->cooler_curve_enabled);
    sw_cooler_curve_->set_enabled(c_conn && !flow_blocked);
    if (c_conn) {
        std::string pm = state_->cooler["pump"].as_str("7v");
        seg_pump_->set_active(pm, false);
        int cfan = static_cast<int>(state_->cooler["fan"].as_int(state_->cooler_fan_duty));
        if (!slider_cooler_fan_->is_dragging()) {
            slider_cooler_fan_->set_value(cfan, false);
            std::snprintf(buf, sizeof(buf), "%d%%", cfan);
            slider_cooler_fan_->set_value_text(buf);
        }
    }
    bool c_curve = state_->cooler["curve"]["enabled"].as_bool(state_->cooler_curve_enabled);
    sw_cooler_curve_->set_active(c_curve, false);

    // Lighting (Unified: Keyboard + Logo & Light Line)
    std::string lstage = state_->lighting["stage"].as_str("idle");
    bool lready = (lstage == "ready");
    bool lneeds_auth = state_->lighting["needs_auth"].as_bool(false);
    const auto& probed_zones = state_->lighting["chassis_probe"]["zones"].as_arr();
    size_t n_zones = probed_zones.size();
    btn_light_auth_->set_visible(!lready);
    if (lready && n_zones > 0) {
        std::snprintf(buf, sizeof(buf), i18n_->zh ? "已连接 · %zu 灯区" : "Connected · %zu Zones", n_zones);
        pill_light_->set_pill(buf, PillKind::Good);
    } else if (lready) {
        pill_light_->set_pill(i18n_->t("Connected"), PillKind::Good);
    } else {
        pill_light_->set_pill(lneeds_auth ? i18n_->t("Auth Needed") : i18n_->t("Disconnected"),
                              lneeds_auth ? PillKind::Warn : PillKind::Muted);
    }
    slider_kbd_bright_->set_enabled(lready);
    drop_kbd_effect_->set_enabled(lready);
    kbd_colors_box_->set_enabled(lready);

    // Populate keyboard effects once catalog arrives
    if (kbd_effect_ids_.empty() && state_->catalog["keyboard"].is_arr() &&
        !state_->catalog["keyboard"].as_arr().empty()) {
        std::vector<std::pair<std::string, std::string>> items;
        for (const auto& ef : state_->catalog["keyboard"].as_arr()) {
            std::string eid = ef["id"].as_str();
            kbd_effect_ids_.push_back(eid);
            items.emplace_back(eid, i18n_->zh ? ef["label_zh"].as_str() : ef["label"].as_str());
        }
        drop_kbd_effect_->set_items(items);
    }
    if (!kbd_effect_ids_.empty()) {
        drop_kbd_effect_->set_selected(state_->kbd_effect, false);
    }
    if (!slider_kbd_bright_->is_dragging()) {
        int kb = (lready && state_->lighting["actual"].is_obj())
            ? static_cast<int>(state_->lighting["actual"]["brightness"].as_int(state_->kbd_brightness))
            : state_->kbd_brightness;
        slider_kbd_bright_->set_value(kb, false);
        std::snprintf(buf, sizeof(buf), "%d / 50", kb);
        slider_kbd_bright_->set_value_text(buf);
    }
    for (auto& [hex, dot] : kbd_swatches_) {
        dot->set_active(hex == state_->kbd_color);
    }

    // Populate chassis effects once catalog arrives
    if (chassis_effect_ids_.empty() && state_->catalog["chassis"].is_arr() &&
        !state_->catalog["chassis"].as_arr().empty()) {
        std::vector<std::pair<std::string, std::string>> items;
        for (const auto& ef : state_->catalog["chassis"].as_arr()) {
            std::string eid = ef["id"].as_str();
            chassis_effect_ids_.push_back(eid);
            items.emplace_back(eid, i18n_->zh ? ef["label_zh"].as_str() : ef["label"].as_str());
        }
        for (auto& [_, zw] : chassis_zones_) {
            zw.drop_eff->set_items(items);
        }
    }

    for (auto& [zid, zw] : chassis_zones_) {
        bool avail = false;
        for (const auto& pz : probed_zones) {
            if (pz.as_str() == zid) avail = true;
        }
        if (zid == "rear") {
            bool show_rear = lready && avail;
            if (zw.sep) zw.sep->set_visible(show_rear);
            zw.root->set_visible(show_rear);
        }
        const char* zpt = !lready
            ? (lneeds_auth ? i18n_->t("Auth Needed") : i18n_->t("Disconnected"))
            : (avail ? i18n_->t("Connected") : i18n_->t("Unavailable"));
        PillKind zpk = (lready && avail) ? PillKind::Good : (!lready && lneeds_auth ? PillKind::Warn : PillKind::Muted);
        zw.pill->set_pill(zpt, zpk);

        bool en = lready && avail;
        zw.slider_br->set_enabled(en);
        zw.drop_eff->set_enabled(en);
        zw.colors_box->set_enabled(en);

        const auto& zd = state_->chassis_draft[zid];
        if (!zw.slider_br->is_dragging()) {
            zw.slider_br->set_value(zd.brightness, false);
            std::snprintf(buf, sizeof(buf), "%d%%", zd.brightness);
            zw.slider_br->set_value_text(buf);
        }
        std::string eff = (zd.brightness == 0) ? "off" : zd.effect;
        if (!chassis_effect_ids_.empty()) {
            zw.drop_eff->set_selected(eff, false);
        }
        for (auto& [hex, dot] : zw.swatches) {
            dot->set_active(hex == zd.color);
        }
    }

    syncing_ = false;
}

} // namespace rc
