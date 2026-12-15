#pragma once
#include "json.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace rc {

struct Sample {
    int64_t time_ms = 0;
    double value = 0.0;
};

struct CurvePt {
    int c = 40;
    int duty = 40;
    bool operator==(const CurvePt& o) const { return c == o.c && duty == o.duty; }
};

struct PolicyState {
    std::string id;
    std::string cpus;
    std::string governor;
    std::vector<std::string> avail_govs;
    std::string epp;
    std::vector<std::string> avail_epps;
    int min_mhz = 400;
    int max_mhz = 5000;
    int bound_min_mhz = 400;
    int bound_max_mhz = 5500;
    int cur_mhz = 0;
    bool boost = true;
};

struct SmuDraft {
    bool enabled = false;
    int fast_w = 120;
    int slow_w = 100;
    int stapm_time = 10;
    int slow_time = 10;
    int tctl_temp = 90;
};

struct PboDraft {
    bool available = false;
    std::string codename;
    int physical_cores = 16;
    int all_co = 0;
    std::vector<int> per_core_co;
    bool apply_fmax = false;
    int fmax_mhz = 5700;
    bool apply_scalar = false;
    int scalar = 1;
    bool apply_limits = false;
    int ppt_w = 120;
    int tdc_a = 100;
    int edc_a = 160;
    int chtc_c = 95;
    std::optional<bool> co_readable;
    bool co_loaded = false;
    bool busy = false;

    bool uniform_co(int& out) const {
        if (!co_loaded || per_core_co.empty()) return false;
        int first = per_core_co[0];
        for (int v : per_core_co) {
            if (v != first) return false;
        }
        out = first;
        return true;
    }
};

struct GpuDraft {
    bool available = false;
    int index = 0;
    std::string name;
    int power_w = 100;
    int power_min_w = 5;
    int power_max_w = 175;
    bool persistence = false;
    bool lock_core = false;
    int lock_min_mhz = 210;
    int lock_max_mhz = 3090;
    int sm_max_mhz = 3090;
    int mem_lock_mhz = 0;
    std::vector<int> supported_mem;
    // Live GPU metrics
    std::optional<double> temp_c;
    std::optional<double> util;
    std::optional<double> mem_used_mib;
    std::optional<double> mem_total_mib;
    std::optional<double> sm_clock_mhz;
    std::optional<double> mem_clock_mhz;
    std::optional<double> power_draw_w;
    std::optional<double> enforced_power_limit_w;
    std::optional<double> software_cap_w;
};

struct AppState {
    Json catalog;
    Json telemetry;
    Json system;
    Json tuning;
    Json fan;
    std::string fan_ec_config;
    Json cooler;
    Json lighting;
    Json turbo;
    Json presets;
    Json prefs;
    Json smu_last;
    Json pbo;
    Json pbo_hw;
    Json pbo_last;
    std::vector<int> gpu_caps;

    // CPU Load computation
    bool has_prev_cpu = false;
    double prev_total = 0;
    double prev_idle = 0;
    std::optional<double> cpu_load;

    // Rolling 60s histories
    std::deque<Sample> cpu_temp_hist;
    std::deque<Sample> cpu_load_hist;
    std::deque<Sample> gpu_util_hist;
    std::deque<Sample> power_w_hist;

    // Tuning Baseline (live hardware) vs Draft (user edited)
    std::string cpu_scope = "all";
    std::vector<PolicyState> cpu_live;
    std::vector<PolicyState> cpu_draft;
    std::string amd_status_live = "active";
    std::string amd_status_draft = "active";
    std::string dynamic_epp_live;
    std::string dynamic_epp_draft;

    SmuDraft smu_live;
    SmuDraft smu_draft;

    PboDraft pbo_draft;

    GpuDraft gpu_live;
    GpuDraft gpu_draft;

    // Lighting draft
    std::string kbd_effect = "static";
    int kbd_brightness = 25;
    int kbd_speed = 5;
    int kbd_direction = 1;
    std::string kbd_color = "#32D4FF";

    struct ChassisZoneDraft {
        std::string effect = "static";
        int brightness = 60;
        int speed = 5;
        std::string color = "#32D4FF";

