#include "backend.hpp"
#include "charts.hpp"
#include "full_view.hpp"
#include "monitor_view.hpp"
#include "sys_monitor.hpp"
#include "i18n.hpp"
#include "ipc.hpp"
#include "json.hpp"
#include "state.hpp"
#include "text.hpp"
#include "theme.hpp"
#include "ui.hpp"

#include <cairo/cairo.h>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)
#define CHECK_NEAR(a, b, eps) check(std::abs((a) - (b)) <= (eps), #a " ~= " #b, __LINE__)

void test_json() {
    auto j = rc::Json::parse(R"({
        "ok": true,
        "count": 42,
        "ratio": 1.25,
        "text": "hello\n\u4e2d\u6587",
        "arr": [1, false, null, "x"],
        "nested": {"k": "v"}
    })");
    CHECK(j.is_obj());
    CHECK(j["ok"].as_bool() == true);
    CHECK(j["count"].as_int() == 42);
    CHECK_NEAR(j["ratio"].as_num(), 1.25, 1e-6);
    CHECK(j["text"].as_str() == "hello\n中文");
    CHECK(j["arr"].is_arr() && j["arr"].as_arr().size() == 4);
    CHECK(j["arr"].as_arr()[2].is_null());
    CHECK(j["nested"]["k"].as_str() == "v");
    const auto& cj = j;
    CHECK(cj["missing"].is_null());
    CHECK(!cj.has("missing"));
    CHECK(cj.has("nested"));
    CHECK(!cj["missing"].opt_num().has_value());
    CHECK(cj["count"].opt_int() == 42);
    CHECK(cj["ok"].opt_bool() == true);

    std::string dumped = j.dump();
    auto roundtrip = rc::Json::parse(dumped);
    CHECK(roundtrip["text"].as_str() == "hello\n中文");
    CHECK(roundtrip["count"].as_int() == 42);
    CHECK(roundtrip["arr"].as_arr().size() == 4);

    rc::Json inf_val(std::numeric_limits<double>::infinity());
    CHECK(inf_val.dump() == "null");

    bool threw = false;
    try {
        (void)rc::Json::parse("{bad");
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}

void test_i18n() {
    rc::I18n i18n;
    i18n.set_preference("en");
    CHECK(!i18n.zh);
    CHECK(std::string(i18n.t("Compact")) == "Compact");
    CHECK(std::string(i18n.t("Apply Tuning (Root)")) == "Apply Tuning (Root)");
    CHECK(std::string(i18n.t("Unknown Key")) == "Unknown Key");
    CHECK(std::string(i18n.t(nullptr)) == "");

    i18n.set_preference("zh-CN");
    CHECK(i18n.zh);
    CHECK(std::string(i18n.t("Compact")) == "精简面板");
    CHECK(std::string(i18n.t("Full")) == "完整视图");
    CHECK(std::string(i18n.t("Apply Tuning (Root)")) == "应用调优 (需授权)");
    CHECK(std::string(i18n.t("Unknown Key")) == "Unknown Key");
}

void test_state() {
    rc::AppState st;
    st.telemetry = rc::Json::parse(R"({
        "temperatures": [
            {"chip": "nvme", "label": "Composite", "celsius": 41.0},
            {"chip": "k10temp", "label": "Tctl", "celsius": 62.5},
            {"chip": "k10temp", "label": "Tccd1", "celsius": 69.0},
            {"chip": "amdgpu", "label": "edge", "celsius": 46.0}
        ]
    })");
    auto cput = st.cpu_temp();
    CHECK(cput.has_value());
    CHECK_NEAR(*cput, 62.5, 1e-6);

    auto gput = st.gpu_hwmon_temp();
    CHECK(gput.has_value());
    CHECK_NEAR(*gput, 46.0, 1e-6);

    std::deque<rc::Sample> hist;
    for (int i = 0; i < 100; ++i) {
        rc::AppState::push_hist(hist, i * 1000LL, static_cast<double>(i));
    }
    CHECK(hist.size() <= 90);
    CHECK(hist.back().time_ms - hist.front().time_ms <= 60000);

    st.gpu_caps = {5000, 810};
    st.tuning = rc::Json::parse(R"({
        "amdPstate": "active",
        "amdDynamicEpp": "balanced",
        "cpu": {
            "policies": [{
                "id": "policy0",
                "cpus": "0-15",
                "governor": "powersave",
                "available_governors": ["powersave", "performance"],
                "epp": "balance_performance",
                "available_epps": ["performance", "balance_performance", "power"],
                "cpuinfo_min_khz": 400000,
                "cpuinfo_max_khz": 5500000,
                "min_freq_khz": 400000,
                "max_freq_khz": 5200000,
                "cur_freq_khz": 2400000,
                "boost": true
            }]
        },
        "gpu": {
            "gpus": [{
                "index": 0,
                "name": "RTX 4070",
                "power_min_w": 35,
                "power_max_w": 140,
                "power_limit_w": 115,
                "persistence": "Disabled",
                "sm_max_mhz": 2610
            }]
        }
    })");
    st.sync_tuning_from_live(true);
    CHECK(st.pending_tuning_diffs().empty());
    // Software power_limit_w MUST NEVER populate real-time power_draw_w
    CHECK(!st.gpu_live.power_draw_w.has_value());
    CHECK(!st.gpu_draft.power_draw_w.has_value());

    st.tuning["gpu"]["gpus"].mut_arr()[0]["power_draw_w"] = 28.5;
    st.tuning["gpu"]["gpus"].mut_arr()[0]["enforced_power_limit_w"] = 95.0;
    st.tuning["gpu"]["gpus"].mut_arr()[0]["supported_mem_clocks"] = rc::Json::parse("[9001, 5000, 810, 405]");
    st.sync_tuning_from_live(false);
    CHECK(st.gpu_live.power_draw_w.has_value() && std::abs(*st.gpu_live.power_draw_w - 28.5) < 1e-6);
    CHECK(st.gpu_draft.power_draw_w.has_value() && std::abs(*st.gpu_draft.power_draw_w - 28.5) < 1e-6);
    CHECK(st.gpu_live.enforced_power_limit_w.has_value() && std::abs(*st.gpu_live.enforced_power_limit_w - 95.0) < 1e-6);
    CHECK(st.gpu_draft.supported_mem.size() == 4 && st.gpu_draft.supported_mem[3] == 405);
    st.gpu_caps = {5000, 810};
    st.tuning["gpu"]["gpus"].mut_arr()[0]["supported_mem_clocks"] = rc::Json::array();
    st.sync_tuning_from_live(true);

    st.cpu_draft[0].governor = "performance";
    st.cpu_draft[0].max_mhz = 4800;
    st.gpu_draft.power_w = 130;
    auto diffs = st.pending_tuning_diffs();
    CHECK(diffs.size() == 3);
    auto cfg = st.build_tuning_config(true);
    CHECK(cfg["cpu"]["policies"].as_arr().size() == 1);
    CHECK(cfg["cpu"]["policies"].as_arr()[0]["governor"].as_str() == "performance");
    CHECK(cfg["cpu"]["policies"].as_arr()[0]["maxFreqKhz"].as_int() == 4800000);
    CHECK(cfg["gpu"]["powerLimitW"].as_int() == 130);

    CHECK(cfg["cpu"]["policies"].as_arr()[0]["boost"].is_null());
    CHECK(cfg["cpu"]["policies"].as_arr()[0]["minFreqKhz"].is_null());
    {
        auto poll = st;
        auto& policies = poll.tuning["cpu"]["policies"].mut_arr();
        policies[0]["epp"] = "power";
        policies.insert(policies.begin(), rc::Json::parse(R"({"id":"policy9","governor":"powersave"})"));
        poll.tuning["amdPstate"] = "passive";
        poll.tuning["smu_last"] = rc::Json::parse(R"({"fastLimitMw":80000})");
        poll.sync_tuning_from_live(false);
        CHECK(poll.cpu_draft.size() == 2);
        CHECK(poll.cpu_draft[1].max_mhz == 4800);
        CHECK(poll.cpu_draft[1].epp == "power");
        CHECK(poll.amd_status_draft == "passive");
        CHECK(poll.cpu_power.limits[2].draft == 80000);
        auto delta = poll.build_tuning_config(true);
        CHECK(delta["cpu"]["policies"].as_arr().size() == 1);
        CHECK(delta["cpu"]["policies"].as_arr()[0]["id"].as_str() == st.cpu_live[0].id);
        CHECK(delta["smu"].as_obj().empty());
        poll.smu_draft.tctl_temp = 83;
        auto thermal = poll.build_tuning_config(true);
        CHECK(thermal["smu"].as_obj().size() == 1);
        CHECK(thermal["smu"]["tctlTemp"].as_int() == 83);
        poll.tuning["gpu"]["gpus"] = rc::Json::array();
        poll.sync_tuning_from_live(false);
        CHECK(!poll.gpu_draft.available);
        CHECK(poll.build_tuning_config(true)["gpu"].as_obj().empty());
        CHECK(poll.build_tuning_config(false)["smu"]["fastLimitMw"].as_int() == 80000);
    }

    // Locked core + memory clocks + power limit must survive live sync without snapping back
    auto& gpu0 = st.tuning["gpu"]["gpus"].mut_arr()[0];
    gpu0["lock_gpu_min_mhz"] = 2000;
    gpu0["lock_gpu_max_mhz"] = 2600;
    gpu0["lock_mem_min_mhz"] = 5000;
    gpu0["lock_mem_max_mhz"] = 5000;
    gpu0["power_limit_w"] = 130;
    st.sync_tuning_from_live(true);
    CHECK(st.gpu_draft.lock_core);
    CHECK(st.gpu_draft.lock_min_mhz == 2000);
    CHECK(st.gpu_draft.lock_max_mhz == 2600);
    CHECK(st.gpu_draft.mem_lock_mhz == 5000);
    CHECK(st.gpu_draft.power_w == 130);
    CHECK(st.pending_tuning_diffs().empty());

    gpu0["power_max_w"] = 175;
    gpu0["power_limit_w"] = 175;
    gpu0["software_cap_w"] = 175;
    gpu0["enforced_power_limit_w"] = 40;
    st.sync_tuning_from_live(true);
    CHECK(st.can_retry_gpu_power());
    CHECK(st.build_tuning_config(true)["gpu"]["powerLimitW"].is_null());
    auto retry = st.gpu_power_retry_config();
    CHECK(retry["gpu"]["powerLimitW"].as_int() == 175);
    CHECK(retry.as_obj().size() == 1 && retry["gpu"].as_obj().size() == 2);
    gpu0["enforced_power_limit_w"] = 175;
    st.sync_tuning_from_live(false);
    CHECK(!st.can_retry_gpu_power());

    // Hidden parent must disable child button interaction
    rc::ThemeEngine th;
    th.apply("dark", "#0A84FF");
    auto box = std::make_unique<rc::Box>(th.palette_ptr(), rc::Orientation::Horizontal, 4.0);
    auto* child_btn = box->add<rc::Button>(th.palette_ptr(), "Apply", rc::ButtonVariant::Primary);
    CHECK(child_btn->is_effectively_enabled());
    box->set_visible(false);
    CHECK(!child_btn->is_effectively_enabled());

    // Changing both power limit and clocks keeps all fields in build_tuning_config(true)
    st.gpu_draft.power_w = 100;
    st.gpu_draft.lock_min_mhz = 1800;
    auto combined_cfg = st.build_tuning_config(true);
    CHECK(combined_cfg["gpu"]["powerLimitW"].as_int() == 100);
    CHECK(combined_cfg["gpu"]["lockGpuClocks"]["min"].as_int() == 1800);
    CHECK(combined_cfg["gpu"]["lockGpuClocks"]["max"].as_int() == 2600);

    // Resetting locks emits both resetGpuClocks and resetMemoryClocks
    st.sync_tuning_from_live(true);
    st.gpu_draft.lock_core = false;
    st.gpu_draft.mem_lock_mhz = 0;
    auto reset_cfg = st.build_tuning_config(true);
    CHECK(reset_cfg["gpu"]["resetGpuClocks"].as_bool(false));
    CHECK(reset_cfg["gpu"]["resetMemoryClocks"].as_bool(false));

    st.pbo_draft.co_loaded = true;
    st.pbo_draft.per_core_co = {-20, -20, -20};
    int uni = 0;
    CHECK(st.pbo_draft.uniform_co(uni) && uni == -20);
    st.pbo_draft.per_core_co[1] = -15;
    CHECK(!st.pbo_draft.uniform_co(uni));

    rc::AppState::ChassisZoneDraft cz;
    cz.set_effect("off");
    CHECK(cz.brightness == 0);
    cz.set_color("#FF375F");
    CHECK(cz.effect == "static" && cz.brightness == 60);
    auto req = rc::AppState::make_chassis_request("front", cz);
    CHECK(req["action"].as_str() == "chassis");
    CHECK(req["zone"].as_str() == "front");
    CHECK(req["name"].as_str() == "static");

    std::vector<rc::CurvePt> pts = {{30, 20}, {60, 50}, {90, 100}};
    CHECK(rc::curve_duty(pts, 10.0) == 20);
    CHECK(rc::curve_duty(pts, 45.0) == 35);
    CHECK(rc::curve_duty(pts, 95.0) == 100);
    CHECK(rc::curve_duty({}, 50.0) == 0);
}

