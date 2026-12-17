#include "backend.hpp"
#include "compact_view.hpp"
#include "controller.hpp"
#include "full_view.hpp"
#include "monitor_view.hpp"
#include "i18n.hpp"
#include "ipc.hpp"
#include "json.hpp"
#include "state.hpp"
#include "text.hpp"
#include "theme.hpp"
#include "ui.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <malloc.h>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace rc {

static int64_t monotonic_ms() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

static int64_t real_ms() {
    timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

struct AppContext {
    std::unique_ptr<WindowBackend> backend;
    std::unique_ptr<WindowRoot> root;

    AppState state;
    I18n i18n;
    ThemeEngine theme;
    IpcClient ipc;
    AppActions actions;

    std::unique_ptr<CompactView> compact;
    std::unique_ptr<FullView> full;
    std::unique_ptr<MonitorView> monitor;
    uint64_t monitor_timer = 0;

    std::string exe_dir;
    std::string cli_mode;
    std::string active_mode = "compact";
    bool window_built = false;
    bool switching_mode = false;
    bool initialized = false;
    bool closing = false;

    std::map<std::string, uint64_t> debounce_timers;
    std::map<std::string, Json> debounce_payloads;
    uint64_t bright_timer = 0;
    uint64_t pbo_busy_timer = 0;
    uint64_t quit_timer = 0;
    int pending_bright = -1;

    // Monotonic ms of the last user-driven fan/system/cooler/lighting change so
    // concurrent ticks do not snap controls back before the async RPC finishes.
    int64_t fan_user_ts_ms = 0;
    std::string fan_user_channel;
    int64_t system_user_ts_ms = 0;
    int64_t cooler_user_ts_ms = 0;
    int64_t lighting_user_ts_ms = 0;
};

static std::string self_exe_dir() {
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && p.has_parent_path()) return p.parent_path().string();
    return ".";
}

static void pre_read_ui_prefs(AppContext* ctx) {
    const char* xdg_cfg = std::getenv("XDG_CONFIG_HOME");
    std::string cfg_dir;
    if (xdg_cfg && *xdg_cfg) {
        cfg_dir = xdg_cfg;
    } else if (const char* home = std::getenv("HOME"); home && *home) {
        cfg_dir = std::string(home) + "/.config";
    }
    if (!cfg_dir.empty()) {
        std::ifstream ifs(cfg_dir + "/revo-ctrl/ui.json");
        if (ifs) {
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            try {
                Json parsed = Json::parse(raw);
                if (parsed.is_obj()) ctx->state.prefs = std::move(parsed);
            } catch (...) {
            }
        }
    }

    std::string mode = ctx->state.prefs["theme"].as_str("dark");
    std::string accent = ctx->state.prefs["accent"].as_str("#0A84FF");
    std::string lang = ctx->state.prefs["language"].as_str("system");
    ctx->i18n.set_preference(lang);
    TextEngine::instance().set_prefer_cjk(ctx->i18n.zh);
    ctx->theme.apply(mode, accent);

    auto norm_mode = [](const std::string& m) -> std::string {
        if (m == "full") return "full";
        if (m == "monitor") return "monitor";
        return "compact";
    };
    if (!ctx->cli_mode.empty()) {
        ctx->active_mode = norm_mode(ctx->cli_mode);
    } else if (ctx->state.prefs["mode"].is_str()) {
        ctx->active_mode = norm_mode(ctx->state.prefs["mode"].as_str());
    } else {
        ctx->active_mode = "compact";
    }
}

static bool parse_ec_profile(const std::string& cfg, Json& out, std::string& err) {
    std::vector<std::string> parts;
    std::stringstream ss(cfg);
    std::string item;
    while (std::getline(ss, item, ',')) {
        auto b = item.find_first_not_of(" \t");
        auto e = item.find_last_not_of(" \t");
        parts.push_back((b == std::string::npos) ? "" : item.substr(b, e - b + 1));
    }
    if (cfg.empty() || parts.empty() || parts[0].empty()) {
        err = "EC duty hex byte is required (e.g. 2C,,1,0,2E,FF)";
        return false;
    }
    auto parse_hex = [](const std::string& s, unsigned int& v) -> bool {
        if (s.empty()) return false;
        char* end = nullptr;
        unsigned long x = std::strtoul(s.c_str(), &end, 16);
        if (end == s.c_str() || *end != '\0' || x > 0xFFFF) return false;
        v = static_cast<unsigned int>(x);
        return true;
    };

    unsigned int duty = 0;
    if (!parse_hex(parts[0], duty) || duty > 254) {
        err = "Invalid EC duty offset (hex 00..FE)";
        return false;
    }
    out = Json::object();
    out["duty"] = static_cast<int64_t>(duty);

    if (parts.size() > 1 && !parts[1].empty()) {
        unsigned int m = 0;
        if (!parse_hex(parts[1], m) || m > 255) { err = "Invalid EC mode offset"; return false; }
        out["mode"] = static_cast<int64_t>(m);
    } else {
        out["mode"] = Json();
    }

    unsigned int manual_val = 1, auto_val = 2;
    if (parts.size() > 2 && !parts[2].empty()) {
        if (!parse_hex(parts[2], manual_val) || manual_val > 255) { err = "Invalid EC manual value"; return false; }
    }
    if (parts.size() > 3 && !parts[3].empty()) {
        if (!parse_hex(parts[3], auto_val) || auto_val > 255) { err = "Invalid EC auto value"; return false; }
    }
    out["manual"] = static_cast<int64_t>(manual_val);
    out["auto"] = static_cast<int64_t>(auto_val);

    if (parts.size() > 4 && !parts[4].empty()) {
        unsigned int r = 0;
        if (!parse_hex(parts[4], r) || r > 255) { err = "Invalid EC RPM offset"; return false; }
        out["rpm"] = static_cast<int64_t>(r);
    } else {
        out["rpm"] = Json();
    }

    unsigned int max_raw = 255;
    if (parts.size() > 5 && !parts[5].empty()) {
        if (!parse_hex(parts[5], max_raw) || max_raw == 0 || max_raw > 512) { err = "Invalid EC max duty raw value"; return false; }
    }
    out["max"] = static_cast<int64_t>(max_raw);
    return true;
}

static void show_toast(AppContext* ctx, const std::string& msg, bool is_error = false) {
    if (!ctx || ctx->closing || !ctx->root) return;
    ctx->root->show_toast(msg, is_error, is_error ? 7000 : 3600);
}

static std::string format_apply_failed(const std::string& reason) {
    if (reason.empty()) return "Apply failed: Unknown error";
    if (reason.rfind("Apply failed", 0) == 0) return reason;
    return std::string("Apply failed: ") + reason;
}