        void set_brightness(int br) {
            brightness = std::clamp(br, 0, 100);
            if (brightness > 0 && effect == "off") effect = "static";
        }
        void set_effect(const std::string& eid) {
            effect = eid;
            if (effect == "off") brightness = 0;
            else if (brightness == 0) brightness = 60;
        }
        void set_color(const std::string& hex) {
            color = hex;
            if (effect == "off") {
                effect = "static";
                if (brightness == 0) brightness = 60;
            }
        }
    };
    std::map<std::string, ChassisZoneDraft> chassis_draft;

    static Json make_chassis_request(const std::string& zone, const ChassisZoneDraft& z) {
        return Json(JsonObject{
            {"action", "chassis"},
            {"zone", zone},
            {"name", z.brightness == 0 ? "off" : z.effect},
            {"brightness", z.brightness},
            {"speed", z.speed},
            {"color", z.color},
        });
    }

    // Built-in fan draft
    static constexpr int min_fan_duty = 25;
    std::string fan_channel;
    std::string fan_mode = "auto"; // "auto" (BIOS) | "software_auto" | "curve" | "manual"
    std::string fan_source = "cpu";
    int fan_manual_duty = 50;
    std::vector<CurvePt> fan_points = {{35, 30}, {50, 40}, {65, 58}, {80, 82}, {92, 100}};

    const Json& selected_active_fan() const {
        if (fan["active_channels"].is_obj()) return fan["active_channels"][fan_channel];
        return fan["active"]["channel"].as_str() == fan_channel ? fan["active"] : fan["active_channels"];
    }

    bool fan_mode_confirmed() const {
        const auto& active = selected_active_fan();
        if (fan_restore_status() || active["kind"].as_str("auto") != fan_mode) return false;
        return fan_mode != "manual" || active["duty"].as_int(-1) == fan_manual_duty;
    }

    int live_fan_duty() const {
        for (const auto& channel : fan["channels"].as_arr()) {
            if (channel["id"].as_str() == fan_channel) {
                return static_cast<int>(channel["duty"].as_int(fan_manual_duty));
            }
        }
        return fan_manual_duty;
    }

    const char* fan_restore_status() const {
        if (fan["restore_failed"].as_bool()) return "Restore failed";
        if (fan["restoring"].as_bool()) return "Restoring...";
        return nullptr;
    }

    std::optional<double> fan_curve_temp() const {
        if (fan_source != "gpu") return cpu_temp();
        if (fan_channel.rfind("tuxedo/", 0) != 0) return gpu_hwmon_temp();
        const auto& active = selected_active_fan();
        if (active["source"].as_str() == "gpu" && active["temp_c"].is_num())
            return active["temp_c"].as_num();
        return fan["gpu_temp"].opt_num();
    }

    void sync_selected_fan(bool load_curve = false) {
        const auto& active = selected_active_fan();
        fan_mode = active["kind"].as_str("auto");
        if (fan_mode == "manual") {
            int target = static_cast<int>(active["duty"].as_int(live_fan_duty()));
            fan_manual_duty = std::clamp(target, min_fan_duty, 100);
        } else if (load_curve && fan_mode == "curve") {
            fan_source = active["source"].as_str("cpu");
            fan_points.clear();
            for (const auto& point : active["points"].as_arr()) {
                fan_points.push_back({static_cast<int>(point["c"].as_int()),
                                      static_cast<int>(point["duty"].as_int())});
            }
        }
    }

    // Cooler draft
    std::string cooler_pump = "7v";
    int cooler_pump_duty = 45;
    int cooler_fan_duty = 60;
    bool cooler_curve_enabled = false;
    std::string cooler_curve_source = "cpu";
    std::vector<CurvePt> cooler_points = {{40, 25}, {55, 45}, {70, 75}, {85, 100}};
    std::string cooler_tank_mode = "static";
    std::string cooler_tank_color = "#32D4FF";
    std::string cooler_rad_mode = "static";
    std::string cooler_rad_color = "#32D4FF";

    bool dirty_tuning_initialized = false;
    bool tuning_busy = false;
    std::string tuning_error;