void test_text_engine_lazy_cjk_and_metrics() {
    auto& te = rc::TextEngine::instance();
    te.set_prefer_cjk(false);
    CHECK(!te.prefer_cjk());
    CHECK(!te.cjk_loaded());

    auto m_en = te.measure("CPU 45.0 C 5.2 GHz", 12.5, false, false);
    CHECK(m_en.width > 20.0 && m_en.height > 8.0);
    CHECK(m_en.ascent > 0.0);
    // Pure ASCII must NOT trigger lazy CJK font loading.
    CHECK(!te.cjk_loaded());

    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 240, 80);
    cairo_t* cr = cairo_create(surf);
    te.draw(cr, 10.0, 10.0, "RevoCtrl Live", 13.0, true, false, {1, 1, 1, 1}, 200.0, true);
    CHECK(!te.cjk_loaded());

    // Verify pixels were actually painted
    cairo_surface_flush(surf);
    const unsigned char* data = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    int non_zero = 0;
    for (int y = 0; y < 80; ++y) {
        for (int x = 0; x < 240; ++x) {
            if (data[y * stride + x * 4 + 3] > 0) ++non_zero;
        }
    }
    CHECK(non_zero > 20);

    // Regression: Cairo 2x scale draws + cache clear must not corrupt HarfBuzz metrics
    double before_w = te.measure("Quiet Office", 11.5, true, false).width;
    cairo_save(cr);
    cairo_scale(cr, 2.0, 2.0);
    te.draw(cr, 4.0, 4.0, "65°", 22.0, true, true, {1, 1, 1, 1});
    cairo_restore(cr);
    te.clear_cache();
    double after_w = te.measure("Quiet Office", 11.5, true, false).width;
    CHECK_NEAR(before_w, after_w, 1e-4);
    double w1 = te.measure("5400 MHz", 13.0, true, true).width;
    double w2 = te.measure("5400 MHz", 26.0, true, true).width;
    CHECK_NEAR(w2, 2.0 * w1, 0.2);

    // Wrap + caret roundtrip
    auto wrapped = te.wrap_lines("one two three four five six seven eight", 12.0, false, false, 80.0);
    CHECK(wrapped.size() >= 2);
    double cx_mid = te.caret_x("RevoCtrl", 4, 12.5, false, false);
    double cx_end = te.caret_x("RevoCtrl", 8, 12.5, false, false);
    CHECK(cx_mid > 0.0 && cx_end > cx_mid);
    CHECK(te.hit_caret("RevoCtrl", 12.5, false, false, 0.0) == 0);
    CHECK(te.hit_caret("RevoCtrl", 12.5, false, false, cx_mid) == 4);
    CHECK(te.hit_caret("RevoCtrl", 12.5, false, false, 9999.0) == 8);

    // Measuring or drawing CJK triggers lazy CJK font load cleanly
    auto m_zh = te.measure("精简面板", 12.5, false, false);
    CHECK(m_zh.width > 10.0 && m_zh.height > 8.0);
    te.draw(cr, 10.0, 40.0, "精简面板", 12.5, false, false, {1, 1, 1, 1});
    CHECK(te.cjk_loaded());

    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    te.clear_cache();
}