static void refresh_header_controls(AppContext* ctx) {
    if (!ctx || !ctx->window_built || !ctx->root) return;
    HeaderBar* hdr = ctx->root->header();
    if (!hdr) return;

    std::string th = ctx->state.prefs["theme"].as_str("dark");
    hdr->btn_theme()->set_label(th == "light" ? ctx->i18n.t("Light") : ctx->i18n.t("Dark"));
    hdr->btn_lang()->set_label(ctx->i18n.zh ? "中文" : "EN");
    hdr->mode_seg()->set_options({
        {"compact", ctx->i18n.t("Compact")},
        {"full", ctx->i18n.t("Full")},
        {"monitor", ctx->i18n.t("Tasks")}
    }, ctx->active_mode);

    if (!ctx->ipc.is_connected()) {
        hdr->status_pill()->set_pill(ctx->i18n.t("Disconnected"), PillKind::Warn);
        return;
    }
    auto ct = ctx->state.cpu_temp();
    double mhz = ctx->state.telemetry["cpu_mhz"].as_num(0);
    char buf[96];
    if (ct && mhz > 0) {
        std::snprintf(buf, sizeof(buf), "%.0f°C · %.1f GHz", *ct, mhz / 1000.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%s", ctx->i18n.t("Live"));
    }
    hdr->status_pill()->set_pill(buf, PillKind::Good);
}

static void refresh_active_view(AppContext* ctx, bool charts = false) {
    if (!ctx || !ctx->window_built || ctx->closing) return;
    refresh_header_controls(ctx);
    if (ctx->active_mode == "monitor") {
        if (ctx->monitor) {
            ctx->monitor->refresh_from_state();
            if (charts) ctx->monitor->redraw_charts();
        }
    } else if (ctx->active_mode == "full") {
        if (ctx->full) {
            ctx->full->refresh();
            if (charts) ctx->full->redraw_charts();
        }
    } else {
        if (ctx->compact) ctx->compact->refresh();
    }
}

static void build_active_view(AppContext* ctx) {
    if (!ctx || !ctx->root) return;
    if (ctx->monitor_timer && ctx->backend) {
        ctx->backend->cancel_timer(ctx->monitor_timer);
        ctx->monitor_timer = 0;
    }
    ctx->root->set_content(nullptr);
    ctx->compact.reset();
    ctx->full.reset();
    ctx->monitor.reset();
    TextEngine::instance().clear_cache();
    malloc_trim(0);

    if (ctx->active_mode == "monitor") {
        ctx->monitor = std::make_unique<MonitorView>(&ctx->state, &ctx->i18n, &ctx->theme, ctx->actions);
        ctx->root->set_content(ctx->monitor->take_widget());
        if (ctx->backend) {
            ctx->monitor_timer = ctx->backend->add_timer(1000, true, [ctx]() {
                if (ctx->monitor && !ctx->closing) {
                    ctx->monitor->tick();
                    ctx->monitor->redraw_charts();
                }
            });
        }
    } else if (ctx->active_mode == "full") {
        ctx->full = std::make_unique<FullView>(&ctx->state, &ctx->i18n, &ctx->theme, ctx->actions);
        ctx->root->set_content(ctx->full->take_widget());
    } else {
        ctx->compact = std::make_unique<CompactView>(&ctx->state, &ctx->i18n, &ctx->theme, ctx->actions);
        ctx->root->set_content(ctx->compact->take_widget());
    }
    refresh_active_view(ctx, true);
}

static void apply_mode(AppContext* ctx, const std::string& mode, bool persist_to_daemon) {
    if (!ctx || !ctx->window_built) return;
    std::string target = (mode == "monitor") ? "monitor" : ((mode == "full") ? "full" : "compact");
    bool changed = (ctx->active_mode != target);
    bool missing_view = (target == "monitor" ? !ctx->monitor : (target == "full" ? !ctx->full : !ctx->compact));
    ctx->active_mode = target;

    if (ctx->root && ctx->root->header()) {
        ctx->switching_mode = true;
        ctx->root->header()->mode_seg()->set_active(target, false);
        ctx->switching_mode = false;
    }

    if (changed && ctx->backend) {
        if (target == "compact") {
            ctx->backend->resize(460, 740);
        } else {
            ctx->backend->resize(1120, 760);
        }
    }

    if (changed || missing_view) {
        build_active_view(ctx);
    } else {
        refresh_active_view(ctx, true);
    }

    if (persist_to_daemon && ctx->ipc.is_connected()) {
        ctx->state.prefs["mode"] = target;
        ctx->ipc.call("ui_prefs_set", Json(JsonObject{
            {"mode", target},
            {"tuning_poll", true}
        }));
    }
}

static void apply_theme_and_lang_from_prefs(AppContext* ctx, bool allow_rebuild_lang) {
    if (!ctx) return;
    std::string mode = ctx->state.prefs["theme"].as_str("dark");
    std::string accent = ctx->state.prefs["accent"].as_str("#0A84FF");
    std::string lang = ctx->state.prefs["language"].as_str("system");

    bool old_zh = ctx->i18n.zh;
    ctx->i18n.set_preference(lang);
    TextEngine::instance().set_prefer_cjk(ctx->i18n.zh);
    ctx->theme.apply(mode, accent);

    if (old_zh != ctx->i18n.zh) {
        TextEngine::instance().clear_cache();
        if (ctx->window_built && allow_rebuild_lang) {
            build_active_view(ctx);
        } else if (ctx->window_built) {
            refresh_active_view(ctx, true);
        }
    } else if (ctx->window_built) {
        refresh_active_view(ctx, true);
        if (ctx->backend) ctx->backend->request_redraw();
    }
}

static void ingest_telemetry(AppContext* ctx, const Json& tele, const Json& gpu_metrics) {
    if (!ctx) return;
    ctx->state.telemetry = tele;
    int64_t now_ms = real_ms();

    // Accurate CPU utilization from /proc/stat cpu_times [total, idle]
    const auto& ct_arr = tele["cpu_times"].as_arr();
    if (ct_arr.size() >= 2) {
        double tot = ct_arr[0].as_num(0);
        double idle = ct_arr[1].as_num(0);
        if (ctx->state.has_prev_cpu && tot > ctx->state.prev_total) {
            double dt = tot - ctx->state.prev_total;
            double di = std::max(0.0, idle - ctx->state.prev_idle);
            double util = std::clamp((1.0 - di / dt) * 100.0, 0.0, 100.0);
            ctx->state.cpu_load = util;
            AppState::push_hist(ctx->state.cpu_load_hist, now_ms, util);
        }
        ctx->state.prev_total = tot;
        ctx->state.prev_idle = idle;
        ctx->state.has_prev_cpu = true;
    }

    if (auto pkg = ctx->state.cpu_temp()) {
        AppState::push_hist(ctx->state.cpu_temp_hist, now_ms, *pkg);
    }

    if (!gpu_metrics.is_null()) {
        const auto& gpus = gpu_metrics["gpus"].as_arr();
        if (!gpus.empty()) {
            const auto& g = gpus[0];
            auto copy_live = [&](GpuDraft& dst) {
                dst.available = true;
                if (!g["name"].as_str().empty()) dst.name = g["name"].as_str();
                if (auto v = g["temperature_c"].opt_num()) dst.temp_c = v;
                if (auto v = g["utilization"].opt_num()) dst.util = v;
                if (auto v = g["memory_used_mib"].opt_num()) dst.mem_used_mib = v;
                if (auto v = g["memory_total_mib"].opt_num()) dst.mem_total_mib = v;
                if (auto v = g["sm_clock_mhz"].opt_num()) dst.sm_clock_mhz = v;
                if (auto v = g["mem_clock_mhz"].opt_num()) dst.mem_clock_mhz = v;
                if (auto v = g["power_draw_w"].opt_num()) dst.power_draw_w = v;
                if (auto v = g["enforced_power_limit_w"].opt_num()) dst.enforced_power_limit_w = v;
            };
            copy_live(ctx->state.gpu_live);
            copy_live(ctx->state.gpu_draft);
        }
    } else if (tele["nvidia_runtime"].as_str() == "suspended") {
        auto clear_live = [](GpuDraft& dst) {
            dst.util.reset();
            dst.temp_c.reset();
            dst.power_draw_w.reset();
            dst.sm_clock_mhz.reset();
            dst.mem_clock_mhz.reset();
        };
        clear_live(ctx->state.gpu_live);
        clear_live(ctx->state.gpu_draft);
    }

    if (ctx->state.gpu_live.util) {
        AppState::push_hist(ctx->state.gpu_util_hist, now_ms, *ctx->state.gpu_live.util);
    }

    double pwr_w = 0.0;
    const auto& bats = tele["batteries"].as_arr();
    if (!bats.empty()) {
        if (auto dw = bats[0]["discharge_watts"].opt_num()) pwr_w = *dw;
    }
    if (pwr_w > 0.0) {
        AppState::push_hist(ctx->state.power_w_hist, now_ms, pwr_w);
    }
}

static void sync_fan_cooler_lighting_from_state(AppContext* ctx, bool load_curve = false) {
    auto& st = ctx->state;
    const auto& chs = st.fan["channels"].as_arr();
    if (st.fan_channel.empty() && !chs.empty()) {
        st.fan_channel = chs[0]["id"].as_str("tuxedo/fan1");
    }
    // For ~15 s after the user picks a fan mode/duty, the daemon still reports the
    // pre-existing hardware state (EC auto->manual write blocks up to ~14 s). Keep
    // showing the user's choice instead of bouncing back; everything else syncs.
    const int64_t fan_now_ms = monotonic_ms();
    const bool fan_user_recent =
        ctx->fan_user_ts_ms > 0 && (fan_now_ms - ctx->fan_user_ts_ms) < 15000 &&
        (ctx->fan_user_channel.empty() || ctx->fan_user_channel == st.fan_channel);
    if (!fan_user_recent) st.sync_selected_fan(load_curve);

    if (st.cooler["connected"].as_bool()) {
        std::string pm = st.cooler["pump"].as_str();
        if (!pm.empty()) st.cooler_pump = pm;
        if (st.cooler["pump_duty"].is_num()) {
            st.cooler_pump_duty = static_cast<int>(st.cooler["pump_duty"].as_int(st.cooler_pump_duty));
        }
        if (st.cooler["fan"].is_num()) {
            st.cooler_fan_duty = static_cast<int>(st.cooler["fan"].as_int(st.cooler_fan_duty));
        }
        if (!st.cooler["curve"].is_null()) {
            st.cooler_curve_enabled = st.cooler["curve"]["enabled"].as_bool(st.cooler_curve_enabled);
            std::string src = st.cooler["curve"]["source"].as_str();
            if (!src.empty()) st.cooler_curve_source = src;
        }
    }

    const int64_t light_now_ms = monotonic_ms();
    const bool light_user_recent =
        ctx->lighting_user_ts_ms > 0 && (light_now_ms - ctx->lighting_user_ts_ms) < 3500;
    const auto& ks = st.lighting["actual"].is_obj() ? st.lighting["actual"] : st.lighting["state"];
    if (!light_user_recent && !ks.is_null()) {
        if (ks["brightness"].is_num()) {
            st.kbd_brightness = static_cast<int>(ks["brightness"].as_int(st.kbd_brightness));
        }
        if (ks["speed"].is_num()) {
            int sp = static_cast<int>(ks["speed"].as_int(st.kbd_speed));
            if (sp >= 1 && sp <= 10) st.kbd_speed = sp;
        }
        if (ks["direction"].is_num()) {
            int dir = static_cast<int>(ks["direction"].as_int(st.kbd_direction));
            if (dir >= 1 && dir <= 4) st.kbd_direction = dir;
        }
        if (ks["mode"].is_num() && ks["powered"].is_bool()) {
            if (!ks["powered"].as_bool()) {
                st.kbd_effect = "off";
            } else {
                int m = static_cast<int>(ks["mode"].as_int(-1));
                for (const auto& ef : st.catalog["keyboard"].as_arr()) {
                    if (ef["code"].as_int(-1) == m) {
                        st.kbd_effect = ef["id"].as_str();
                        break;
                    }
                }
            }
        }
    }
    if (!light_user_recent && st.lighting["last_chassis"].is_obj()) {
        for (const auto& [zid, val] : st.lighting["last_chassis"].as_obj()) {
            if (!val.is_obj()) continue;
            auto& zd = st.chassis_draft[zid];
            if (val["name"].is_str() && !val["name"].as_str().empty()) {
                zd.effect = val["name"].as_str();
            }
            if (val["brightness"].is_num()) {
                zd.brightness = std::clamp(static_cast<int>(val["brightness"].as_int(zd.brightness)), 0, 100);
            }
            if (val["speed"].is_num()) {
                zd.speed = std::clamp(static_cast<int>(val["speed"].as_int(zd.speed)), 1, 10);
            }
            if (val["color"].is_str()) {
                const std::string col = val["color"].as_str();
                if (col.size() == 7 && col[0] == '#') zd.color = col;
            }
        }
    }
}

static void sync_pbo_from_state(AppContext* ctx) {
    auto& st = ctx->state;
    auto& pd = st.pbo_draft;
    if (!st.pbo.is_null()) {
        pd.available = st.pbo["available"].as_bool(pd.available);
        if (st.pbo["codename"].is_str()) pd.codename = st.pbo["codename"].as_str();
        pd.physical_cores = static_cast<int>(st.pbo["physical_cores"].as_int(pd.physical_cores));
    }
    int ncores = std::clamp(pd.physical_cores, 1, 64);
    if (static_cast<int>(pd.per_core_co.size()) != ncores) {
        pd.per_core_co.assign(ncores, pd.all_co);
    }
    if (!st.pbo_last.is_null() && st.pbo_last.is_obj()) {
        bool loaded_co = false;
        if (st.pbo_last["all_co"].is_num()) {
            pd.all_co = std::clamp(static_cast<int>(st.pbo_last["all_co"].as_int(pd.all_co)), -50, 30);
            pd.per_core_co.assign(ncores, pd.all_co);
            loaded_co = true;
        }
        const auto& arr = st.pbo_last["per_core_co"].as_arr();
        if (!arr.empty()) {
            bool any_num = false;
            for (int i = 0; i < ncores && i < static_cast<int>(arr.size()); ++i) {
                if (arr[i].is_num()) {
                    pd.per_core_co[i] = std::clamp(static_cast<int>(arr[i].as_int(0)), -50, 30);
                    any_num = true;
                }
            }
            if (any_num) {
                pd.all_co = pd.per_core_co[0];
                loaded_co = true;
            }
        }
        if (loaded_co) pd.co_loaded = true;
        if (st.pbo_last["fmax_mhz"].is_num()) {
            int f = static_cast<int>(st.pbo_last["fmax_mhz"].as_int(pd.fmax_mhz));
            if (f >= 2000 && f <= 7500) pd.fmax_mhz = f;
        }
        if (st.pbo_last["scalar"].is_num()) {
            int sc = static_cast<int>(st.pbo_last["scalar"].as_int(pd.scalar));
            if (sc >= 1 && sc <= 10) pd.scalar = sc;
        }
        if (st.pbo_last["ppt_w"].is_num()) {
            pd.ppt_w = std::clamp(static_cast<int>(st.pbo_last["ppt_w"].as_int(pd.ppt_w)), 10, 500);
        }
        if (st.pbo_last["tdc_a"].is_num()) {
            pd.tdc_a = std::clamp(static_cast<int>(st.pbo_last["tdc_a"].as_int(pd.tdc_a)), 10, 400);
        }
        if (st.pbo_last["edc_a"].is_num()) {
            pd.edc_a = std::clamp(static_cast<int>(st.pbo_last["edc_a"].as_int(pd.edc_a)), 10, 500);
        }
        if (st.pbo_last["chtc_c"].is_num()) {
            pd.chtc_c = std::clamp(static_cast<int>(st.pbo_last["chtc_c"].as_int(pd.chtc_c)), 50, 115);
        }
    }
}

static void ingest_snapshot(AppContext* ctx, const Json& snap) {
    if (!ctx) return;
    ctx->state.catalog = snap["catalog"];
    ctx->state.system = snap["system"];
    ctx->state.tuning = snap["tuning"];
    ctx->state.smu_last = snap["smu_last"];
    ctx->state.pbo = snap["pbo"];
    ctx->state.pbo_last = snap["pbo_last"];
    ctx->state.presets = snap["presets"];
    ctx->state.fan = snap["fan"];
    ctx->state.fan_ec_config = snap["fan_ec_config"].as_str();
    ctx->state.cooler = snap["cooler"];
    ctx->state.lighting = snap["lighting"];
    ctx->state.turbo = snap["turbo"];
    ctx->state.prefs = snap["prefs"];

    ctx->state.gpu_caps.clear();
    for (const auto& m : snap["gpu_caps"]["supported_mem_clocks"].as_arr()) {
        ctx->state.gpu_caps.push_back(static_cast<int>(m.as_int(0)));
    }

    ctx->state.sync_tuning_from_live(true);
    sync_pbo_from_state(ctx);
    sync_fan_cooler_lighting_from_state(ctx, true);
    ingest_telemetry(ctx, snap["telemetry"], Json());

    apply_theme_and_lang_from_prefs(ctx, true);

    std::string desired_mode = !ctx->cli_mode.empty()
        ? ctx->cli_mode
        : ctx->state.prefs["mode"].as_str("compact");
    apply_mode(ctx, desired_mode, !ctx->cli_mode.empty());
    ctx->initialized = true;
}

static void set_pbo_busy(AppContext* ctx, bool busy) {
    if (!ctx) return;
    if (ctx->pbo_busy_timer && ctx->backend) {
        ctx->backend->cancel_timer(ctx->pbo_busy_timer);
        ctx->pbo_busy_timer = 0;
    }
    ctx->state.pbo_draft.busy = busy;
    if (busy && ctx->backend) {
        ctx->pbo_busy_timer = ctx->backend->add_timer(50000, false, [ctx]() {
            ctx->pbo_busy_timer = 0;
            if (!ctx->closing && ctx->state.pbo_draft.busy) {
                ctx->state.pbo_draft.busy = false;
                show_toast(ctx, "PBO request timed out", true);
                refresh_active_view(ctx);
            }
        });
    }
}

static void on_system_set_reply(AppContext* ctx, bool ok, const Json& data,
                                const std::string& err, bool toast_applied = false) {
    ctx->system_user_ts_ms = 0;
    if (!ok) {
        show_toast(ctx, format_apply_failed(err), true);
        ctx->ipc.call("system_read", Json::object(), [ctx](bool rok, const Json& rdata, const std::string&) {
            if (rok && !ctx->closing) {
                ctx->state.system = rdata;
                refresh_active_view(ctx);
            }
        });
        return;
    }
    ctx->state.system = data;
    if (toast_applied) show_toast(ctx, ctx->i18n.t("Applied"));
    refresh_active_view(ctx);
}

static std::string extract_tuning_error(const Json& report);

static void handle_tuning_reply(AppContext* ctx, bool ok, const Json& res, const std::string& err,
                                bool toast_on_ok, const std::string& ok_msg) {
    if (!ctx || ctx->closing) return;
    ctx->state.tuning_busy = false;
    if (!ok) {
        ctx->state.tuning_error = format_apply_failed(err);
        show_toast(ctx, ctx->state.tuning_error, true);
        refresh_active_view(ctx);
        return;
    }
    const Json& rep = res["report"].is_obj() ? res["report"] : res;
    const Json& tun = !rep["tuning"].is_null() ? rep["tuning"] : res["tuning"];
    std::string apply_err = extract_tuning_error(rep);
    if (!tun.is_null()) {
        ctx->state.tuning = tun;
        ctx->state.sync_tuning_from_live(apply_err.empty());
    }
    if (!apply_err.empty()) {
        ctx->state.tuning_error = format_apply_failed(apply_err);
        show_toast(ctx, ctx->state.tuning_error, true);
    } else {
        ctx->state.tuning_error.clear();
        if (toast_on_ok) show_toast(ctx, ok_msg);
    }
    refresh_active_view(ctx);
}

static void refresh_saved_tuning(AppContext* ctx, bool retry = false) {
    if (!ctx || ctx->closing || ctx->state.tuning_busy || !ctx->ipc.is_connected()) return;
    ctx->state.tuning_busy = true;
    ctx->state.tuning_error.clear();
    refresh_active_view(ctx);
    ctx->ipc.call(retry ? "tuning_restore" : "tuning_ensure", Json::object(), [ctx](bool ok, const Json& res, const std::string& err) {
        handle_tuning_reply(ctx, ok, res, err, false, "");
    });
}

static void send_subscribe(AppContext* ctx) {
    if (!ctx) return;
    ctx->ipc.call("subscribe", Json(JsonObject{
        {"poll_ms", 1500},
        {"tuning_poll", true}
    }), [ctx](bool ok, const Json& snap, const std::string& err) {
        if (ctx->closing) return;
        if (!ok) {
            show_toast(ctx, err, true);
            return;
        }
        ingest_snapshot(ctx, snap);
        refresh_saved_tuning(ctx);
    });
}

static void cancel_fan_debounce(AppContext* ctx) {
    for (auto& [key, timer] : ctx->debounce_timers) {
        if (key.rfind("fan_ctrl/", 0) == 0 && timer && ctx->backend) {
            ctx->backend->cancel_timer(timer);
            timer = 0;
        }
    }
}

static void on_fan_cmd_reply(AppContext* ctx, bool ok, const Json&, const std::string& err) {
    if (ctx->closing || ok) return;
    ctx->fan_user_ts_ms = 0;
    ctx->state.sync_selected_fan(true);
    show_toast(ctx, format_apply_failed(err), true);
    refresh_active_view(ctx);
}

static void send_debounced_fan(AppContext* ctx, Json req, int delay_ms) {
    ctx->fan_user_ts_ms = monotonic_ms();
    ctx->fan_user_channel = req["channel"].as_str();
    const auto key = "fan_ctrl/" + req["channel"].as_str();
    auto& timer = ctx->debounce_timers[key];
    if (timer && ctx->backend) ctx->backend->cancel_timer(timer);
    timer = 0;
    ctx->debounce_payloads[key] = std::move(req);
    auto send = [ctx, key]() {
        ctx->debounce_timers[key] = 0;
        if (ctx->closing) return;
        ctx->ipc.call("fan_cmd", Json(JsonObject{{"request", ctx->debounce_payloads[key]}}),
            [ctx](bool ok, const Json& res, const std::string& err) {
                on_fan_cmd_reply(ctx, ok, res, err);
            });
    };
    if (delay_ms <= 0) send();
    else if (ctx->backend) timer = ctx->backend->add_timer(delay_ms, false, send);
}

static void send_debounced_cooler(AppContext* ctx, const std::string& key, Json req, int delay_ms = 80) {
    ctx->cooler_user_ts_ms = monotonic_ms();
    ctx->debounce_payloads[key] = std::move(req);
    if (ctx->debounce_timers[key] && ctx->backend) {
        ctx->backend->cancel_timer(ctx->debounce_timers[key]);
        ctx->debounce_timers[key] = 0;
    }
    if (!ctx->backend) return;
    ctx->debounce_timers[key] = ctx->backend->add_timer(delay_ms, false, [ctx, key]() {
        ctx->debounce_timers[key] = 0;
        if (ctx->closing) return;
        const int64_t req_ts = ctx->cooler_user_ts_ms;
        ctx->ipc.call("cooler_cmd", Json(JsonObject{{"request", ctx->debounce_payloads[key]}}),
            [ctx, req_ts](bool ok, const Json&, const std::string& err) {
                if (ctx->closing) return;
                if (ctx->cooler_user_ts_ms <= req_ts) ctx->cooler_user_ts_ms = 0;
                if (!ok) {
                    ctx->cooler_user_ts_ms = 0;
                    show_toast(ctx, format_apply_failed(err), true);
                    ctx->ipc.call("cooler_cmd", Json(JsonObject{
                        {"request", Json(JsonObject{{"action", "list"}})}
                    }));
                }
            });
    });
}

static void handle_window_close(AppContext* ctx) {
    if (!ctx || ctx->closing) return;
    ctx->closing = true;
    bool tray = ctx->state.prefs["close_to_tray"].as_bool(true);
    if (!tray) {
        ctx->ipc.call("quit", Json::object());
    }
    if (ctx->backend) ctx->backend->request_quit();
}

static std::string extract_tuning_error(const Json& report) {
    if (!report.is_obj()) return "";
    long long failed = report["failed"].as_int(0);
    if (failed <= 0) return "";
    std::string combined;
    for (const auto& item : report["results"].as_arr()) {
        if (!item["ok"].as_bool(true)) {
            std::string part;
            std::string tgt = item["target"].as_str();
            std::string err = item["error"].as_str();
            if (!err.empty()) {
                part = tgt.empty() ? err : (tgt + ": " + err);
            } else if (!tgt.empty()) {
                part = tgt + " failed";
            }
            if (!part.empty()) {
                if (!combined.empty()) combined += "; ";
                combined += part;
            }
        }
    }
    return combined.empty() ? std::string("Some tuning targets failed") : combined;
}

static void setup_actions(AppContext* ctx) {
    AppActions& a = ctx->actions;
    ctx->ipc.set_reconnect_callback([ctx]() {
        if (!ctx->closing) send_subscribe(ctx);
    });

    a.set_power_profile = [ctx](const std::string& profile) {
        ctx->system_user_ts_ms = monotonic_ms();
        ctx->state.system["power"]["active"] = profile;
        ctx->ipc.call("system_set", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "power"}, {"value", profile}})}
        }), [ctx](bool ok, const Json& data, const std::string& err) {
            if (!ctx->closing) on_system_set_reply(ctx, ok, data, err);
        });
    };

    a.set_brightness = [ctx](int pct) {
        ctx->pending_bright = std::clamp(pct, 1, 100);
        if (ctx->bright_timer && ctx->backend) {
            ctx->backend->cancel_timer(ctx->bright_timer);
            ctx->bright_timer = 0;
        }
        if (!ctx->backend) return;
        ctx->bright_timer = ctx->backend->add_timer(75, false, [ctx]() {
            ctx->bright_timer = 0;
            if (ctx->closing || ctx->pending_bright < 0) return;
            int val = ctx->pending_bright;
            ctx->pending_bright = -1;
            ctx->ipc.call("system_set", Json(JsonObject{
                {"request", Json(JsonObject{{"action", "brightness"}, {"value", val}})}
            }), [ctx](bool ok, const Json& res, const std::string& err) {
                if (!ctx->closing) on_system_set_reply(ctx, ok, res, err);
            });
        });
    };

    a.set_refresh_rate = [ctx](const std::string& output, const std::string& mode_id) {
        ctx->system_user_ts_ms = monotonic_ms();
        if (ctx->state.system["display"].is_obj() &&
            (output.empty() || ctx->state.system["display"]["name"].as_str() == output)) {
            ctx->state.system["display"]["current_mode"]["id"] = mode_id;
        }
        for (auto& d : ctx->state.system["displays"].mut_arr()) {
            if (output.empty() || d["name"].as_str() == output) {
                d["current_mode"]["id"] = mode_id;
            }
        }
        Json req = Json::object();
        req["action"] = "refresh_rate";
        req["value"] = mode_id;
        if (!output.empty()) req["output"] = output;
        ctx->ipc.call("system_set", Json(JsonObject{{"request", std::move(req)}}),
            [ctx](bool ok, const Json& data, const std::string& err) {
                if (!ctx->closing) on_system_set_reply(ctx, ok, data, err, true);
            });
    };

    a.set_touchpad = [ctx](bool enabled) {
        ctx->system_user_ts_ms = monotonic_ms();
        ctx->state.system["touchpad"]["enabled"] = enabled;
        ctx->ipc.call("system_set", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "touchpad"}, {"enabled", enabled}})}
        }), [ctx](bool ok, const Json& data, const std::string& err) {
            if (!ctx->closing) on_system_set_reply(ctx, ok, data, err);
        });
    };

    a.read_gpu = [ctx]() {
        ctx->ipc.call("system_gpu", Json::object(), [ctx](bool ok, const Json& data, const std::string& err) {
            if (ctx->closing) return;
            if (!ok) { show_toast(ctx, err, true); return; }
            ingest_telemetry(ctx, ctx->state.telemetry, data);
            refresh_active_view(ctx, true);
        });
    };

    a.set_turbo_on_battery = [ctx](bool enabled) {
        ctx->state.turbo["preferred"] = enabled;
        ctx->ipc.call("turbo_set", Json(JsonObject{{"enabled", enabled}}),
            [ctx](bool ok, const Json&, const std::string& err) {
                if (!ctx->closing && !ok) show_toast(ctx, format_apply_failed(err), true);
            });
    };

    auto submit_tuning = [ctx](Json cfg) {
        ctx->state.tuning_busy = true;
        ctx->state.tuning_error.clear();
        refresh_active_view(ctx);
        ctx->ipc.call("tuning_apply", Json(JsonObject{{"config", std::move(cfg)}}),
            [ctx](bool ok, const Json& res, const std::string& err) {
                handle_tuning_reply(ctx, ok, res, err, true, ctx->i18n.t("Applied"));
            });
    };

    a.retry_gpu_power = [ctx, submit_tuning]() {
        if (!ctx->state.tuning_busy && ctx->state.can_retry_gpu_power())
            submit_tuning(ctx->state.gpu_power_retry_config());
    };

    a.apply_tuning = [ctx, submit_tuning](bool only_changed) {
        if (ctx->state.tuning_busy) return;
        if (only_changed && ctx->state.pending_tuning_diffs().empty()) {
            ctx->state.tuning_error.clear();
            refresh_active_view(ctx);
            return;
        }
        submit_tuning(ctx->state.build_tuning_config(only_changed));
    };

    a.discard_tuning = [ctx]() {
        ctx->state.tuning_error.clear();
        ctx->state.sync_tuning_from_live(true);
        refresh_active_view(ctx);
    };

    a.ensure_tuning = [ctx]() {
        refresh_saved_tuning(ctx, true);
    };

    a.refresh_tuning = [ctx]() {
        ctx->ipc.call("tuning_read", Json::object(), [ctx](bool ok, const Json& data, const std::string& err) {
            if (ctx->closing) return;
            if (!ok) show_toast(ctx, err, true);
            else {
                ctx->state.tuning = data;
                ctx->state.sync_tuning_from_live(true);
                refresh_active_view(ctx);
            }
        });
    };

    a.pbo_read = [ctx]() {
        if (ctx->state.pbo_draft.busy) return;
        set_pbo_busy(ctx, true);
        refresh_active_view(ctx);
        ctx->ipc.call("pbo_read", Json::object(), [ctx](bool ok, const Json& data, const std::string& err) {
            if (ctx->closing) return;
            set_pbo_busy(ctx, false);
            if (!ok) {
                show_toast(ctx, err, true);
                refresh_active_view(ctx);
                return;
            }
            if (!data["hw"].is_null()) {
                ctx->state.pbo_hw = data["hw"];
                ctx->state.pbo_draft.co_readable = data["hw"]["co_readable"].as_bool(false);
            }
            if (!data["status"].is_null()) ctx->state.pbo = data["status"];
            if (!data["last"].is_null()) ctx->state.pbo_last = data["last"];
            sync_pbo_from_state(ctx);
            bool co_ok = ctx->state.pbo_draft.co_readable.value_or(false);
            show_toast(ctx, co_ok ? "Read hardware PBO & CO" : "Read FMax (CO is write-only on this BIOS)");
            refresh_active_view(ctx);
        });
    };

    a.pbo_apply = [ctx](const Json& cfg) {
        if (ctx->state.pbo_draft.busy) return;
        if (cfg.as_obj().empty()) {
            show_toast(ctx, ctx->i18n.t("No changes pending"));
            return;
        }
        set_pbo_busy(ctx, true);
        refresh_active_view(ctx);
        ctx->ipc.call("pbo_apply", Json(JsonObject{{"config", cfg}}),
            [ctx](bool ok, const Json& res, const std::string& err) {
                if (ctx->closing) return;
                set_pbo_busy(ctx, false);
                if (!ok) {
                    show_toast(ctx, format_apply_failed(err), true);
                    refresh_active_view(ctx);
                    return;
                }
                long long applied_cnt = static_cast<long long>(res["appliedCount"].as_int(0));
                long long failed_cnt = static_cast<long long>(res["failedCount"].as_int(0));
                bool bad_verify = res["verified"].is_bool() && !res["verified"].as_bool();
                char msg[220];
                if (bad_verify) {
                    std::snprintf(msg, sizeof(msg), "Apply failed: CO readback mismatch (PBO applied %lld)", applied_cnt);
                } else if (failed_cnt > 0 && !res["failed"].as_arr().empty() &&
                           res["failed"].as_arr()[0]["error"].is_str()) {
                    std::snprintf(msg, sizeof(msg), "Apply failed: %s (PBO %lld ok, %lld failed)",
                                  res["failed"].as_arr()[0]["error"].as_str().c_str(),
                                  applied_cnt, failed_cnt);
                } else if (failed_cnt > 0) {
                    std::snprintf(msg, sizeof(msg), "Apply failed: PBO %lld ok, %lld failed", applied_cnt, failed_cnt);
                } else {
                    std::snprintf(msg, sizeof(msg), "PBO applied (%lld ok, %lld failed)", applied_cnt, failed_cnt);
                }
                show_toast(ctx, msg, failed_cnt > 0 || bad_verify);
                refresh_active_view(ctx);
            });
    };

    a.apply_preset = [ctx](const std::string& id) {
        if (ctx->state.tuning_busy) return;
        ctx->state.tuning_busy = true;
        ctx->state.tuning_error.clear();
        refresh_active_view(ctx);
        ctx->ipc.call("preset_apply", Json(JsonObject{{"id", id}}),
            [ctx](bool ok, const Json& res, const std::string& err) {
                handle_tuning_reply(ctx, ok, res, err, true, res["preset"].as_str("Applied"));
            });
    };

    a.load_preset = [ctx](const std::string& id) {
        const auto& arr = ctx->state.presets.is_arr()
            ? ctx->state.presets.as_arr()
            : ctx->state.presets["presets"].as_arr();
        for (const auto& p : arr) {
            if (p["id"].as_str() == id || p["name"].as_str() == id) {
                const auto& cfg = p["config"];
                const auto& cpols = cfg["cpu"]["policies"].as_arr();
                if (!cpols.empty()) {
                    for (auto& dp : ctx->state.cpu_draft) {
                        const Json* matched = &cpols[0];
                        for (const auto& cp : cpols) {
                            if (cp["id"].as_str() == dp.id) { matched = &cp; break; }
                        }
                        if ((*matched)["governor"].is_str()) dp.governor = (*matched)["governor"].as_str();
                        if ((*matched)["epp"].is_str()) dp.epp = (*matched)["epp"].as_str();
                        if ((*matched)["minFreqKhz"].is_num()) dp.min_mhz = static_cast<int>(std::round((*matched)["minFreqKhz"].as_num() / 1000.0));
                        if ((*matched)["maxFreqKhz"].is_num()) dp.max_mhz = static_cast<int>(std::round((*matched)["maxFreqKhz"].as_num() / 1000.0));
                        if ((*matched)["boost"].is_bool()) dp.boost = (*matched)["boost"].as_bool();
                    }
                }
                if (cfg["cpu"]["amdStatus"].is_str()) ctx->state.amd_status_draft = cfg["cpu"]["amdStatus"].as_str();
                if (cfg["cpu"]["dynamicEpp"].is_str()) ctx->state.dynamic_epp_draft = cfg["cpu"]["dynamicEpp"].as_str();
                ctx->state.cpu_power.load(cfg);
                const auto& smu = cfg["smu"];
                if (smu.is_obj() && !smu.as_obj().empty()) {
                    ctx->state.smu_draft.enabled = true;
                    ctx->state.smu_draft.stapm_time = static_cast<int>(smu["stapmTime"].as_int(ctx->state.smu_live.stapm_time));
                    ctx->state.smu_draft.slow_time = static_cast<int>(smu["slowTime"].as_int(ctx->state.smu_live.slow_time));
                    ctx->state.smu_draft.tctl_temp = static_cast<int>(smu["tctlTemp"].as_int(ctx->state.smu_live.tctl_temp));
                } else {
                    ctx->state.smu_draft.enabled = false;
                }
                const auto& gpu = cfg["gpu"];
                if (ctx->state.gpu_draft.available && gpu.is_obj() && !gpu.as_obj().empty()) {
                    if (gpu["powerLimitW"].is_num()) ctx->state.gpu_draft.power_w = static_cast<int>(gpu["powerLimitW"].as_int());
                    if (gpu["persistence"].is_bool()) ctx->state.gpu_draft.persistence = gpu["persistence"].as_bool();
                    if (gpu["resetGpuClocks"].as_bool()) ctx->state.gpu_draft.lock_core = false;
                    else if (gpu["lockGpuClocks"].is_obj()) {
                        ctx->state.gpu_draft.lock_core = true;
                        ctx->state.gpu_draft.lock_min_mhz = static_cast<int>(gpu["lockGpuClocks"]["min"].as_int(210));
                        ctx->state.gpu_draft.lock_max_mhz = static_cast<int>(gpu["lockGpuClocks"]["max"].as_int(ctx->state.gpu_draft.sm_max_mhz));
                    }
                    if (gpu["resetMemoryClocks"].as_bool()) ctx->state.gpu_draft.mem_lock_mhz = 0;
                    else if (gpu["lockMemoryClocks"].is_obj()) {
                        ctx->state.gpu_draft.mem_lock_mhz = static_cast<int>(gpu["lockMemoryClocks"]["max"].as_int(0));
                    }
                }
                show_toast(ctx, std::string("Loaded ") + p["name"].as_str());
                refresh_active_view(ctx);
                break;
            }
        }
    };

    a.save_preset = [ctx](const std::string& name) {
        Json cfg = ctx->state.build_tuning_config(false);
        Json fan_pts = Json::array();
        for (const auto& pt : ctx->state.fan_points) {
            fan_pts.mut_arr().emplace_back(JsonObject{{"c", pt.c}, {"duty", pt.duty}});
        }
        Json cl_pts = Json::array();
        for (const auto& pt : ctx->state.cooler_points) {
            cl_pts.mut_arr().emplace_back(JsonObject{{"c", pt.c}, {"duty", pt.duty}});
        }
        Json extra = Json(JsonObject{
            {"profile", ctx->state.system["power"]["active"].as_str("balanced")},
            {"turbo", ctx->state.turbo["preferred"].as_bool(false)},
            {"fan", Json(JsonObject{
                {"takeover", ctx->state.fan_mode != "auto"},
                {"mode", ctx->state.fan_mode},
                {"channel", ctx->state.fan_channel.empty() ? std::string("tuxedo/fan1") : ctx->state.fan_channel},
                {"source", ctx->state.fan_source},
                {"duty", ctx->state.fan_manual_duty},
                {"points", std::move(fan_pts)}
            })},
            {"cooler", Json(JsonObject{
                {"pumpMode", ctx->state.cooler_pump},
                {"pumpDuty", ctx->state.cooler_pump_duty},
                {"fanDuty", ctx->state.cooler_fan_duty}
            })},
            {"curve", Json(JsonObject{
                {"enabled", ctx->state.cooler_curve_enabled},
                {"source", ctx->state.cooler_curve_source},
                {"points", std::move(cl_pts)}
            })}
        });
        ctx->ipc.call("preset_save", Json(JsonObject{
            {"name", name},
            {"config", std::move(cfg)},
            {"extra", std::move(extra)}
        }), [ctx, name](bool ok, const Json& data, const std::string& err) {
            if (ctx->closing) return;
            if (!ok) show_toast(ctx, err, true);
            else {
                ctx->state.presets = data;
                show_toast(ctx, std::string("Saved ") + name);
                refresh_active_view(ctx);
            }
        });
    };

    a.delete_preset = [ctx](const std::string& id) {
        ctx->ipc.call("preset_delete", Json(JsonObject{{"id", id}}),
            [ctx](bool ok, const Json& data, const std::string& err) {
                if (ctx->closing) return;
                if (!ok) show_toast(ctx, err, true);
                else {
                    ctx->state.presets = data;
                    refresh_active_view(ctx);
                }
            });
    };

    a.fan_auto = [ctx]() {
        cancel_fan_debounce(ctx);
        ctx->fan_user_ts_ms = monotonic_ms();
        ctx->fan_user_channel.clear();
        ctx->ipc.call("fan_cmd", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "fan_restore"}})}
        }), [ctx](bool ok, const Json& res, const std::string& err) {
            on_fan_cmd_reply(ctx, ok, res, err);
        });
    };

    a.fan_software_auto = [ctx](const std::string& channel) {
        send_debounced_fan(ctx, Json(JsonObject{
            {"action", "fan_software_auto"},
            {"channel", channel}
        }), 0);
    };

    a.fan_manual = [ctx](const std::string& channel, int duty, bool immediate) {
        send_debounced_fan(ctx, Json(JsonObject{
            {"action", "fan_manual"},
            {"channel", channel},
            {"duty", std::clamp(duty, AppState::min_fan_duty, 100)}
        }), immediate ? 0 : 40);
    };

    a.fan_curve = [ctx](const std::string& channel, const std::string& source, const std::vector<CurvePt>& pts, bool immediate) {
        Json jpts = Json::array();
        for (const auto& pt : pts) {
            jpts.mut_arr().emplace_back(JsonObject{{"c", pt.c}, {"duty", pt.duty}});
        }
        send_debounced_fan(ctx, Json(JsonObject{
            {"action", "fan_curve"},
            {"channel", channel},
            {"source", source},
            {"enabled", true},
            {"points", std::move(jpts)}
        }), immediate ? 0 : 60);
    };

    a.fan_ec_dump = [ctx]() {
        ctx->ipc.call("fan_cmd", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "fan_ec_dump"}})}
        }), [ctx](bool ok, const Json&, const std::string& err) {
            if (!ctx->closing && !ok) show_toast(ctx, err, true);
        });
    };

    a.fan_ec_apply = [ctx](const std::string& cfg, const std::string& mode,
                            const std::vector<CurvePt>& pts, const std::string& src, int duty) {
        cancel_fan_debounce(ctx);
        Json prof;
        std::string perr;
        if (!parse_ec_profile(cfg, prof, perr)) {
            show_toast(ctx, perr, true);
            return;
        }
        Json req = Json::object();
        req["action"] = "fan_ec_apply";
        req["profile"] = std::move(prof);
        req["source"] = src;
        if (mode == "manual") {
            req["duty"] = std::clamp(duty, 0, 100);
        } else {
            Json jpts = Json::array();
            for (const auto& pt : pts) jpts.mut_arr().emplace_back(JsonObject{{"c", pt.c}, {"duty", pt.duty}});
            req["points"] = std::move(jpts);
        }
        ctx->ipc.call("fan_cmd", Json(JsonObject{{"request", std::move(req)}}),
            [ctx](bool ok, const Json&, const std::string& err) {
                if (!ctx->closing && !ok) show_toast(ctx, err, true);
            });
    };

    a.fan_ec_restore = [ctx]() {
        cancel_fan_debounce(ctx);
        ctx->ipc.call("fan_cmd", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "fan_ec_restore"}})}
        }), [ctx](bool ok, const Json&, const std::string& err) {
            if (!ctx->closing && !ok) show_toast(ctx, err, true);
        });
    };

    a.fan_ec_save = [ctx](const std::string& cfg) {
        ctx->state.fan_ec_config = cfg;
        ctx->ipc.call("fan_ec_save", Json(JsonObject{{"text", cfg}}),
            [ctx](bool ok, const Json&, const std::string& err) {
                if (!ctx->closing && !ok) show_toast(ctx, err, true);
            });
    };

    a.cooler_scan = [ctx]() {
        ctx->ipc.call("cooler_cmd", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "scan"}})}
        }), [ctx](bool ok, const Json&, const std::string& err) {
            if (!ctx->closing && !ok) show_toast(ctx, err, true);
        });
    };

    a.cooler_connect = [ctx](const std::string& path) {
        ctx->ipc.call("cooler_cmd", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "connect"}, {"path", path}})}
        }), [ctx](bool ok, const Json&, const std::string& err) {
            if (!ctx->closing && !ok) show_toast(ctx, err, true);
        });
    };

    a.cooler_disconnect = [ctx]() {
        for (const char* k : {"cooler_pump", "cooler_fan", "cooler_curve",
                              "cooler_light_tank", "cooler_light_radiator", "cooler_light_all"}) {
            if (auto it = ctx->debounce_timers.find(k); it != ctx->debounce_timers.end() && it->second) {
                if (ctx->backend) ctx->backend->cancel_timer(it->second);
                it->second = 0;
            }
        }
        ctx->cooler_user_ts_ms = 0;
        ctx->ipc.call("cooler_cmd", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "disconnect"}})}
        }), [ctx](bool ok, const Json&, const std::string& err) {
            if (!ctx->closing && !ok) show_toast(ctx, err, true);
        });
    };

    a.cooler_pump = [ctx](const std::string& mode, int duty) {
        ctx->state.cooler_pump = mode;
        ctx->state.cooler_pump_duty = duty;
        ctx->state.cooler["pump"] = mode;
        ctx->state.cooler["pump_duty"] = duty;
        send_debounced_cooler(ctx, "cooler_pump", Json(JsonObject{
            {"action", "pump"}, {"mode", mode}, {"duty", duty}
        }), 75);
    };

    a.cooler_fan = [ctx](int duty) {
        int cd = std::clamp(duty, 0, 100);
        ctx->state.cooler_fan_duty = cd;
        ctx->state.cooler_curve_enabled = false;
        ctx->state.cooler["fan"] = cd;
        ctx->state.cooler["curve"]["enabled"] = false;
        send_debounced_cooler(ctx, "cooler_fan", Json(JsonObject{
            {"action", "fan"}, {"duty", cd}
        }), 90);
    };

    a.cooler_curve = [ctx](bool enabled, const std::string& source, const std::vector<CurvePt>& pts) {
        ctx->state.cooler_curve_enabled = enabled;
        ctx->state.cooler_curve_source = source;
        ctx->state.cooler["curve"]["enabled"] = enabled;
        ctx->state.cooler["curve"]["source"] = source;
        Json jpts = Json::array();
        for (const auto& pt : pts) jpts.mut_arr().emplace_back(JsonObject{{"c", pt.c}, {"duty", pt.duty}});
        send_debounced_cooler(ctx, "cooler_curve", Json(JsonObject{
            {"action", "fan_curve"},
            {"enabled", enabled},
            {"source", source},
            {"points", std::move(jpts)}
        }), 80);
    };

    a.cooler_light = [ctx](const std::string& zone, const std::string& mode, const std::string& color) {
        send_debounced_cooler(ctx, "cooler_light_" + zone, Json(JsonObject{
            {"action", "lighting"}, {"zone", zone}, {"mode", mode}, {"color", color}
        }), 90);
    };

    a.lighting_connect = [ctx](bool elevate) {
        ctx->ipc.call("lighting_connect", Json(JsonObject{{"elevate", elevate}}),
            [ctx](bool ok, const Json&, const std::string& err) {
                if (!ctx->closing && !ok) show_toast(ctx, err, true);
            });
    };

    a.lighting_read = [ctx]() {
        ctx->ipc.call("lighting_cmd", Json(JsonObject{
            {"request", Json(JsonObject{{"action", "status"}})}
        }), [ctx](bool ok, const Json&, const std::string& err) {
            if (!ctx->closing && !ok) show_toast(ctx, err, true);
        });
    };

    a.lighting_send = [ctx](const std::string& key, const Json& payload) {
        ctx->lighting_user_ts_ms = monotonic_ms();
        ctx->debounce_payloads[key] = payload;
        if (ctx->debounce_timers[key] && ctx->backend) {
            ctx->backend->cancel_timer(ctx->debounce_timers[key]);
            ctx->debounce_timers[key] = 0;
        }
        if (!ctx->backend) return;
        ctx->debounce_timers[key] = ctx->backend->add_timer(110, false, [ctx, key]() {
            ctx->debounce_timers[key] = 0;
            if (ctx->closing) return;
            const int64_t req_ts = ctx->lighting_user_ts_ms;
            ctx->ipc.call("lighting_cmd", Json(JsonObject{{"request", ctx->debounce_payloads[key]}}),
                [ctx, req_ts](bool ok, const Json&, const std::string& err) {
                    if (ctx->closing) return;
                    if (ctx->lighting_user_ts_ms <= req_ts) ctx->lighting_user_ts_ms = 0;
                    if (!ok) show_toast(ctx, format_apply_failed(err), true);
                });
        });
    };

    a.update_prefs = [ctx](Json patch) {
        for (const auto& [k, v] : patch.as_obj()) {
            ctx->state.prefs[k] = v;
        }
        bool has_lang = patch.has("language");
        apply_theme_and_lang_from_prefs(ctx, has_lang);
        ctx->ipc.call("ui_prefs_set", std::move(patch));
    };

    a.switch_mode = [ctx](const std::string& mode) {
        apply_mode(ctx, mode, true);
    };

    a.quit_all = [ctx]() {
        ctx->closing = true;
        ctx->ipc.call("quit", Json::object(), [ctx](bool, const Json&, const std::string&) {
            if (ctx->backend) ctx->backend->request_quit();
        });
        if (ctx->backend) {
            ctx->quit_timer = ctx->backend->add_timer(300, false, [ctx]() {
                ctx->quit_timer = 0;
                if (ctx->backend) ctx->backend->request_quit();
            });
        }
    };

    a.notify_draft_changed = [ctx]() {
        refresh_active_view(ctx);
    };

    a.show_toast = [ctx](const std::string& msg, bool err) {
        show_toast(ctx, msg, err);
    };

    a.elevate_priority = [ctx](std::vector<int> pids, int nice_val, const std::string& label) {
        if (pids.empty() || !ctx->backend) return;
        std::string exe_dir = ctx->exe_dir;
        std::thread([ctx, pids = std::move(pids), nice_val, label, exe_dir = std::move(exe_dir)]() {
            std::string hw;
            if (!exe_dir.empty()) {
                std::filesystem::path dir(exe_dir);
                // Installed bundles put wrappers beside lib/, real ELFs in bin/.
                // The wrapper path is what the polkit whitelist matches.
                std::string wrapper = (dir.parent_path() / "revo-ctrl-hw").string();
                std::string sibling = exe_dir + "/revo-ctrl-hw";
                if (::access(wrapper.c_str(), X_OK) == 0) hw = std::move(wrapper);
                else if (::access(sibling.c_str(), X_OK) == 0) hw = std::move(sibling);
            }
            if (hw.empty() && ::access("/usr/local/libexec/revo-ctrl/revo-ctrl-hw", X_OK) == 0) {
                hw = "/usr/local/libexec/revo-ctrl/revo-ctrl-hw";
            }
            if (hw.empty() && ::access("/usr/libexec/revo-ctrl/revo-ctrl-hw", X_OK) == 0) {
                hw = "/usr/libexec/revo-ctrl/revo-ctrl-hw";
            }
            if (hw.empty()) hw = "revo-ctrl-hw";
            std::vector<std::string> args = {"pkexec", hw, "--renice", std::to_string(nice_val)};
            for (int p : pids) {
                if (p > 1) args.push_back(std::to_string(p));
            }
            std::vector<char*> argv;
            argv.reserve(args.size() + 1);
            for (auto& s : args) argv.push_back(s.data());
            argv.push_back(nullptr);

            pid_t child = ::fork();
            int status = -1;
            if (child == 0) {
                ::execvp("pkexec", argv.data());
                ::_exit(127);
            } else if (child > 0) {
                ::waitpid(child, &status, 0);
            }
            bool ok = (child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0);
            if (ctx->backend) {
                ctx->backend->post_wakeup([ctx, ok, nice_val, label]() {
                    if (ctx->closing) return;
                    if (ok) {
                        char msg[128];
                        std::snprintf(msg, sizeof(msg), "%s: nice %d", label.c_str(), nice_val);
                        show_toast(ctx, msg, false);
                        if (ctx->monitor) ctx->monitor->tick();
                    } else {
                        show_toast(ctx, "Priority elevation cancelled or failed", true);
                    }
                });
            }
        }).detach();
    };
}