    static void push_hist(std::deque<Sample>& q, int64_t now_ms, double val) {
        while (!q.empty() && now_ms - q.front().time_ms > 60000) q.pop_front();
        q.push_back({now_ms, val});
        while (q.size() > 90) q.pop_front();
    }

    std::optional<double> cpu_temp() const {
        double best = -1e9;
        bool found = false;
        for (const auto& s : telemetry["temperatures"].as_arr()) {
            std::string chip = s["chip"].as_str();
            if (chip == "k10temp" || chip == "coretemp" || chip == "zenpower") {
                std::string lbl = s["label"].as_str();
                if (lbl.empty() || lbl.rfind("Package", 0) == 0 || lbl.rfind("Tctl", 0) == 0 || lbl.rfind("Tdie", 0) == 0) {
                    double c = s["celsius"].as_num();
                    if (!found || c > best) { best = c; found = true; }
                }
            }
        }
        return found ? std::optional<double>(best) : std::nullopt;
    }

    std::optional<double> gpu_hwmon_temp() const {
        double best = -1e9;
        bool found = false;
        for (const auto& s : telemetry["temperatures"].as_arr()) {
            std::string chip = s["chip"].as_str();
            if (chip == "amdgpu" || chip == "nvidia" || chip == "nouveau") {
                double c = s["celsius"].as_num();
                if (!found || c > best) { best = c; found = true; }
            }
        }
        return found ? std::optional<double>(best) : std::nullopt;
    }