void test_two_fan_state() {
    rc::AppState st;
    st.telemetry = rc::Json::parse(R"({"temperatures":[{"chip":"amdgpu","celsius":34}]})");
    st.fan = rc::Json::parse(R"({
        "active":{"channel":"tuxedo/fan1","kind":"manual","duty":65},
        "active_channels":{
            "tuxedo/fan1":{"kind":"manual","duty":65},
            "tuxedo/fan2":{"kind":"curve","source":"gpu","temp_c":80,
                           "points":[{"c":35,"duty":30},{"c":80,"duty":82}]}
        },
        "channels":[{"id":"tuxedo/fan1","duty":40},{"id":"tuxedo/fan2","duty":82}]
    })");
    st.fan_channel = "tuxedo/fan2";
    st.sync_selected_fan(true);
    CHECK(st.fan_mode == "curve" && st.fan_source == "gpu");
    CHECK(st.fan_points.size() == 2 && st.fan_points[1].duty == 82);
    CHECK(st.fan_curve_temp() == 80.0);
    st.fan_channel = "tuxedo/fan1";
    st.sync_selected_fan(true);
    CHECK(st.fan_mode == "manual" && st.fan_manual_duty == 65);
    CHECK(st.live_fan_duty() == 40);
    CHECK(st.fan_mode_confirmed());
    st.fan_manual_duty = 41;
    CHECK(!st.fan_mode_confirmed());
    rc::I18n i18n;
    i18n.zh = true;
    auto modes = rc::fan_mode_options(st, i18n);
    CHECK(modes.size() == 4 && modes.front().second == "软件自动" && modes.back().second == "BIOS 自动");
    st.fan_mode = "software_auto";
    CHECK(!st.fan_mode_confirmed());
    st.fan["active_channels"][st.fan_channel]["kind"] = "software_auto";
    st.sync_selected_fan(true);
    CHECK(st.fan_mode_confirmed() && st.fan_manual_duty == 41 && st.fan_points.size() == 2);
    st.fan_channel = "hwmon0/pwm1";
    CHECK(rc::fan_mode_options(st, i18n).size() == 3);
    CHECK(!st.fan_restore_status());
    st.fan["restoring"] = true;
    CHECK(std::string(st.fan_restore_status()) == "Restoring...");
    st.fan["restore_failed"] = true;
    CHECK(std::string(st.fan_restore_status()) == "Restore failed");
}

void test_view_replacement_during_click() {
    rc::ThemeEngine theme;
    rc::WindowRoot root(theme.palette_ptr(), nullptr);
    auto button = std::make_unique<rc::Button>(theme.palette_ptr(), "Expand");
    auto* b = button.get();
    bool clicked = false;
    b->set_on_click([&]() {
        root.set_content(nullptr);
        clicked = true;
    });
    root.set_content(std::move(button));
    b->layout({0, 0, 100, 40});
    CHECK(b->on_mouse_down(10, 10, rc::MouseLeft, 0));
    CHECK(b->on_mouse_up(10, 10, rc::MouseLeft));
    CHECK(clicked);

    auto bar = std::make_unique<rc::SegmentedBar>(theme.palette_ptr());
    auto* seg = bar.get();
    std::string selected;
    seg->set_on_change([&](const std::string& id) {
        root.set_content(nullptr);
        selected = id;
    });
    root.set_content(std::move(bar));
    seg->set_active("monitor", true);
    CHECK(selected == "monitor");
}

void test_fan_mode_clicks() {
    rc::AppState st;
    st.fan_channel = "tuxedo/fan1";
    st.fan_mode = "manual";
    st.fan_manual_duty = 41;
    rc::I18n i18n;
    rc::ThemeEngine theme;
    theme.apply("dark", "#0A84FF");
    std::vector<std::string> sent;
    rc::AppActions act;
    act.fan_auto = [&]() { sent.push_back("bios"); };
    act.fan_software_auto = [&](const std::string& ch) {
        CHECK(ch == st.fan_channel);
        sent.push_back("software_auto");
    };
    act.fan_curve = [&](const std::string& ch, const std::string&, const std::vector<rc::CurvePt>&, bool immediate) {
        CHECK(ch == st.fan_channel && immediate);
        sent.push_back("curve");
    };
    act.fan_manual = [&](const std::string& ch, int duty, bool immediate) {
        CHECK(ch == st.fan_channel && duty == 41 && immediate);
        sent.push_back("manual");
    };
    rc::WindowRoot root(theme.palette_ptr(), nullptr);
    rc::FullView view(&st, &i18n, &theme, act);
    root.set_content(view.take_widget());
    view.refresh();
    root.handle_resize(1120, 760, 1.0);
    root.relayout_now();
    auto find_fan_bar = [](auto& self, rc::Widget* w) -> rc::SegmentedBar* {
        if (auto* card = dynamic_cast<rc::Card*>(w)) {
            if (card->title_label()->text() == "Built-in Fans") {
                for (const auto& child : card->body()->children()) {
                    if (auto* bar = dynamic_cast<rc::SegmentedBar*>(child.get())) return bar;
                }
            }
        }
        for (const auto& child : w->children()) {
            if (auto* bar = self(self, child.get())) return bar;
        }
        return nullptr;
    };
    auto* bar = find_fan_bar(find_fan_bar, view.widget());
    CHECK(bar != nullptr);
    if (!bar) return;
    for (double fraction : {0.16, 0.63, 0.42, 0.63, 0.89}) {
        const auto rect = bar->bounds();
        double x = rect.x + rect.w * fraction, y = rect.y + rect.h / 2;
        root.handle_pointer_button(x, y, rc::MouseLeft, true, 1);
        root.handle_pointer_button(x, y, rc::MouseLeft, false, 2);
        view.refresh();
        root.relayout_now();
    }
    CHECK(sent == std::vector<std::string>({"software_auto", "manual", "curve", "manual", "bios"}));
}

void test_fan_curve_widget() {
    rc::ThemeEngine theme;
    theme.apply("dark", "#0A84FF");

    int cb_count = 0;
    int last_sel = -1;
    std::vector<rc::CurvePt> last_pts;
    rc::FanCurveWidget fc(theme.palette_ptr(), [&](const std::vector<rc::CurvePt>& pts, int sel) {
        ++cb_count;
        last_pts = pts;
        last_sel = sel;
    }, 180);

    std::vector<rc::CurvePt> init_pts = {{30, 20}, {60, 50}, {90, 100}};
    fc.set_data(init_pts, 52.0, false);
    fc.layout({0.0, 0.0, 320.0, 180.0});

    // Click empty area near 45°C, 40% to insert point
    double add_x = fc.x_of(45, 320);
    double add_y = fc.y_of(40, 180);
    CHECK(fc.on_mouse_down(add_x, add_y, rc::MouseLeft, rc::ModNone));
    CHECK(fc.points().size() == 4);
    CHECK(fc.selected() == 1);
    CHECK(cb_count >= 1);

    // Drag inserted point beyond neighbor 60°C -> must clamp <= 59°C
    double over_x = fc.x_of(80, 320);
    double over_y = fc.y_of(70, 180);
    CHECK(fc.on_mouse_move(over_x, over_y));
    CHECK(fc.points()[1].c < 60);
    // Repeated mouse moves within the same clamped (c, duty) cell must not re-fire on_change
    int after_drag_cb = cb_count;
    CHECK(fc.on_mouse_move(over_x + 0.1, over_y));
    CHECK(cb_count == after_drag_cb);
    CHECK(fc.on_mouse_up(over_x, over_y, rc::MouseLeft));

    // Right-click deletes point down to 2, then stops deleting
    double del_x = fc.x_of(fc.points()[1].c, 320);
    double del_y = fc.y_of(fc.points()[1].duty, 180);
    CHECK(fc.on_mouse_down(del_x, del_y, rc::MouseRight, rc::ModNone));
    CHECK(fc.points().size() == 3);

    double del2_x = fc.x_of(fc.points()[1].c, 320);
    double del2_y = fc.y_of(fc.points()[1].duty, 180);
    CHECK(fc.on_mouse_down(del2_x, del2_y, rc::MouseRight, rc::ModNone));
    CHECK(fc.points().size() == 2);

    // Should refuse to delete below 2 points
    double del3_x = fc.x_of(fc.points()[0].c, 320);
    double del3_y = fc.y_of(fc.points()[0].duty, 180);
    CHECK(!fc.on_mouse_down(del3_x, del3_y, rc::MouseRight, rc::ModNone));
    CHECK(fc.points().size() == 2);

    // Render onto offscreen surface
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 320, 180);
    cairo_t* cr = cairo_create(surf);
    fc.paint(cr, {0, 0, 320, 180});
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
}