static bool build_window(AppContext* ctx) {
    if (ctx->window_built) return true;

    WindowConfig wcfg;
    wcfg.title = "RevoCtrl";
    wcfg.app_id = "app.revo.ctrl";
    wcfg.width = (ctx->active_mode == "compact") ? 460 : 1120;
    wcfg.height = (ctx->active_mode == "compact") ? 740 : 760;
    wcfg.min_width = 360;
    wcfg.min_height = 480;

    ctx->backend = create_backend(wcfg);
    if (!ctx->backend) {
        std::fprintf(stderr, "revo-ctrl-ui: failed to initialize Wayland or X11 backend\n");
        return false;
    }

    ctx->window_built = true;
    ctx->root = std::make_unique<WindowRoot>(ctx->theme.palette_ptr(), ctx->backend.get());

    ctx->ipc.set_fd_hooks(
        [ctx](int fd, std::function<void()> cb) {
            if (ctx->backend) ctx->backend->watch_fd(fd, std::move(cb));
        },
        [ctx](int fd) {
            if (ctx->backend) ctx->backend->unwatch_fd(fd);
        });
    ctx->ipc.set_wakeup_callback([ctx](std::function<void()> fn) {
        if (ctx->backend) ctx->backend->post_wakeup(std::move(fn));
    });

    // Header bar actions
    HeaderBar* hdr = ctx->root->header();
    hdr->mode_seg()->set_active(ctx->active_mode, false);
    hdr->mode_seg()->set_on_change([ctx](const std::string& sid) {
        if (!ctx->switching_mode) apply_mode(ctx, sid, true);
    });
    hdr->btn_min()->set_tooltip("Minimize to tray (0 MB GUI RAM)");
    hdr->btn_min()->set_on_click([ctx]() {
        ctx->closing = true;
        if (ctx->backend) ctx->backend->request_quit();
    });
    hdr->btn_theme()->set_on_click([ctx]() {
        std::string cur = ctx->state.prefs["theme"].as_str("dark");
        std::string next = (cur == "dark") ? "light" : "dark";
        if (ctx->actions.update_prefs) ctx->actions.update_prefs(Json(JsonObject{{"theme", next}}));
    });
    hdr->btn_lang()->set_on_click([ctx]() {
        std::string next = ctx->i18n.zh ? "en" : "zh-CN";
        if (ctx->actions.update_prefs) ctx->actions.update_prefs(Json(JsonObject{{"language", next}}));
    });
    hdr->btn_close()->set_on_click([ctx]() {
        handle_window_close(ctx);
    });

    ctx->backend->callbacks().on_close = [ctx]() {
        handle_window_close(ctx);
    };

    // Global keyboard shortcuts: Ctrl+M, Ctrl+Q, F5, Esc
    ctx->root->set_key_handler([ctx](uint32_t keysym, uint32_t mods, const std::string&, bool pressed) -> bool {
        if (!pressed) return false;
        if ((mods & ModCtrl) && (keysym == 'm' || keysym == 'M')) {
            std::string next = (ctx->active_mode == "compact") ? "full"
                             : (ctx->active_mode == "full") ? "monitor" : "compact";
            apply_mode(ctx, next, true);
            return true;
        }
        if ((mods & ModCtrl) && (keysym == 'q' || keysym == 'Q')) {
            handle_window_close(ctx);
            return true;
        }
        if (keysym == keysym::F5) {
            if (ctx->actions.refresh_tuning) ctx->actions.refresh_tuning();
            if (ctx->actions.read_gpu) ctx->actions.read_gpu();
            if (ctx->monitor) ctx->monitor->tick();
            return true;
        }
        if (keysym == keysym::Escape) {
            if (ctx->root && ctx->root->focused()) {
                ctx->root->set_focus(nullptr);
                return true;
            }
            ctx->closing = true;
            if (ctx->backend) ctx->backend->request_quit();
            return true;
        }
        return false;
    });

    // Event callback from daemon
    ctx->ipc.set_event_callback([ctx](const std::string& ev, const Json& data) {
        if (ctx->closing) return;
        if (ev == "telemetry") {
            ingest_telemetry(ctx, data["telemetry"], data["gpu_metrics"]);
            refresh_active_view(ctx, true);
        } else if (ev == "tuning") {
            ctx->state.tuning = data;
            ctx->state.sync_tuning_from_live(false);
            refresh_active_view(ctx);
        } else if (ev == "pbo") {
            set_pbo_busy(ctx, false);
            if (!data["status"].is_null()) ctx->state.pbo = data["status"];
            if (!data["last"].is_null()) ctx->state.pbo_last = data["last"];
            if (!data["hw"].is_null()) {
                ctx->state.pbo_hw = data["hw"];
                ctx->state.pbo_draft.co_readable = data["hw"]["co_readable"].as_bool(false);
            } else if (data["report"].is_obj()) {
                const auto& rep = data["report"];
                if (!ctx->state.pbo_hw.is_obj()) ctx->state.pbo_hw = Json::object();
                const auto& rb_vals = rep["readback"]["values"].as_arr();
                if (!rb_vals.empty()) {
                    ctx->state.pbo_hw["per_core_co"] = rep["readback"]["values"];
                    ctx->state.pbo_hw["co_readable"] = true;
                    ctx->state.pbo_draft.co_readable = true;
                }
                for (const auto& item : rep["applied"].as_arr()) {
                    std::string tgt = item["target"].as_str();
                    if (tgt == "pbo.fmax_mhz" && item["value"].is_num()) {
                        ctx->state.pbo_hw["fmax_mhz"] = item["value"];
                    } else if (tgt == "pbo.scalar" && item["value"].is_num()) {
                        ctx->state.pbo_hw["scalar"] = item["value"];
                    }
                }
            }
            if (data["error"].is_null()) sync_pbo_from_state(ctx);
            refresh_active_view(ctx);
        } else if (ev == "fan") {
            ctx->state.fan = data;
            // Release the cold-start guard as soon as this channel confirms the
            // requested policy and duty. Curve edits can still be in flight.
            if (ctx->state.fan_mode != "curve" && ctx->state.fan_mode_confirmed() &&
                (ctx->fan_user_channel.empty() || ctx->fan_user_channel == ctx->state.fan_channel)) {
                ctx->fan_user_ts_ms = 0;
            }
            if (data["error"].is_str() || data["restore_failed"].as_bool()) {
                ctx->fan_user_ts_ms = 0;
                show_toast(ctx, format_apply_failed(data["error"].as_str(data["note"].as_str())), true);
            }
            sync_fan_cooler_lighting_from_state(ctx, true);
            refresh_active_view(ctx);
        } else if (ev == "cooler") {
            const int64_t now_ms = monotonic_ms();
            const bool cooler_recent =
                ctx->cooler_user_ts_ms > 0 && (now_ms - ctx->cooler_user_ts_ms) < 3500;
            Json next = data;
            if (cooler_recent && next["connected"].as_bool()) {
                next["pump"] = ctx->state.cooler["pump"];
                next["pump_duty"] = ctx->state.cooler["pump_duty"];
                next["fan"] = ctx->state.cooler["fan"];
                next["curve"] = ctx->state.cooler["curve"];
            }
            ctx->state.cooler = std::move(next);
            if (!cooler_recent) {
                sync_fan_cooler_lighting_from_state(ctx);
            }
            refresh_active_view(ctx);
        } else if (ev == "lighting") {
            ctx->state.lighting = data;
            sync_fan_cooler_lighting_from_state(ctx);
            refresh_active_view(ctx);
        } else if (ev == "turbo") {
            ctx->state.turbo = data;
            refresh_active_view(ctx);
        } else if (ev == "system") {
            const int64_t now_ms = monotonic_ms();
            if (ctx->system_user_ts_ms <= 0 || (now_ms - ctx->system_user_ts_ms) >= 4000) {
                ctx->state.system = data;
                refresh_active_view(ctx);
            }
        } else if (ev == "presets") {
            ctx->state.presets = data;
            refresh_active_view(ctx);
        } else if (ev == "prefs") {
            ctx->state.prefs = data;
            apply_theme_and_lang_from_prefs(ctx, true);
        } else if (ev == "ui_command") {
            std::string act = data["action"].as_str();
            if (act == "show") {
                if (data["mode"].is_str()) apply_mode(ctx, data["mode"].as_str(), false);
                if (ctx->backend) ctx->backend->raise();
            } else if (act == "quit") {
                ctx->closing = true;
                if (ctx->backend) ctx->backend->request_quit();
            }
        } else if (ev == "disconnected") {
            refresh_header_controls(ctx);
            show_toast(ctx, "Daemon disconnected", true);
        }
    });

    build_active_view(ctx);
    return true;
}

} // namespace rc