    void sync_tuning_from_live(bool reset_draft) {
        cpu_live.clear();
        for (const auto& p : tuning["cpu"]["policies"].as_arr()) {
            PolicyState ps;
            ps.id = p["id"].as_str();
            ps.cpus = p["cpus"].as_str();
            ps.governor = p["governor"].as_str("performance");
            for (const auto& g : p["available_governors"].as_arr()) ps.avail_govs.push_back(g.as_str());
            ps.epp = p["epp"].as_str();
            for (const auto& e : p["available_epps"].as_arr()) ps.avail_epps.push_back(e.as_str());
            ps.bound_min_mhz = static_cast<int>(std::round(p["cpuinfo_min_khz"].as_num(400000) / 1000.0));
            ps.bound_max_mhz = static_cast<int>(std::round(p["cpuinfo_max_khz"].as_num(5500000) / 1000.0));
            ps.min_mhz = static_cast<int>(std::round(p["min_freq_khz"].as_num(ps.bound_min_mhz * 1000.0) / 1000.0));
            ps.max_mhz = static_cast<int>(std::round(p["max_freq_khz"].as_num(ps.bound_max_mhz * 1000.0) / 1000.0));
            ps.cur_mhz = static_cast<int>(std::round(p["cur_freq_khz"].as_num(0) / 1000.0));
            ps.boost = p["boost"].as_bool(true);
            cpu_live.push_back(std::move(ps));
        }
        amd_status_live = tuning["amdPstate"].as_str("active");
        dynamic_epp_live = tuning["amdDynamicEpp"].as_str();

        const GpuDraft prev_gpu_live = gpu_live;
        const auto& gpus = tuning["gpu"]["gpus"].as_arr();
        if (!gpus.empty()) {
            const auto& g = gpus[0];
            if (g["supported_mem_clocks"].is_arr() && !g["supported_mem_clocks"].as_arr().empty()) {
                gpu_caps.clear();
                for (const auto& m : g["supported_mem_clocks"].as_arr()) {
                    int mhz = static_cast<int>(m.as_int(0));
                    if (mhz > 0) gpu_caps.push_back(mhz);
                }
            }
            gpu_live.available = true;
            gpu_live.index = static_cast<int>(g["index"].as_int(0));
            gpu_live.name = g["name"].as_str();
            gpu_live.power_min_w = static_cast<int>(std::round(g["power_min_w"].as_num(5)));
            gpu_live.power_max_w = static_cast<int>(std::round(g["power_max_w"].as_num(175)));
            gpu_live.power_w = static_cast<int>(std::round(g["power_limit_w"].as_num(g["power_default_w"].as_num(gpu_live.power_max_w))));
            gpu_live.persistence = (g["persistence"].as_str() == "Enabled");
            gpu_live.sm_max_mhz = static_cast<int>(std::round(g["sm_max_mhz"].as_num(3090)));
            gpu_live.lock_min_mhz = static_cast<int>(std::round(g["lock_gpu_min_mhz"].as_num(210)));
            gpu_live.lock_max_mhz = static_cast<int>(std::round(g["lock_gpu_max_mhz"].as_num(gpu_live.sm_max_mhz)));
            gpu_live.lock_core = !g["lock_gpu_min_mhz"].is_null() && !g["lock_gpu_max_mhz"].is_null();
            gpu_live.mem_lock_mhz = g["lock_mem_max_mhz"].is_num()
                ? static_cast<int>(std::round(g["lock_mem_max_mhz"].as_num(0)))
                : 0;
            gpu_live.supported_mem = gpu_caps;
            gpu_live.temp_c = g["temperature_c"].opt_num();
            gpu_live.util = g["utilization"].opt_num();
            gpu_live.mem_used_mib = g["memory_used_mib"].opt_num();
            gpu_live.mem_total_mib = g["memory_total_mib"].opt_num();
            gpu_live.sm_clock_mhz = g["sm_clock_mhz"].opt_num();
            gpu_live.mem_clock_mhz = g["mem_clock_mhz"].opt_num();
            gpu_live.power_draw_w = g["power_draw_w"].opt_num();
            gpu_live.enforced_power_limit_w = g["enforced_power_limit_w"].opt_num();
            gpu_live.software_cap_w = g["software_cap_w"].opt_num();
        }

        if (!smu_last.is_null() && smu_last.is_obj() && !smu_last.as_obj().empty()) {
            smu_live.enabled = true;
            smu_live.fast_w = static_cast<int>(std::round(smu_last["fastLimitMw"].as_num(120000) / 1000.0));
            smu_live.slow_w = static_cast<int>(std::round(smu_last["slowLimitMw"].as_num(100000) / 1000.0));
            smu_live.stapm_time = static_cast<int>(smu_last["stapmTime"].as_int(10));
            smu_live.slow_time = static_cast<int>(smu_last["slowTime"].as_int(10));
            smu_live.tctl_temp = static_cast<int>(smu_last["tctlTemp"].as_int(90));
        }

        if (reset_draft || !dirty_tuning_initialized) {
            cpu_draft = cpu_live;
            amd_status_draft = amd_status_live;
            dynamic_epp_draft = dynamic_epp_live;
            smu_draft = smu_live;
            gpu_draft = gpu_live;
            dirty_tuning_initialized = true;
        } else {
            gpu_draft.available = gpu_live.available;
            gpu_draft.index = gpu_live.index;
            if (!gpu_live.name.empty()) gpu_draft.name = gpu_live.name;
            if (gpu_draft.power_w == prev_gpu_live.power_w) gpu_draft.power_w = gpu_live.power_w;
            if (gpu_draft.persistence == prev_gpu_live.persistence) gpu_draft.persistence = gpu_live.persistence;
            if (gpu_draft.lock_core == prev_gpu_live.lock_core &&
                gpu_draft.lock_min_mhz == prev_gpu_live.lock_min_mhz &&
                gpu_draft.lock_max_mhz == prev_gpu_live.lock_max_mhz) {
                gpu_draft.lock_core = gpu_live.lock_core;
                gpu_draft.lock_min_mhz = gpu_live.lock_min_mhz;
                gpu_draft.lock_max_mhz = gpu_live.lock_max_mhz;
            }
            if (gpu_draft.mem_lock_mhz == prev_gpu_live.mem_lock_mhz) gpu_draft.mem_lock_mhz = gpu_live.mem_lock_mhz;
            gpu_draft.power_min_w = gpu_live.power_min_w;
            gpu_draft.power_max_w = gpu_live.power_max_w;
            gpu_draft.sm_max_mhz = gpu_live.sm_max_mhz;
            gpu_draft.temp_c = gpu_live.temp_c;
            gpu_draft.util = gpu_live.util;
            gpu_draft.mem_used_mib = gpu_live.mem_used_mib;
            gpu_draft.mem_total_mib = gpu_live.mem_total_mib;
            gpu_draft.sm_clock_mhz = gpu_live.sm_clock_mhz;
            gpu_draft.mem_clock_mhz = gpu_live.mem_clock_mhz;
            gpu_draft.power_draw_w = gpu_live.power_draw_w;
            gpu_draft.enforced_power_limit_w = gpu_live.enforced_power_limit_w;
            gpu_draft.software_cap_w = gpu_live.software_cap_w;
            gpu_draft.supported_mem = gpu_caps;
        }
    }