void test_ui_layout_hittest_and_scroll_guard() {
    rc::ThemeEngine theme;
    theme.apply("dark", "#0A84FF");
    const auto* pal = theme.palette_ptr();

    // 1. WrapBox & ResponsiveGrid measurement
    rc::WrapBox wrap(pal, 6.0, 6.0);
    for (int i = 0; i < 6; ++i) {
        wrap.add<rc::Button>(pal, "PresetItem", rc::ButtonVariant::Chip);
    }
    auto s_wide = wrap.measure(500.0, 500.0);
    auto s_narrow = wrap.measure(140.0, 500.0);
    CHECK(s_narrow.h > s_wide.h);

    rc::ResponsiveGrid grid(pal, 3, 275.0, 12.0, 12.0);
    CHECK(grid.column_count(960.0) == 3);
    CHECK(grid.column_count(620.0) == 2);
    CHECK(grid.column_count(360.0) == 1);

    // 2. WindowRoot + ScrollView + wheel-guard over CapsuleSlider + Expander + Controls
    rc::WindowRoot root(pal, nullptr);
    auto scroll = std::make_unique<rc::ScrollView>(pal);
    auto* scroll_ptr = scroll.get();
    auto body = std::make_unique<rc::Box>(pal, rc::Orientation::Vertical, 10.0, rc::Insets(12.0));
    auto* body_ptr = body.get();

    double slider_val = 50.0;
    auto* slider = body_ptr->add<rc::CapsuleSlider>(pal, "Max Freq", 0.0, 100.0, 5.0);
    slider->set_value(50.0);
    slider->set_on_change([&](double v) { slider_val = v; });

    bool toggled = false;
    auto* sw = body_ptr->add<rc::SwitchToggle>(pal, false);
    sw->set_on_toggle([&](bool on) { toggled = on; });

    std::string seg_val = "bal";
    auto* seg = body_ptr->add<rc::SegmentedBar>(pal, std::vector<std::pair<std::string, std::string>>{
        {"low", "Low"}, {"bal", "Balanced"}, {"perf", "Performance"}
    });
    seg->set_active("bal");
    seg->set_on_change([&](const std::string& id) { seg_val = id; });

    int step_val = -15;
    auto* stepper = body_ptr->add<rc::Stepper>(pal, -50, 30, 5, -15);
    stepper->set_on_change([&](int v) { step_val = v; });

    auto* input = body_ptr->add<rc::TextInput>(pal, "Search...");
    std::string submitted;
    input->set_on_submit([&](const std::string& s) { submitted = s; });

    auto* exp = body_ptr->add<rc::Expander>(pal, "Advanced", false);
    auto exp_inner = std::make_unique<rc::Box>(pal, rc::Orientation::Vertical, 6.0);
    exp_inner->add<rc::Label>(pal, "Hidden details", 12.0);
    exp_inner->set_fixed_size(-1.0, 120.0);
    exp->set_content(std::move(exp_inner));

    // Add extra spacers so ScrollView definitely overflows 460x300
    for (int i = 0; i < 12; ++i) {
        body_ptr->add<rc::Button>(pal, "Item " + std::to_string(i), rc::ButtonVariant::Default);
    }

    scroll_ptr->set_content(std::move(body));
    root.set_content(std::move(scroll));
    root.handle_resize(460, 320, 1.0);
    root.relayout_now();

    CHECK(scroll_ptr->content_height() > scroll_ptr->bounds().h);

    // Wheel over CapsuleSlider must scroll ScrollView and NOT modify slider value!
    double sx = slider->bounds().x + slider->bounds().w * 0.5;
    double sy = slider->bounds().y + slider->bounds().h * 0.5;
    root.handle_scroll(sx, sy, 0.0, 60.0);
    CHECK(scroll_ptr->scroll_y() > 0.0);
    CHECK_NEAR(slider_val, 50.0, 1e-6);

    // Scroll back to top and drag CapsuleSlider horizontally
    scroll_ptr->set_scroll_y(0.0);
    root.relayout_now();
    sx = slider->bounds().x + slider->bounds().w * 0.8;
    sy = slider->bounds().y + slider->bounds().h * 0.5;
    root.handle_pointer_button(sx, sy, rc::MouseLeft, true, 1);
    root.handle_pointer_button(sx, sy, rc::MouseLeft, false, 2);
    CHECK(slider_val > 50.0);
    CHECK(std::fmod(slider_val, 5.0) == 0.0);

    // Click SwitchToggle
    double swx = sw->bounds().x + sw->bounds().w * 0.5;
    double swy = sw->bounds().y + sw->bounds().h * 0.5;
    root.handle_pointer_button(swx, swy, rc::MouseLeft, true, 3);
    root.handle_pointer_button(swx, swy, rc::MouseLeft, false, 4);
    CHECK(toggled);

    // Click right-most item of SegmentedBar ("perf")
    double segx = seg->bounds().x + seg->bounds().w * 0.85;
    double segy = seg->bounds().y + seg->bounds().h * 0.5;
    root.handle_pointer_button(segx, segy, rc::MouseLeft, true, 5);
    root.handle_pointer_button(segx, segy, rc::MouseLeft, false, 6);
    CHECK(seg_val == "perf");

    // Click Stepper '+' zone (right side)
    double stx = stepper->bounds().x + stepper->bounds().w - 6.0;
    double sty = stepper->bounds().y + stepper->bounds().h * 0.5;
    root.handle_pointer_button(stx, sty, rc::MouseLeft, true, 7);
    root.handle_pointer_button(stx, sty, rc::MouseLeft, false, 8);
    CHECK(step_val == -10);

    // Focus TextInput and type + BackSpace + Return
    double ix = input->bounds().x + 12.0;
    double iy = input->bounds().y + input->bounds().h * 0.5;
    root.handle_pointer_button(ix, iy, rc::MouseLeft, true, 9);
    root.handle_pointer_button(ix, iy, rc::MouseLeft, false, 10);
    root.handle_key('a', rc::ModNone, "a", true);
    root.handle_key('b', rc::ModNone, "b", true);
    root.handle_key('c', rc::ModNone, "c", true);
    root.handle_key(rc::keysym::BackSpace, rc::ModNone, "", true);
    root.handle_key(rc::keysym::Return, rc::ModNone, "", true);
    CHECK(input->text() == "ab");
    CHECK(submitted == "ab");

    // Expander collapsed vs expanded height
    double collapsed_h = exp->measure(400.0, 500.0).h;
    exp->set_expanded(true, false);
    double expanded_h = exp->measure(400.0, 500.0).h;
    CHECK(expanded_h > collapsed_h + 80.0);

    // Dropdown + DropdownOverlay open/select
    std::string drop_val = "a";
    auto* drop = body_ptr->add<rc::Dropdown>(pal);
    drop->set_items({{"a", "Alpha"}, {"b", "Beta"}, {"c", "Gamma"}});
    drop->set_selected("a");
    drop->set_on_change([&](const std::string& id) { drop_val = id; });

    // ColorPopup open & escape close
    std::string picked_hex;
    auto* cbtn = body_ptr->add<rc::ColorButton>(pal, "#32D4FF");
    cbtn->set_on_change([&](const std::string& h) { picked_hex = h; });

    // HexTextView scrolling
    auto* hexv = body_ptr->add<rc::HexTextView>(pal, 60.0);
    hexv->set_text("00: 11 22\n01: 33 44\n02: 55 66\n03: 77 88\n04: 99 AA\n05: BB CC\n");

    root.relayout_now();
    root.show_dropdown(drop, drop->items(), drop->selected_id(), [&](const std::string& id) {
        drop->set_selected(id, true);
    });
    root.handle_key(rc::keysym::Escape, rc::ModNone, "", true);

    int pbo_out = -15;
    root.show_pbo_popup(cbtn, 3, -15, [&](int v) { pbo_out = v; });
    root.handle_key(rc::keysym::Escape, rc::ModNone, "", true);

    root.show_color_popup(cbtn, "#32D4FF", [&](const std::string& h) { picked_hex = h; });
    root.handle_key(rc::keysym::Escape, rc::ModNone, "", true);

    // Light theme palette check
    theme.apply("light", "#FF375F");
    CHECK(!theme.palette().dark);
    CHECK(theme.palette().accent == "#FF375F");

    // Full paint pass on WindowRoot (including toast + popups)
    root.show_toast("Test Toast", false, 0);
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 460, 320);
    cairo_t* cr = cairo_create(surf);
    root.paint_now(cr, 460, 320);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
}