int main(int argc, char** argv) {
    mallopt(M_ARENA_MAX, 2);
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);

    std::string cli_mode;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i] ? argv[i] : "";
        if (arg.rfind("--mode=", 0) == 0) {
            cli_mode = arg.substr(7);
        } else if (arg == "--full") {
            cli_mode = "full";
        } else if (arg == "--monitor") {
            cli_mode = "monitor";
        } else if (arg == "--compact") {
            cli_mode = "compact";
        }
    }

    rc::UiInstanceLock ui_lock = rc::try_acquire_ui_lock();
    if (!ui_lock) {
        rc::forward_open_ui(cli_mode);
        return 0;
    }

    auto ctx = std::make_unique<rc::AppContext>();
    ctx->exe_dir = rc::self_exe_dir();
    ctx->cli_mode = cli_mode;
    rc::pre_read_ui_prefs(ctx.get());
    rc::setup_actions(ctx.get());

    if (!rc::build_window(ctx.get())) {
        return 1;
    }

    if (!ctx->ipc.connect_or_spawn(ctx->exe_dir)) {
        rc::show_toast(ctx.get(), "Cannot connect to revo-ctrl-daemon", true);
        rc::refresh_header_controls(ctx.get());
    } else {
        rc::send_subscribe(ctx.get());
    }

    int status = ctx->backend->run();

    ctx->closing = true;
    for (auto& [_, id] : ctx->debounce_timers) {
        if (id && ctx->backend) ctx->backend->cancel_timer(id);
    }
    if (ctx->bright_timer && ctx->backend) ctx->backend->cancel_timer(ctx->bright_timer);
    if (ctx->pbo_busy_timer && ctx->backend) ctx->backend->cancel_timer(ctx->pbo_busy_timer);
    if (ctx->quit_timer && ctx->backend) ctx->backend->cancel_timer(ctx->quit_timer);

    ctx->ipc.disconnect();
    ctx->root->set_content(nullptr);
    ctx->compact.reset();
    ctx->full.reset();
    ctx->root.reset();
    ctx->backend.reset();
    return status;
}