    std::vector<std::string> pending_tuning_diffs() const {
        std::vector<std::string> diffs;
        if (!dirty_tuning_initialized) return diffs;
        bool gov_chg = false, epp_chg = false, freq_chg = false, boost_chg = false;
        size_t n = std::min(cpu_live.size(), cpu_draft.size());
        for (size_t i = 0; i < n; ++i) {
            if (cpu_live[i].governor != cpu_draft[i].governor) gov_chg = true;
            if (cpu_live[i].epp != cpu_draft[i].epp) epp_chg = true;
            if (cpu_live[i].min_mhz != cpu_draft[i].min_mhz || cpu_live[i].max_mhz != cpu_draft[i].max_mhz) freq_chg = true;
            if (cpu_live[i].boost != cpu_draft[i].boost) boost_chg = true;
        }
        if (gov_chg) diffs.push_back("CPU Governor");
        if (epp_chg) diffs.push_back("CPU EPP");
        if (freq_chg) diffs.push_back("CPU Freq");
        if (boost_chg) diffs.push_back("CPU Boost");
        if (amd_status_live != amd_status_draft) diffs.push_back("amd_pstate");
        if (dynamic_epp_live != dynamic_epp_draft && !dynamic_epp_draft.empty()) diffs.push_back("dynamic_epp");
        if (smu_draft.enabled && (
            !smu_live.enabled ||
            smu_draft.fast_w != smu_live.fast_w ||
            smu_draft.slow_w != smu_live.slow_w ||
            smu_draft.stapm_time != smu_live.stapm_time ||
            smu_draft.slow_time != smu_live.slow_time ||
            smu_draft.tctl_temp != smu_live.tctl_temp)) {
            diffs.push_back("AMD SMU");
        }
        if (gpu_draft.available) {
            if (gpu_draft.power_w != gpu_live.power_w) diffs.push_back("GPU Power");
            if (gpu_draft.persistence != gpu_live.persistence) diffs.push_back("GPU Persist");
            if (gpu_draft.lock_core != gpu_live.lock_core ||
                (gpu_draft.lock_core && (gpu_draft.lock_min_mhz != gpu_live.lock_min_mhz || gpu_draft.lock_max_mhz != gpu_live.lock_max_mhz))) {
                diffs.push_back("GPU Clock");
            }
            if (gpu_draft.mem_lock_mhz != gpu_live.mem_lock_mhz) diffs.push_back("GPU Mem Clock");
        }
        return diffs;
    }

    bool has_pending_gpu_diffs() const {
        if (!dirty_tuning_initialized || !gpu_draft.available) return false;
        return gpu_draft.power_w != gpu_live.power_w ||
               gpu_draft.persistence != gpu_live.persistence ||
               gpu_draft.lock_core != gpu_live.lock_core ||
               (gpu_draft.lock_core &&
                (gpu_draft.lock_min_mhz != gpu_live.lock_min_mhz || gpu_draft.lock_max_mhz != gpu_live.lock_max_mhz)) ||
               gpu_draft.mem_lock_mhz != gpu_live.mem_lock_mhz;
    }