void test_ipc_socket_path_env() {
    const char* old = std::getenv("REVO_CTRL_SOCK");
    std::string saved = old ? old : "";
    setenv("REVO_CTRL_SOCK", "/tmp/test-revo-ctrl-123.sock", 1);
    CHECK(rc::IpcClient::default_socket_path() == "/tmp/test-revo-ctrl-123.sock");
    if (old) {
        setenv("REVO_CTRL_SOCK", saved.c_str(), 1);
    } else {
        unsetenv("REVO_CTRL_SOCK");
    }
}

void test_pbo_multi_select_and_ccd_workflow() {
    rc::AppState st;
    st.pbo = rc::Json::parse(R"({
        "available": true,
        "codename": "GraniteRidge",
        "physical_cores": 16
    })");
    st.pbo_last = rc::Json::parse(R"({
        "per_core_co": [-10, -10, -10, -10, -10, -10, -10, -10, 0, 0, 0, 0, 0, 0, 0, 0]
    })");
    st.pbo_draft.available = true;
    st.pbo_draft.codename = "GraniteRidge";
    st.pbo_draft.physical_cores = 16;
    st.pbo_draft.co_loaded = true;
    st.pbo_draft.per_core_co = {-10, -10, -10, -10, -10, -10, -10, -10, 0, 0, 0, 0, 0, 0, 0, 0};

    rc::I18n i18n;
    i18n.set_preference("en");
    rc::ThemeEngine theme;
    theme.apply("dark", "#0A84FF");
    rc::AppActions act;
    rc::Json applied_cfg;
    act.pbo_apply = [&](const rc::Json& cfg) { applied_cfg = cfg; };

    rc::WindowRoot root(theme.palette_ptr(), nullptr);
    rc::FullView fv(&st, &i18n, &theme, act);
    root.set_content(fv.take_widget());
    fv.refresh();
    root.handle_resize(1120, 1400, 1.0);
    root.relayout_now();

    auto find_btn = [](auto& self, rc::Widget* w, const std::string& lbl, bool visible_only) -> rc::Button* {
        if (!w || (visible_only && !w->visible())) return nullptr;
        if (auto* b = dynamic_cast<rc::Button*>(w)) {
            if (b->label() == lbl) return b;
        }
        for (const auto& ch : w->children()) {
            if (auto* hit = self(self, ch.get(), lbl, visible_only)) return hit;
        }
        return nullptr;
    };
    auto find_all_btns = [](auto& self, rc::Widget* w, const std::string& lbl, std::vector<rc::Button*>& out) -> void {
        if (!w || !w->visible()) return;
        if (auto* b = dynamic_cast<rc::Button*>(w)) {
            if (b->label() == lbl) out.push_back(b);
        }
        for (const auto& ch : w->children()) {
            self(self, ch.get(), lbl, out);
        }
    };
    auto find_stepper_before = [](auto& self, rc::Widget* w, const std::string& sibling_lbl) -> rc::Stepper* {
        if (!w || !w->visible()) return nullptr;
        const auto& ch = w->children();
        rc::Stepper* last_sp = nullptr;
        for (size_t i = 0; i < ch.size(); ++i) {
            if (auto* sp = dynamic_cast<rc::Stepper*>(ch[i].get()); sp && sp->visible()) {
                last_sp = sp;
            }
            if (auto* b = dynamic_cast<rc::Button*>(ch[i].get())) {
                if (b->visible() && b->label() == sibling_lbl && last_sp) return last_sp;
            }
            if (auto* hit = self(self, ch[i].get(), sibling_lbl)) return hit;
        }
        return nullptr;
    };
    auto click_w = [&](rc::Widget* w) {
        CHECK(w != nullptr);
        if (!w) return;
        root.relayout_now();
        double cx = w->bounds().x + w->bounds().w * 0.5;
        double cy = w->bounds().y + w->bounds().h * 0.5;
        root.handle_pointer_button(cx, cy, rc::MouseLeft, true, 1);
        root.handle_pointer_button(cx, cy, rc::MouseLeft, false, 2);
        root.relayout_now();
    };

    // 1. Click "Set Multiple"
    auto* btn_multi = find_btn(find_btn, fv.widget(), "Set Multiple", true);
    CHECK(btn_multi != nullptr);
    click_w(btn_multi);

    auto* btn_confirm = find_btn(find_btn, fv.widget(), "Confirm", true);
    auto* btn_cancel = find_btn(find_btn, fv.widget(), "Cancel", true);
    CHECK(btn_confirm != nullptr && !btn_confirm->enabled());
    CHECK(btn_cancel != nullptr && btn_cancel->enabled());

    // 2. Select CCD0 (cores 0..7) + individual cores C8 and C10
    auto* btn_ccd0 = find_btn(find_btn, fv.widget(), "CCD0", true);
    auto* tile_c8 = find_btn(find_btn, fv.widget(), "C8", true);
    auto* tile_c10 = find_btn(find_btn, fv.widget(), "C10", true);
    click_w(btn_ccd0);
    click_w(tile_c8);
    click_w(tile_c10);
    CHECK(btn_ccd0 && btn_ccd0->active());
    CHECK(tile_c8 && tile_c8->active());
    CHECK(tile_c10 && tile_c10->active());
    CHECK(btn_confirm->enabled());

    // 3. Set value: click preset "-25", then step '-' to -26; verify not yet committed and survives refresh()
    auto* chip_m25 = find_btn(find_btn, fv.widget(), "-25", true);
    click_w(chip_m25);
    CHECK(st.pbo_draft.per_core_co[0] == -10);
    auto* co_stepper = find_stepper_before(find_stepper_before, fv.widget(), "Confirm");
    CHECK(co_stepper != nullptr && co_stepper->value() == -25);
    if (co_stepper) {
        double mx = co_stepper->bounds().x + 6.0;
        double my = co_stepper->bounds().y + co_stepper->bounds().h * 0.5;
        root.handle_pointer_button(mx, my, rc::MouseLeft, true, 3);
        root.handle_pointer_button(mx, my, rc::MouseLeft, false, 4);
        CHECK(co_stepper->value() == -26);
    }
    fv.refresh(); // Simulate telemetry tick
    CHECK(co_stepper && co_stepper->value() == -26);

    // Paint check while selection highlights are active
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1120, 760);
    cairo_t* cr = cairo_create(surf);
    root.paint_now(cr, 1120, 760);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    root.handle_resize(1120, 1400, 1.0);

    // 4. Click Confirm -> applies -26 only to CCD0 + C8 + C10
    click_w(btn_confirm);
    for (int c = 0; c < 8; ++c) CHECK(st.pbo_draft.per_core_co[c] == -26);
    CHECK(st.pbo_draft.per_core_co[8] == -26);
    CHECK(st.pbo_draft.per_core_co[9] == 0);
    CHECK(st.pbo_draft.per_core_co[10] == -26);
    CHECK(st.pbo_draft.per_core_co[11] == 0);
    CHECK(find_btn(find_btn, fv.widget(), "Set Multiple", true) != nullptr);

    auto find_card = [](auto& self, rc::Widget* w, const std::string& title) -> rc::Card* {
        if (!w) return nullptr;
        if (auto* c = dynamic_cast<rc::Card*>(w)) {
            if (c->title_label() && c->title_label()->text() == title) return c;
        }
        for (const auto& ch : w->children()) {
            if (auto* hit = self(self, ch.get(), title)) return hit;
        }
        return nullptr;
    };
    auto* pbo_card = find_card(find_card, fv.widget(), "AMD PBO & CO");
    CHECK(pbo_card != nullptr);

    // 5. Normal mode CCD1 '-' button shifts C8..C15 by -1; CCD1 reset restores C8..C15 to baseline
    std::vector<rc::Button*> dec_btns, rst_btns;
    find_all_btns(find_all_btns, pbo_card, "-", dec_btns);
    find_all_btns(find_all_btns, pbo_card, "↻", rst_btns);
    CHECK(dec_btns.size() == 2 && rst_btns.size() == 2);
    if (dec_btns.size() == 2 && rst_btns.size() == 2) {
        click_w(dec_btns[1]);
        CHECK(st.pbo_draft.per_core_co[8] == -27);
        CHECK(st.pbo_draft.per_core_co[9] == -1);
        CHECK(st.pbo_draft.per_core_co[0] == -26);
        click_w(rst_btns[1]);
        for (int c = 8; c < 16; ++c) CHECK(st.pbo_draft.per_core_co[c] == 0);
        CHECK(st.pbo_draft.per_core_co[0] == -26);
    }

    // 6. Cancel leaves draft unchanged; Discard restores full baseline
    click_w(find_btn(find_btn, fv.widget(), "Set Multiple", true));
    click_w(find_btn(find_btn, fv.widget(), "CCD1", true));
    click_w(find_btn(find_btn, fv.widget(), "-20", true));
    click_w(find_btn(find_btn, fv.widget(), "Cancel", true));
    CHECK(st.pbo_draft.per_core_co[8] == 0);

    auto* btn_discard = find_btn(find_btn, fv.widget(), "Discard", true);
    CHECK(btn_discard != nullptr && btn_discard->enabled());
    click_w(btn_discard);
    for (int c = 0; c < 8; ++c) CHECK(st.pbo_draft.per_core_co[c] == -10);
    for (int c = 8; c < 16; ++c) CHECK(st.pbo_draft.per_core_co[c] == 0);
}

