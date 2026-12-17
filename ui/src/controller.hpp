#pragma once
#include "i18n.hpp"
#include "json.hpp"
#include "state.hpp"
#include "theme.hpp"
#include <functional>
#include <string>
#include <vector>

namespace rc {

struct AppActions {
    std::function<void(const std::string& profile)> set_power_profile;
    std::function<void(int pct)> set_brightness;
    std::function<void(const std::string& output, const std::string& mode_id)> set_refresh_rate;
    std::function<void(bool enabled)> set_touchpad;
    std::function<void()> read_gpu;
    std::function<void(bool enabled)> set_turbo_on_battery;

    std::function<void(bool only_changed)> apply_tuning;
    std::function<void()> retry_gpu_power;
    std::function<void()> discard_tuning;
    std::function<void()> refresh_tuning;
    std::function<void()> ensure_tuning;

    std::function<void()> pbo_read;
    std::function<void(const Json& cfg)> pbo_apply;

    std::function<void(const std::string& id)> apply_preset;
    std::function<void(const std::string& id)> load_preset;
    std::function<void(const std::string& name)> save_preset;
    std::function<void(const std::string& id)> delete_preset;

    std::function<void()> fan_auto;
    std::function<void(const std::string& channel)> fan_software_auto;
    std::function<void(const std::string& channel, int duty, bool immediate)> fan_manual;
    std::function<void(const std::string& channel, const std::string& source, const std::vector<CurvePt>& pts, bool immediate)> fan_curve;
    void apply_fan_mode(const AppState& st) const {
        const auto ch = st.fan_channel.empty() ? "tuxedo/fan1" : st.fan_channel;
        if (st.fan_mode == "auto" && fan_auto) fan_auto();
        else if (st.fan_mode == "software_auto" && fan_software_auto) fan_software_auto(ch);
        else if (st.fan_mode == "curve" && fan_curve) fan_curve(ch, st.fan_source, st.fan_points, true);
        else if (st.fan_mode == "manual" && fan_manual) fan_manual(ch, st.fan_manual_duty, true);
    }

    std::function<void()> fan_ec_dump;
    std::function<void(const std::string& cfg, const std::string& mode, const std::vector<CurvePt>& pts, const std::string& src, int duty)> fan_ec_apply;
    std::function<void()> fan_ec_restore;
    std::function<void(const std::string& cfg)> fan_ec_save;

    std::function<void()> cooler_scan;
    std::function<void(const std::string& path)> cooler_connect;
    std::function<void()> cooler_disconnect;
    std::function<void(const std::string& mode, int duty)> cooler_pump;
    std::function<void(int duty)> cooler_fan;
    std::function<void(bool enabled, const std::string& source, const std::vector<CurvePt>& pts)> cooler_curve;
    std::function<void(const std::string& zone, const std::string& mode, const std::string& color)> cooler_light;

    std::function<void(bool elevate)> lighting_connect;
    std::function<void()> lighting_read;
    std::function<void(const std::string& action, const Json& payload)> lighting_send;

    std::function<void(Json patch)> update_prefs;
    std::function<void(const std::string& mode)> switch_mode;
    std::function<void()> quit_all;
    std::function<void()> notify_draft_changed;
    std::function<void(const std::string& msg, bool is_error)> show_toast;
    std::function<void(std::vector<int> pids, int nice_val, const std::string& label)> elevate_priority;
};

inline const char* fan_mode_label(const std::string& mode, const I18n& i18n) {
    if (mode == "software_auto") return i18n.t("Software Auto");
    if (mode == "manual") return i18n.t("Manual");
    if (mode == "curve") return i18n.t("Curve");
    return i18n.t("BIOS Auto");
}

inline std::vector<std::pair<std::string, std::string>> fan_mode_options(const AppState& st, const I18n& i18n) {
    std::vector<std::pair<std::string, std::string>> options;
    if (st.fan_channel.rfind("tuxedo/", 0) == 0) {
        options.emplace_back("software_auto", fan_mode_label("software_auto", i18n));
    }
    for (const char* id : {"curve", "manual", "auto"}) {
        options.emplace_back(id, fan_mode_label(id, i18n));
    }
    return options;
}

} // namespace rc