    Json build_tuning_config(bool only_changed = false) const {
        Json cfg = Json::object();
        Json policies = Json::array();
        size_t n = std::min(cpu_live.size(), cpu_draft.size());
        for (size_t i = 0; i < n; ++i) {
            const auto& d = cpu_draft[i];
            const auto& l = cpu_live[i];
            if (only_changed && d.governor == l.governor && d.epp == l.epp && d.min_mhz == l.min_mhz && d.max_mhz == l.max_mhz && d.boost == l.boost) {
                continue;
            }
            Json p = Json::object();
            p["id"] = d.id;
            if (!d.governor.empty()) p["governor"] = d.governor;
            p["minFreqKhz"] = static_cast<int64_t>(d.min_mhz) * 1000;
            p["maxFreqKhz"] = static_cast<int64_t>(d.max_mhz) * 1000;
            if (!d.epp.empty()) p["epp"] = d.epp;
            p["boost"] = d.boost;
            policies.mut_arr().push_back(std::move(p));
        }
        Json cpu = Json::object();
        cpu["policies"] = std::move(policies);
        if (!only_changed || amd_status_draft != amd_status_live) cpu["amdStatus"] = amd_status_draft;
        if (!dynamic_epp_draft.empty() && (!only_changed || dynamic_epp_draft != dynamic_epp_live)) cpu["dynamicEpp"] = dynamic_epp_draft;
        cfg["cpu"] = std::move(cpu);
        cfg["power"] = Json(JsonObject{{"domains", Json::array()}});

        Json smu = Json::object();
        if (smu_draft.enabled) {
            smu["fastLimitMw"] = static_cast<int64_t>(smu_draft.fast_w) * 1000;
            smu["slowLimitMw"] = static_cast<int64_t>(smu_draft.slow_w) * 1000;
            smu["stapmLimitMw"] = static_cast<int64_t>(smu_draft.fast_w) * 1000;
            smu["stapmTime"] = smu_draft.stapm_time;
            smu["slowTime"] = smu_draft.slow_time;
            smu["tctlTemp"] = smu_draft.tctl_temp;
        }
        cfg["smu"] = std::move(smu);

        Json gpu = Json::object();
        if (gpu_draft.available) {
            gpu["index"] = gpu_draft.index;
            if (!only_changed || gpu_draft.power_w != gpu_live.power_w) {
                gpu["powerLimitW"] = gpu_draft.power_w;
            }
            if (!only_changed || gpu_draft.persistence != gpu_live.persistence) {
                gpu["persistence"] = gpu_draft.persistence;
            }
            if (!only_changed || gpu_draft.lock_core != gpu_live.lock_core ||
                (gpu_draft.lock_core && (gpu_draft.lock_min_mhz != gpu_live.lock_min_mhz || gpu_draft.lock_max_mhz != gpu_live.lock_max_mhz))) {
                if (gpu_draft.lock_core) {
                    gpu["lockGpuClocks"] = Json(JsonObject{{"min", gpu_draft.lock_min_mhz}, {"max", gpu_draft.lock_max_mhz}});
                } else {
                    gpu["resetGpuClocks"] = true;
                }
            }
            if (!only_changed || gpu_draft.mem_lock_mhz != gpu_live.mem_lock_mhz) {
                if (gpu_draft.mem_lock_mhz > 0) {
                    gpu["lockMemoryClocks"] = Json(JsonObject{{"min", gpu_draft.mem_lock_mhz}, {"max", gpu_draft.mem_lock_mhz}});
                } else {
                    gpu["resetMemoryClocks"] = true;
                }
            }
        }
        cfg["gpu"] = std::move(gpu);
        return cfg;
    }
};

inline int curve_duty(const std::vector<CurvePt>& pts, double celsius) {
    if (pts.empty()) return 0;
    if (celsius <= pts.front().c) return std::clamp(pts.front().duty, 0, 100);
    if (celsius >= pts.back().c) return std::clamp(pts.back().duty, 0, 100);
    for (size_t i = 1; i < pts.size(); ++i) {
        if (celsius <= pts[i].c) {
            double span = std::max(1, pts[i].c - pts[i - 1].c);
            double ratio = (celsius - pts[i - 1].c) / span;
            return std::clamp(static_cast<int>(std::llround(pts[i - 1].duty + ratio * (pts[i].duty - pts[i - 1].duty))), 0, 100);
        }
    }
    return std::clamp(pts.back().duty, 0, 100);
}

} // namespace rc