void test_gpu_power_and_clock_apply_workflow() {
    rc::AppState st;
    st.tuning = rc::Json::parse(R"({
        "amdPstate": "active",
        "cpu": {"policies": []},
        "gpu": {
            "gpus": [{
                "index": 0,
                "name": "NVIDIA GeForce RTX 5090 Laptop GPU",
                "power_min_w": 5,
                "power_max_w": 175,
                "power_default_w": 95,
                "power_draw_w": 27.4,
                "enforced_power_limit_w": 95.0,
                "persistence": "Disabled",
                "sm_max_mhz": 3090,
                "supported_mem_clocks": [9001, 5000, 810, 405]
            }]
        }
    })");
    st.sync_tuning_from_live(true);
    CHECK(!st.gpu_draft.lock_core);
    CHECK(st.gpu_draft.power_w == 95);

    rc::I18n i18n;
    i18n.set_preference("en");
    rc::ThemeEngine theme;
    theme.apply("dark", "#0A84FF");

    int apply_calls = 0;
    rc::Json applied_cfg;
    rc::AppActions act;
    act.apply_tuning = [&](bool only_changed) {
        ++apply_calls;
        applied_cfg = st.build_tuning_config(only_changed);
    };

    act.retry_gpu_power = [&]() { applied_cfg = st.gpu_power_retry_config(); };

    rc::FullView fv(&st, &i18n, &theme, act);
    rc::WindowRoot root(theme.palette_ptr());
    root.set_content(fv.take_widget());
    root.handle_resize(1280, 1400, 1.0);
    fv.refresh();
    root.relayout_now();

    auto find_card = [](auto& self, rc::Widget* w, const std::string& title) -> rc::Card* {
        if (!w) return nullptr;
        if (auto* c = dynamic_cast<rc::Card*>(w)) {
            if (c->title_label() && c->title_label()->text() == title) return c;
        }
        for (const auto& ch : w->children()) {
            if (auto* hit = self(self, ch.get(), title)) return hit;
        }
        return nullptr;
    };
    auto collect_sliders = [](auto& self, rc::Widget* w, std::vector<rc::CapsuleSlider*>& out) -> void {
        if (!w || !w->visible()) return;
        if (auto* s = dynamic_cast<rc::CapsuleSlider*>(w)) out.push_back(s);
        for (const auto& ch : w->children()) self(self, ch.get(), out);
    };
    auto find_btn = [](auto& self, rc::Widget* w, const std::string& lbl) -> rc::Button* {
        if (!w || !w->visible()) return nullptr;
        if (auto* b = dynamic_cast<rc::Button*>(w)) {
            if (b->label() == lbl) return b;
        }
        for (const auto& ch : w->children()) {
            if (auto* hit = self(self, ch.get(), lbl)) return hit;
        }
        return nullptr;
    };

    auto* gpu_card = find_card(find_card, fv.widget(), "NVIDIA RTX GPU");
    CHECK(gpu_card != nullptr);
    std::vector<rc::CapsuleSlider*> sliders;
    collect_sliders(collect_sliders, gpu_card, sliders);
    // Power Limit, Min Clock, Max Clock must all be visible & enabled even when lock_core is initially false
    CHECK(sliders.size() == 3);
    if (sliders.size() != 3) return;
    CHECK(sliders[0]->is_effectively_enabled());
    CHECK(sliders[1]->is_effectively_enabled());
    CHECK(sliders[2]->is_effectively_enabled());

    // Drag Power Limit slider to ~40% of width
    {
        auto b = sliders[0]->bounds();
        double tx = b.x + b.w * 0.4;
        double ty = b.y + b.h * 0.75;
        root.handle_pointer_button(tx, ty, rc::MouseLeft, true, 1);
        root.handle_pointer_button(tx, ty, rc::MouseLeft, false, 2);
    }
    CHECK(st.gpu_draft.power_w != 95);

    // Drag Max Clock slider -> must auto-enable lock_core and stage GPU Clock diff
    {
        auto b = sliders[2]->bounds();
        double tx = b.x + b.w * 0.6;
        double ty = b.y + b.h * 0.75;
        root.handle_pointer_button(tx, ty, rc::MouseLeft, true, 3);
        root.handle_pointer_button(tx, ty, rc::MouseLeft, false, 4);
    }
    CHECK(st.gpu_draft.lock_core);
    CHECK(st.gpu_draft.lock_max_mhz < 3090);

    // Click memory clock chip "5000"
    auto* chip_5000 = find_btn(find_btn, gpu_card, "5000");
    CHECK(chip_5000 != nullptr && chip_5000->is_effectively_enabled());
    if (chip_5000) {
        auto b = chip_5000->bounds();
        root.handle_pointer_button(b.x + b.w * 0.5, b.y + b.h * 0.5, rc::MouseLeft, true, 5);
        root.handle_pointer_button(b.x + b.w * 0.5, b.y + b.h * 0.5, rc::MouseLeft, false, 6);
        root.relayout_now();
    }
    CHECK(st.gpu_draft.mem_lock_mhz == 5000);
    CHECK(st.has_pending_gpu_diffs());

    // GPU card header Apply button must now be visible and enabled, and trigger apply_tuning(true)
    auto* btn_gpu_apply = find_btn(find_btn, gpu_card, "Apply");
    CHECK(btn_gpu_apply != nullptr && btn_gpu_apply->is_effectively_enabled());
    if (btn_gpu_apply) {
        auto b = btn_gpu_apply->bounds();
        root.handle_pointer_button(b.x + b.w * 0.5, b.y + b.h * 0.5, rc::MouseLeft, true, 7);
        root.handle_pointer_button(b.x + b.w * 0.5, b.y + b.h * 0.5, rc::MouseLeft, false, 8);
    }
    CHECK(apply_calls == 1);
    CHECK(applied_cfg["gpu"]["powerLimitW"].as_int() == st.gpu_draft.power_w);
    CHECK(applied_cfg["gpu"]["lockGpuClocks"]["max"].as_int() == st.gpu_draft.lock_max_mhz);
    CHECK(applied_cfg["gpu"]["lockMemoryClocks"]["max"].as_int() == 5000);

    auto& row = st.tuning["gpu"]["gpus"].mut_arr()[0];
    row["power_limit_w"] = 175;
    row["software_cap_w"] = 175;
    row["enforced_power_limit_w"] = 40;
    st.sync_tuning_from_live(true);
    fv.refresh();
    root.relayout_now();
    auto* retry = find_btn(find_btn, gpu_card, "Retry Power");
    CHECK(retry && retry->is_effectively_enabled());
    if (retry) {
        auto b = retry->bounds();
        root.handle_pointer_button(b.x + b.w / 2, b.y + b.h / 2, rc::MouseLeft, true, 9);
        root.handle_pointer_button(b.x + b.w / 2, b.y + b.h / 2, rc::MouseLeft, false, 10);
    }
    CHECK(apply_calls == 1);
    CHECK(applied_cfg["gpu"]["powerLimitW"].as_int() == 175);
    CHECK(applied_cfg.as_obj().size() == 1 && applied_cfg["gpu"].as_obj().size() == 2);
    // The CPU controls live inside the existing collapsed section.
    auto* cpu = find_card(find_card, fv.widget(), "Power & CPU");
    CHECK(cpu);
    if (!cpu) return;
    rc::Expander* advanced = nullptr;
    for (const auto& child : cpu->body()->children()) {
        if (auto* exp = dynamic_cast<rc::Expander*>(child.get())) advanced = exp;
    }
    CHECK(advanced && !advanced->expanded());
    if (!advanced) return;
    const double collapsed = cpu->bounds().h;
    st.tuning["smu"] = rc::Json::parse(R"({"available":true})");
    st.sync_tuning_from_live(true);
    fv.refresh();
    root.relayout_now();
    CHECK_NEAR(cpu->bounds().h, collapsed, 0.1);
    advanced->set_expanded(true);
    root.relayout_now();
    std::vector<rc::CapsuleSlider*> limits;
    collect_sliders(collect_sliders, advanced->content(), limits);
    CHECK(limits.size() == 6);
    if (limits.size() != 6) return;
    CHECK(!limits[0]->enabled());
    CHECK_NEAR(limits[0]->bounds().h, sliders[0]->bounds().h, 0.01);
    for (const auto& row : advanced->content()->children()) {
        for (const auto& child : row->children()) {
            if (auto* sw = dynamic_cast<rc::SwitchToggle*>(child.get())) {
                auto b = sw->bounds();
                root.handle_pointer_button(b.x + b.w/2, b.y + b.h/2, rc::MouseLeft, true, 11);
                root.handle_pointer_button(b.x + b.w/2, b.y + b.h/2, rc::MouseLeft, false, 12);
            }
        }
    }
    CHECK(st.smu_draft.enabled);
    CHECK(st.pending_tuning_diffs().empty());
    auto drag = [&](size_t i, double ratio) {
        root.relayout_now();
        auto b = limits[i]->bounds();
        CHECK(limits[i]->is_effectively_enabled() && b.w > 100);
        root.handle_pointer_button(b.x + b.w * 0.2, b.y + b.h/2, rc::MouseLeft, true, 13);
        root.handle_pointer_move(b.x + b.w * ratio, b.y + b.h/2);
        root.handle_pointer_button(b.x + b.w * ratio, b.y + b.h/2, rc::MouseLeft, false, 14);
    };
    drag(2, 0.503);
    auto peak_only = st.build_tuning_config(true);
    CHECK(peak_only["smu"].as_obj().size() == 1);
    CHECK(peak_only["smu"]["fastLimitMw"].as_int() == 130700);
    CHECK(apply_calls == 1);
    auto left = limits[0]->bounds();
    root.handle_pointer_button(left.x + 0.01, left.y + left.h/2, rc::MouseLeft, true, 17);
    root.handle_pointer_button(left.x + 0.01, left.y + left.h/2, rc::MouseLeft, false, 18);
    CHECK(st.cpu_power.limits[0].draft == 10000);
    drag(0, 0.25);
    drag(1, 0.35);
    st.sync_tuning_from_live(false);
    fv.refresh();
    root.relayout_now();
    auto* apply = find_btn(find_btn, fv.widget(), "Apply Tuning (Root)");
    CHECK(apply && apply->is_effectively_enabled());
    if (apply) {
        auto b = apply->bounds();
        root.handle_pointer_button(b.x+b.w/2, b.y+b.h/2, rc::MouseLeft, true, 15);
        root.handle_pointer_button(b.x+b.w/2, b.y+b.h/2, rc::MouseLeft, false, 16);
    }
    CHECK(apply_calls == 2);
    CHECK(applied_cfg["smu"]["stapmLimitMw"].as_int() == 70000);
    CHECK(applied_cfg["smu"]["slowLimitMw"].as_int() == 94000);
    CHECK(applied_cfg["smu"]["fastLimitMw"].as_int() == 130700);
    CHECK(applied_cfg["smu"].as_obj().size() == 3);
    auto preset = st.build_tuning_config(false);
    CHECK(preset["smu"].as_obj().size() == 3);
    st.sync_tuning_from_live(true);
    CHECK(st.pending_tuning_diffs().empty());
    st.cpu_power.load(preset);
    CHECK(st.cpu_power.limits[2].draft == 130700);

    // A missing PL2 can move PL4 to index 1. Never guess based on its position.
    st.tuning["smu"]["available"] = false;
    st.tuning["power"] = rc::Json::parse(R"({"domains":[
        {"id":"intel-rapl:0:0","label":"core","constraints":[{"index":0,"name":"long_term","current_uw":5000000}]},
        {"id":"intel-rapl:0","label":"package-0","constraints":[
            {"index":0,"name":"long_term","current_uw":42000000},
            {"index":1,"name":"peak_power","current_uw":90000000,"min_power_uw":20000000,"max_power_uw":180000000}
        ]}]})");
    st.sync_tuning_from_live(true);
    fv.refresh();
    CHECK(!limits[1]->enabled() && limits[2]->enabled());
    CHECK_NEAR(limits[0]->value(), 42, 0.01);
    drag(2, 0.55);
    auto cfg = st.build_tuning_config(true);
    const auto& domains = cfg["power"]["domains"].as_arr();
    CHECK(cfg["smu"].as_obj().empty());
    CHECK(domains.size() == 1);
    if (domains.size() == 1) {
        CHECK(domains[0]["constraint"].as_int() == 1);
        CHECK(domains[0]["constraintName"].as_str() == "peak_power");
        CHECK(domains[0]["limitMw"].as_int() == 108000);
    }
    st.sync_tuning_from_live(true);
    st.cpu_power.load(cfg);
    CHECK(st.cpu_power.limits[2].draft == 108000);
    CHECK(st.cpu_power.limits[0].draft == 42000);
    st.tuning["power"] = rc::Json::object();
    st.sync_tuning_from_live(false);
    fv.refresh();
    CHECK(!limits[0]->enabled() && !limits[1]->enabled() && !limits[2]->enabled());
    CHECK(st.pending_tuning_diffs().empty());

}

void test_sys_monitor_and_monitor_view() {
    rc::SysMonitor mon;
    auto live = mon.tick_live();
    CHECK(live.mem_total_kib > 0);
    CHECK(!live.processes.empty());
    CHECK(!live.cores.empty());
    if (live.nv_gpu.active) {
        CHECK(live.nv_gpu.power_draw_w > 0.0 && live.nv_gpu.power_draw_w < 500.0);
    }

    std::string err;
    CHECK(!rc::SysMonitor::signal_process(1, 0, err));
    CHECK(!rc::SysMonitor::signal_app({}, 0, err));
    CHECK(!rc::SysMonitor::set_process_priority(1, 0, err));
    CHECK(!rc::SysMonitor::set_app_priority({}, 0, err));
    CHECK(rc::SysMonitor::format_bytes(1536ULL * 1024ULL * 1024ULL).find("GiB") != std::string::npos);

    std::string app_id;
    bool is_auto = false;
    CHECK(rc::SysMonitor::parse_systemd_app_id(
        "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-org.kde.konsole-48140.scope/tab(48151).scope",
        app_id, is_auto));
    CHECK(app_id == "org.kde.konsole" && !is_auto);
    CHECK(rc::SysMonitor::parse_systemd_app_id(
        "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-Sigma\\x20File\\x20Manager@abc123.service",
        app_id, is_auto));
    CHECK(app_id == "Sigma File Manager" && !is_auto);
    CHECK(rc::SysMonitor::parse_systemd_app_id(
        "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-awesun@autostart.service",
        app_id, is_auto));
    CHECK(app_id == "awesun" && is_auto);
    CHECK(!rc::SysMonitor::parse_systemd_app_id(
        "0::/user.slice/user-1000.slice/user@1000.service/app.slice/dsh-subprocess-18242-abc.scope",
        app_id, is_auto));
    // Hybrid cgroup v1+v2, XDG launcher prefixes (flatpak/gnome/dbus), and Snap scopes
    CHECK(rc::SysMonitor::parse_systemd_app_id(
        "12:pids:/user.slice\n0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-flatpak-org.mozilla.firefox-12345.scope\n",
        app_id, is_auto));
    CHECK(app_id == "org.mozilla.firefox" && !is_auto);
    CHECK(rc::SysMonitor::parse_systemd_app_id(
        "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-gnome-org.gnome.Nautilus-99.scope",
        app_id, is_auto));
    CHECK(app_id == "org.gnome.Nautilus" && !is_auto);
    CHECK(rc::SysMonitor::parse_systemd_app_id(
        "0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-dbus-:1.2-org.kde.spectacle@0.service",
        app_id, is_auto));
    CHECK(app_id == "org.kde.spectacle" && !is_auto);
    CHECK(rc::SysMonitor::parse_systemd_app_id(
        "0::/user.slice/user-1000.slice/user@1000.service/app.slice/snap.outlook-for-linux.outlook-for-linux-27df116b-19b6-40f6-9394-79f618dea68d.scope",
        app_id, is_auto));
    CHECK(app_id == "outlook-for-linux_outlook-for-linux" && !is_auto);
    CHECK(rc::SysMonitor::extract_app_slice_unit_path(
        "12:memory:/\n0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-org.kde.konsole-9796.scope/tab(10065).scope\n") ==
        "/user.slice/user-1000.slice/user@1000.service/app.slice/app-org.kde.konsole-9796.scope");

    // Per-process CPU % edge cases: normal delta, PID reuse (different starttime), newly-born bursty process
    double cpu_norm = rc::SysMonitor::compute_proc_cpu_pct(true, 1000, 50, 1000, 150, 400, true, 50.0, 100);
    CHECK(std::abs(cpu_norm - 25.0) < 0.01);
    double cpu_reuse_old = rc::SysMonitor::compute_proc_cpu_pct(true, 1000, 500, 2000, 80, 400, true, 50.0, 100);
    CHECK(std::abs(cpu_reuse_old - 0.0) < 0.01); // old process that started at t=20s < prev_uptime 50s
    double cpu_newborn = rc::SysMonitor::compute_proc_cpu_pct(false, 0, 0, 5050, 100, 400, true, 50.0, 100);
    CHECK(std::abs(cpu_newborn - 25.0) < 0.01); // born at t=50.5s >= prev_uptime 50s -> full 100 jiffies counted
    double cpu_first_tick = rc::SysMonitor::compute_proc_cpu_pct(false, 0, 0, 5050, 100, 400, false, 0.0, 100);
    CHECK(std::abs(cpu_first_tick - 0.0) < 0.01); // first tick has no prev window

    // Unreadable smaps_rollup fallback uses private RSS (raw - shared) instead of inflated RSS
    CHECK(rc::SysMonitor::fallback_private_rss_kib(8152, 7468) == 684);
    CHECK(rc::SysMonitor::fallback_private_rss_kib(0, 0) == 0);
    CHECK(rc::SysMonitor::fallback_private_rss_kib(400, 400) == 400);

    // Process tree diagram logic: hierarchy, guide masks, subtree sorting, collapse, filter ancestors, cycles
    {
        std::vector<rc::ProcessInfo> sample;
        auto mk = [](int pid, int ppid, const char* name, double cpu, uint64_t rss) {
            rc::ProcessInfo p;
            p.pid = pid; p.ppid = ppid; p.name = name; p.cmdline = name;
            p.user = "u"; p.cpu_pct = cpu; p.rss_kib = rss; p.threads = 1;
            return p;
        };
        sample.push_back(mk(1, 0, "systemd", 0.1, 100));
        sample.push_back(mk(10, 1, "konsole", 0.2, 50));
        sample.push_back(mk(11, 10, "bash", 0.0, 10));
        sample.push_back(mk(12, 11, "basalt", 2.0, 20000));
        sample.push_back(mk(20, 1, "firefox", 1.0, 5000));
        sample.push_back(mk(21, 20, "webcontent", 0.5, 3000));
        sample.push_back(mk(2, 0, "kthreadd", 0.0, 0));

        std::vector<rc::ProcessInfo> rows;
        std::vector<rc::ProcessTreeMeta> meta;
        std::unordered_set<int> collapsed;
        // Sort by Memory desc (col 5): systemd subtree > kthreadd; under systemd, konsole subtree (20060) > firefox (8000)
        rc::MonitorView::build_process_tree(sample, "", 5, true, collapsed, rows, meta);
        CHECK(rows.size() == 7 && meta.size() == 7);
        CHECK(rows[0].pid == 1 && meta[0].depth == 0 && meta[0].has_children && !meta[0].is_last);
        CHECK(rows[1].pid == 10 && meta[1].depth == 1 && !meta[1].is_last && meta[1].descendant_count == 2);
        CHECK(rows[2].pid == 11 && meta[2].depth == 2 && meta[2].is_last && ((meta[2].guide_mask & 1ULL) != 0));
        CHECK(rows[3].pid == 12 && meta[3].depth == 3 && meta[3].is_last && ((meta[3].guide_mask & 1ULL) != 0) && ((meta[3].guide_mask & 2ULL) == 0));
        CHECK(rows[4].pid == 20 && meta[4].depth == 1 && meta[4].is_last);
        CHECK(rows[5].pid == 21 && meta[5].depth == 2 && meta[5].is_last && meta[5].guide_mask == 0ULL);
        CHECK(rows[6].pid == 2 && meta[6].depth == 0 && meta[6].is_last);

        // Collapsing konsole (10) hides bash (11) and basalt (12)
        collapsed.insert(10);
        rc::MonitorView::build_process_tree(sample, "", 5, true, collapsed, rows, meta);
        CHECK(rows.size() == 5);
        CHECK(rows[1].pid == 10 && meta[1].collapsed && meta[1].descendant_count == 2);

        // Filtering for "basalt" keeps ancestor chain (1 -> 10 -> 11 -> 12) and auto-expands collapsed parent
        rc::MonitorView::build_process_tree(sample, "basalt", 5, true, collapsed, rows, meta);
        CHECK(rows.size() == 4);
        CHECK(rows[0].pid == 1 && meta[0].filter_context);
        CHECK(rows[1].pid == 10 && meta[1].filter_context && !meta[1].collapsed);
        CHECK(rows[2].pid == 11 && meta[2].filter_context);
        CHECK(rows[3].pid == 12 && !meta[3].filter_context);

        // Synthetic ppid cycle does not hang or drop nodes
        std::vector<rc::ProcessInfo> cyc = {mk(100, 101, "a", 0, 10), mk(101, 100, "b", 0, 10)};
        rc::MonitorView::build_process_tree(cyc, "", 1, false, {}, rows, meta);
        CHECK(rows.size() == 2);
    }

    auto hw = mon.scan_hardware();
    CHECK(hw.cpu.logical_threads > 0);
    CHECK(!hw.ccds.empty());
    CHECK(!hw.system.kernel.empty());

    rc::AppState st;
    rc::I18n i18n;
    i18n.set_preference("en");
    rc::ThemeEngine theme;
    theme.apply("dark", "#0A84FF");
    rc::AppActions act;
    rc::MonitorView mv(&st, &i18n, &theme, act);
    CHECK(mv.widget() != nullptr);

    rc::WindowRoot root(theme.palette_ptr());
    root.set_content(mv.take_widget());
    root.handle_resize(1120, 760, 1.0);
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1120, 760);
    cairo_t* cr = cairo_create(surf);
    root.paint_now(cr, 1120, 760);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
}

void test_json_hardening() {
    // Depth limit (64) must throw rather than overflow stack
    std::string deep(80, '[');
    deep += std::string(80, ']');
    bool threw = false;
    try {
        rc::Json::parse(deep);
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);

    // Invalid hex in \u escape must throw
    threw = false;
    try {
        rc::Json::parse("\"\\uZZZZ\"");
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);

    // Lone surrogate must throw
    threw = false;
    try {
        rc::Json::parse("\"\\uD800\"");
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);

    // Valid surrogate pair must decode to UTF-8
    auto emoji = rc::Json::parse("\"\\uD83D\\uDE00\"");
    CHECK(emoji.as_str() == "\xF0\x9F\x98\x80");

    // Round-trip double precision
    double pi = 3.141592653589793;
    auto dumped = rc::Json(pi).dump();
    auto parsed = rc::Json::parse(dumped);
    CHECK_NEAR(parsed.as_num(), pi, 1e-15);
}

} // namespace

int main() {
    test_view_replacement_during_click();
    test_json();
    test_json_hardening();
    test_i18n();
    test_state();
    test_text_engine_lazy_cjk_and_metrics();
    test_two_fan_state();
    test_fan_mode_clicks();
    test_fan_curve_widget();
    test_ui_layout_hittest_and_scroll_guard();
    test_ipc_socket_path_env();
    test_pbo_multi_select_and_ccd_workflow();
    test_gpu_power_and_clock_apply_workflow();
    test_sys_monitor_and_monitor_view();

    if (g_failures > 0) {
        std::cerr << "TOTAL FAILURES: " << g_failures << "\n";
        return 1;
    }
    std::cout << "ALL UI UNIT TESTS PASSED\n";
    return 0;
}
