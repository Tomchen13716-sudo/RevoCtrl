//! RevoCtrl lightweight background daemon + D-Bus tray + hardware supervisor.
//! No GTK/WebKit/Tokio: stays ~3-5 MB RSS in tray while keeping fan curves, cooler curves,
//! lighting, and battery turbo limits alive even when the GUI window is closed.

#[path = "daemon/tray.rs"]
mod tray;

use tray::{run_tray, TrayAction, TraySnapshot};
use revo_ctrl::{
    catalog, cooler, fan, linux, pbo, system, telemetry, tuning, Service,
};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    collections::HashMap,
    fs,
    io::{self, BufRead, BufReader, Read, Write},
    os::unix::net::{UnixListener, UnixStream},
    path::{Path, PathBuf},
    process::{Child, ChildStdin, Command, ExitCode, Output, Stdio},
    sync::{
        atomic::{AtomicBool, Ordering},
        mpsc, Arc, Condvar, Mutex,
    },
    thread,
    time::{Duration, Instant},
};

fn pkexec_bin() -> Result<PathBuf, String> {
    linux::find_bin("pkexec", &["/usr/bin", "/bin", "/usr/local/bin"], true)
        .ok_or_else(|| "pkexec not found; install 'pkexec' or 'policykit-1'".to_owned())
}

fn runtime_socket_path() -> PathBuf {
    if let Ok(custom) = std::env::var("REVO_CTRL_SOCK") {
        if !custom.is_empty() {
            return PathBuf::from(custom);
        }
    }
    if let Ok(xdg) = std::env::var("XDG_RUNTIME_DIR") {
        if !xdg.is_empty() {
            return PathBuf::from(xdg).join("revo-ctrl.sock");
        }
    }
    let uid = unsafe { libc::geteuid() };
    if uid == 0 {
        return PathBuf::from("/run/revo-ctrl/revo-ctrl.sock");
    }
    let run_user = PathBuf::from(format!("/run/user/{uid}"));
    if run_user.is_dir() {
        return run_user.join("revo-ctrl.sock");
    }
    linux::config_home().join("revo-ctrl").join("revo-ctrl.sock")
}

fn boot_id() -> String {
    linux::text("/proc/sys/kernel/random/boot_id").unwrap_or_default()
}

fn sibling_bin(name: &str) -> PathBuf {
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let candidate = dir.join(name);
            if candidate.is_file() {
                return candidate;
            }
        }
    }
    PathBuf::from(name)
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
struct UiPrefs {
    language: String, // "system" | "en" | "zh-CN"
    theme: String,    // "system" | "dark" | "light"
    accent: String,
    mode: String, // "compact" | "full"
    poll_ms: u64,
    gpu_poll: bool,
    tuning_poll: bool,
    close_to_tray: bool,
    cooler_auto_reconnect: bool,
    turbo_on_battery: bool,
    last_chassis: Value,
}

impl Default for UiPrefs {
    fn default() -> Self {
        Self {
            language: "system".into(),
            theme: "dark".into(),
            accent: "#0A84FF".into(),
            mode: "full".into(),
            poll_ms: 3000,
            gpu_poll: false,
            tuning_poll: false,
            close_to_tray: true,
            cooler_auto_reconnect: true,
            turbo_on_battery: false,
            last_chassis: json!({}),
        }
    }
}

fn ui_prefs_path() -> PathBuf {
    linux::config_dir().join("ui.json")
}

fn load_ui_prefs() -> UiPrefs {
    fs::read_to_string(ui_prefs_path())
        .ok()
        .and_then(|s| serde_json::from_str::<UiPrefs>(&s).ok())
        .unwrap_or_default()
}

fn save_ui_prefs(prefs: &UiPrefs) {
    let path = ui_prefs_path();
    if let Some(parent) = path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    if let Ok(text) = serde_json::to_string_pretty(prefs) {
        let _ = fs::write(&path, text);
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, Default)]
struct SmuLast {
    boot_id: String,
    smu: Value,
}

fn smu_last_path() -> PathBuf {
    linux::config_dir().join("smu-last.json")
}

fn load_smu_last() -> Option<Value> {
    let text = fs::read_to_string(smu_last_path()).ok()?;
    let saved: SmuLast = serde_json::from_str(&text).ok()?;
    if saved.boot_id == boot_id() && !saved.smu.is_null() {
        Some(saved.smu)
    } else {
        None
    }
}

fn save_smu_last(smu: &Value) {
    if smu.as_object().is_none_or(|m| m.is_empty()) {
        return;
    }
    let path = smu_last_path();
    if let Some(parent) = path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let payload = SmuLast {
        boot_id: boot_id(),
        smu: smu.clone(),
    };
    if let Ok(text) = serde_json::to_string_pretty(&payload) {
        let _ = fs::write(path, text);
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, Default)]
struct PboLast {
    boot_id: String,
    pbo: Value,
}

fn pbo_last_path() -> PathBuf {
    linux::config_dir().join("pbo-last.json")
}

fn load_pbo_last() -> Option<Value> {
    let text = fs::read_to_string(pbo_last_path()).ok()?;
    let saved: PboLast = serde_json::from_str(&text).ok()?;
    if saved.boot_id == boot_id() && !saved.pbo.is_null() {
        Some(saved.pbo)
    } else {
        None
    }
}

fn save_pbo_last(pbo: &Value) {
    if pbo.as_object().is_none_or(|m| m.is_empty()) {
        return;
    }
    let path = pbo_last_path();
    if let Some(parent) = path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let payload = PboLast {
        boot_id: boot_id(),
        pbo: pbo.clone(),
    };
    if let Ok(text) = serde_json::to_string_pretty(&payload) {
        let _ = fs::write(path, text);
    }
}

fn tuning_last_path() -> PathBuf {
    linux::config_dir().join("tuning-last.json")
}

fn load_tuning_last(path: &Path) -> io::Result<Option<Value>> {
    let text = match fs::read_to_string(path) {
        Ok(text) => text,
        Err(err) if err.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(err) => return Err(err),
    };
    let val: Value = serde_json::from_str(&text)?;
    let config = val.as_object().ok_or_else(|| io::Error::other("Expected a tuning object"))?;
    // Reject malformed nested values before the restore and merge paths use them.
    tuning::Request::deserialize(&val)?;
    Ok((!config.is_empty()).then_some(val))
}

fn save_tuning_last(path: &Path, cfg: &Value) -> io::Result<()> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)?;
    }
    linux::write_atomic(path, |file| Ok(serde_json::to_writer_pretty(file, cfg)?))
}

fn persist_tuning_apply(
    path: &Path,
    previous: Option<Value>,
    config: &Value,
    report: &Value,
) -> io::Result<Option<Value>> {
    let had_settings = previous.is_some();
    let mut saved = previous.unwrap_or_else(|| json!({}));
    merge_tuning_apply(&mut saved, config, report);
    let has_settings = saved.as_object().is_some_and(|m| !m.is_empty());
    // A successful reset can remove the final setting. Commit {} so a later
    // startup cannot replay the old lock, and keep the in-memory cache empty.
    if has_settings || had_settings {
        save_tuning_last(path, &saved)?;
    }
    Ok(has_settings.then_some(saved))
}

fn merge_tuning_apply(dst: &mut Value, config: &Value, report: &Value) {
    use std::collections::HashSet;
    let failed: HashSet<&str> = report["results"]
        .as_array()
        .map(|items| {
            items
                .iter()
                .filter(|it| it["ok"] == json!(false))
                .filter_map(|it| it["target"].as_str())
                .collect()
        })
        .unwrap_or_default();
    let target_ok = |name: &str| !failed.contains(name);
    let gpu_applied = |name: &str| {
        target_ok(name) && report["results"].as_array().is_some_and(|items| {
            items.iter().any(|item| item["target"] == name && item["ok"] == true)
        })
    };

    if !dst.is_object() {
        *dst = json!({});
    }
    let root = dst.as_object_mut().expect("object");

    if let Some(gpu_cfg) = config.get("gpu").and_then(Value::as_object) {
        if ["gpu/power-limit", "gpu/persistence", "gpu/lock-gpu-clocks",
            "gpu/reset-gpu-clocks", "gpu/lock-memory-clocks", "gpu/reset-memory-clocks"]
            .into_iter().any(gpu_applied)
        {
            let entry = root.entry("gpu").or_insert_with(|| json!({}));
            if !entry.is_object() {
                *entry = json!({});
            }
            let gpu_dst = entry.as_object_mut().expect("object");
            if let Some(idx) = gpu_cfg.get("index") {
                gpu_dst.insert("index".into(), idx.clone());
            }
            if let Some(pl) = gpu_cfg.get("powerLimitW") {
                if gpu_applied("gpu/power-limit") {
                    gpu_dst.insert("powerLimitW".into(), pl.clone());
                }
            }
            if let Some(p) = gpu_cfg.get("persistence") {
                if gpu_applied("gpu/persistence") {
                    gpu_dst.insert("persistence".into(), p.clone());
                }
            }
            if let Some(lgc) = gpu_cfg.get("lockGpuClocks") {
                if gpu_applied("gpu/lock-gpu-clocks") {
                    gpu_dst.insert("lockGpuClocks".into(), lgc.clone());
                    gpu_dst.remove("resetGpuClocks");
                }
            } else if gpu_cfg.get("resetGpuClocks").and_then(Value::as_bool) == Some(true)
                && gpu_applied("gpu/reset-gpu-clocks")
            {
                gpu_dst.remove("lockGpuClocks");
                gpu_dst.remove("resetGpuClocks");
            }
            if let Some(lmc) = gpu_cfg.get("lockMemoryClocks") {
                if gpu_applied("gpu/lock-memory-clocks") {
                    gpu_dst.insert("lockMemoryClocks".into(), lmc.clone());
                    gpu_dst.remove("resetMemoryClocks");
                }
            } else if gpu_cfg.get("resetMemoryClocks").and_then(Value::as_bool) == Some(true)
                && gpu_applied("gpu/reset-memory-clocks")
            {
                gpu_dst.remove("lockMemoryClocks");
                gpu_dst.remove("resetMemoryClocks");
            }
            let has_setting = gpu_dst.keys().any(|k| k != "index");
            if !has_setting {
                root.remove("gpu");
            }
        }
    }

    if let Some(cpu_cfg) = config.get("cpu").and_then(Value::as_object) {
        let entry = root.entry("cpu").or_insert_with(|| json!({}));
        if !entry.is_object() {
            *entry = json!({});
        }
        let cpu_dst = entry.as_object_mut().expect("object");
        if let Some(v) = cpu_cfg.get("amdStatus") {
            if target_ok("amd_pstate/status") {
                cpu_dst.insert("amdStatus".into(), v.clone());
            }
        }
        if let Some(v) = cpu_cfg.get("dynamicEpp") {
            if target_ok("amd_pstate/dynamic_epp") {
                cpu_dst.insert("dynamicEpp".into(), v.clone());
            }
        }
        if let Some(pols) = cpu_cfg.get("policies").and_then(Value::as_array) {
            let pol_dst = cpu_dst
                .entry("policies")
                .or_insert_with(|| json!([]))
                .as_array_mut()
                .expect("array");
            for p in pols {
                let Some(id) = p.get("id").and_then(Value::as_str) else {
                    continue;
                };
                if failed.contains(format!("cpu/{id}").as_str()) {
                    continue;
                }
                let mut merged = pol_dst
                    .iter()
                    .find(|existing| existing.get("id").and_then(Value::as_str) == Some(id))
                    .and_then(Value::as_object)
                    .cloned()
                    .unwrap_or_default();
                merged.insert("id".into(), json!(id));
                for (field, node) in [
                    ("governor", "scaling_governor"),
                    ("epp", "energy_performance_preference"),
                    ("minFreqKhz", "scaling_min_freq"),
                    ("maxFreqKhz", "scaling_max_freq"),
                    ("boost", "boost"),
                ] {
                    if let Some(val) = p.get(field) {
                        if target_ok(&format!("cpu/{id}/{node}")) {
                            merged.insert(field.into(), val.clone());
                        }
                    }
                }
                if merged.len() > 1 {
                    if let Some(slot) = pol_dst
                        .iter_mut()
                        .find(|existing| existing.get("id").and_then(Value::as_str) == Some(id))
                    {
                        *slot = Value::Object(merged);
                    } else {
                        pol_dst.push(Value::Object(merged));
                    }
                }
            }
        }
        let cpu_empty = cpu_dst.get("amdStatus").is_none()
            && cpu_dst.get("dynamicEpp").is_none()
            && cpu_dst
                .get("policies")
                .and_then(Value::as_array)
                .is_none_or(|a| a.is_empty());
        if cpu_empty {
            root.remove("cpu");
        }
    }

    if let Some(smu_cfg) = config.get("smu").and_then(Value::as_object) {
        if !smu_cfg.is_empty() && !failed.contains("smu/ryzenadj") {
            let entry = root.entry("smu").or_insert_with(|| json!({}));
            if !entry.is_object() {
                *entry = json!({});
            }
            let smu_dst = entry.as_object_mut().expect("object");
            for (field, target) in [
                ("stapmLimitMw", "smu/stapm"),
                ("fastLimitMw", "smu/fast"),
                ("slowLimitMw", "smu/slow"),
                ("slowTime", "smu/slow-time"),
                ("stapmTime", "smu/stapm-time"),
                ("tctlTemp", "smu/tctl"),
            ] {
                if let Some(v) = smu_cfg.get(field) {
                    if target_ok(target) {
                        smu_dst.insert(field.into(), v.clone());
                    }
                }
            }
            if smu_dst.is_empty() {
                root.remove("smu");
            }
        }
    }
}

fn system_is_zh(lang_pref: &str) -> bool {
    match lang_pref {
        "zh-CN" => true,
        "en" => false,
        _ => {
            for name in ["LC_ALL", "LC_MESSAGES", "LANGUAGE", "LANG"] {
                if let Ok(val) = std::env::var(name) {
                    if val.to_lowercase().starts_with("zh") {
                        return true;
                    }
                }
            }
            false
        }
    }
}

// ---------------- Child Hardware Worker Management ----------------

struct RunningChild {
    stdin: Option<ChildStdin>,
    pending_auth: Option<Arc<Mutex<Child>>>,
}

impl RunningChild {
    fn stop(&mut self) {
        self.stdin.take();
        if let Some(child) = self.pending_auth.take() {
            if let Ok(mut guard) = child.try_lock() {
                let _ = guard.kill();
            }
        }
    }
}

struct AuthorizedControls {
    process: RunningChild,
    ready: bool,
    services: Vec<Service>,
    pending: Vec<(Service, Value)>,
}

impl AuthorizedControls {
    fn remove_service(&mut self, service: Service) -> bool {
        self.services.retain(|&s| s != service);
        self.pending.retain(|(s, _)| *s != service);
        self.services.is_empty()
    }
}

fn evict_authorized_service(slot_lock: &Mutex<Option<AuthorizedControls>>, service: Service) {
    let mut slot = slot_lock.lock().unwrap();
    if let Some(running) = slot.as_mut() {
        if running.remove_service(service) {
            *slot = None;
        }
    }
}

fn service_init_req(service: Service, turbo_on_battery: bool) -> Option<Value> {
    match service {
        Service::Lighting => Some(Value::Null),
        Service::Turbo => Some(json!({"action": "turbo_policy", "enabled": turbo_on_battery})),
        Service::Fan => Some(json!({"action": "fan_status"})),
        Service::Cooler => None,
    }
}

type CoolerMsg = (cooler::Request, Option<mpsc::Sender<Value>>);

fn cooler_req_group(req: &cooler::Request) -> Option<String> {
    match req {
        cooler::Request::Pump { .. } => Some("pump".into()),
        cooler::Request::Fan { .. } => Some("fan".into()),
        cooler::Request::FanCurve { .. } => Some("fan_curve".into()),
        cooler::Request::Lighting { zone, .. } => {
            Some(format!("lighting:{}", zone.as_deref().unwrap_or("all")))
        }
        _ => None,
    }
}

/// Collapse superseded rapid slider/curve commands in a burst while keeping exact
/// chronological order for distinct controls and responding immediately to waiters.
fn coalesce_cooler_batch(
    batch: Vec<CoolerMsg>,
    superseded_state: &Value,
) -> Vec<CoolerMsg> {
    let mut kept: Vec<CoolerMsg> = Vec::with_capacity(batch.len());
    let mut superseded_senders = Vec::new();
    for (req, rtx) in batch {
        if let Some(key) = cooler_req_group(&req) {
            if let Some(pos) = kept
                .iter()
                .position(|(prev, _)| cooler_req_group(prev).as_deref() == Some(key.as_str()))
            {
                let (_, prev_tx) = kept.remove(pos);
                if let Some(tx) = prev_tx {
                    superseded_senders.push(tx);
                }
            }
        }
        kept.push((req, rtx));
    }
    if !superseded_senders.is_empty() {
        let ack = json!({"ok": true, "reply": {"event": "coalesced"}, "state": superseded_state});
        for tx in superseded_senders {
            let _ = tx.send(ack.clone());
        }
    }
    kept
}

fn spawn_lane() -> mpsc::Sender<Box<dyn FnOnce() + Send>> {
    let (tx, rx) = mpsc::channel::<Box<dyn FnOnce() + Send>>();
    thread::spawn(move || {
        while let Ok(job) = rx.recv() {
            job();
        }
    });
    tx
}

fn merge_pbo_read(dst: &mut Value, hw: &Value) {
    if !dst.is_object() {
        *dst = json!({});
    }
    let Some(obj) = dst.as_object_mut() else {
        return;
    };
    if let Some(f) = hw.get("fmax_mhz").filter(|v| !v.is_null()) {
        obj.insert("fmax_mhz".into(), f.clone());
    }
    if let Some(sc) = hw.get("scalar").filter(|v| !v.is_null()) {
        obj.insert("scalar".into(), sc.clone());
    }
    if hw["co_readable"].as_bool() == Some(true) {
        if let Some(arr) = hw
            .get("per_core_co")
            .filter(|v| v.as_array().is_some_and(|a| !a.is_empty()))
        {
            obj.remove("all_co");
            obj.insert("per_core_co".into(), arr.clone());
        }
    }
}

fn merge_pbo_apply(dst: &mut Value, config: &Value, report: &Value) {
    if !dst.is_object() {
        *dst = json!({});
    }
    let Some(obj) = dst.as_object_mut() else {
        return;
    };
    let applied_list = report["applied"].as_array();
    let target_applied = |target: &str| -> bool {
        match applied_list {
            Some(arr) => arr.iter().any(|item| item["target"].as_str() == Some(target)),
            None => true,
        }
    };
    if let Some(src) = config.as_object() {
        for (k, target) in [
            ("fmax_mhz", "pbo.fmax_mhz"),
            ("scalar", "pbo.scalar"),
            ("ppt_w", "pbo.ppt_w"),
            ("tdc_a", "pbo.tdc_a"),
            ("edc_a", "pbo.edc_a"),
            ("chtc_c", "pbo.chtc_c"),
        ] {
            if target_applied(target) {
                if let Some(v) = src.get(k).filter(|v| !v.is_null()) {
                    obj.insert(k.to_owned(), v.clone());
                }
            }
        }
        if target_applied("pbo.per_core_co") {
            if let Some(v) = src.get("per_core_co").filter(|v| !v.is_null()) {
                obj.remove("all_co");
                obj.insert("per_core_co".into(), v.clone());
            }
        } else if target_applied("pbo.all_co") {
            if let Some(v) = src.get("all_co").filter(|v| !v.is_null()) {
                obj.remove("per_core_co");
                obj.insert("all_co".into(), v.clone());
            }
        }
    }
    if let Some(vals) = report["readback"]["values"]
        .as_array()
        .filter(|a| !a.is_empty() && a.iter().all(|v| v.as_i64().is_some()))
    {
        obj.remove("all_co");
        obj.insert("per_core_co".into(), Value::Array(vals.clone()));
    }
}

fn write_line(stdin: &mut ChildStdin, val: &Value) -> Result<(), String> {
    let mut bytes = serde_json::to_vec(val).map_err(|e| e.to_string())?;
    bytes.push(b'\n');
    stdin.write_all(&bytes).map_err(|e| e.to_string())
}

fn run_cmd_output_timeout(cmd: &mut Command, timeout: Duration, label: &str) -> Result<Output, String> {
    cmd.stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    let mut child = cmd.spawn().map_err(|e| format!("{label}: {e}"))?;
    let stdout = child.stdout.take().expect("piped stdout");
    let stderr = child.stderr.take().expect("piped stderr");
    let out_t = thread::spawn(move || {
        let mut buf = Vec::new();
        let _ = BufReader::new(stdout).read_to_end(&mut buf);
        buf
    });
    let err_t = thread::spawn(move || {
        let mut buf = Vec::new();
        let _ = BufReader::new(stderr).read_to_end(&mut buf);
        buf
    });
    let start = Instant::now();
    let status = loop {
        match child.try_wait() {
            Ok(Some(st)) => break st,
            Ok(None) if start.elapsed() >= timeout => {
                let _ = child.kill();
                let _ = child.wait();
                return Err(format!("{label}: timed out after {}s", timeout.as_secs()));
            }
            Ok(None) => thread::sleep(Duration::from_millis(25)),
            Err(e) => {
                let _ = child.kill();
                let _ = child.wait();
                return Err(format!("{label}: {e}"));
            }
        }
    };
    Ok(Output {
        status,
        stdout: out_t.join().unwrap_or_default(),
        stderr: err_t.join().unwrap_or_default(),
    })
}

fn pkexec_hw_output(args: &[&str], label: &str) -> Result<Output, String> {
    let helper = sibling_bin("revo-ctrl-hw");
    let mut cmd = Command::new(pkexec_bin()?);
    cmd.arg("--disable-internal-agent").arg(&helper).args(args);
    run_cmd_output_timeout(&mut cmd, Duration::from_secs(45), label)
}

// ---------------- Shared Daemon State ----------------

struct SharedState {
    prefs: UiPrefs,
    smu_last: Option<Value>,
    pbo_last: Option<Value>,
    tuning_last: Option<Value>,
    tuning_restore_error: Option<String>,
    gpu_caps: Option<Vec<u64>>,
    fan_state: Value,
    cooler_state: Value,
    lighting_state: Value,
    turbo_state: Value,
    last_telemetry: Value,
    last_system: Value,
    last_tuning: Value,
    subscribers: HashMap<u64, mpsc::Sender<String>>,
    next_sub_id: u64,
}

impl SharedState {
    fn new(prefs: UiPrefs) -> Self {
        tuning::ensure_runtime_dir();
        let fan_initial = fan::status();
        let (tuning_last, tuning_restore_error) = match load_tuning_last(&tuning_last_path()) {
            Ok(value) => (value, None),
            Err(err) => (None, Some(format!("Could not load saved tuning: {err}"))),
        };
        let smu_last = load_smu_last().or_else(|| {
            tuning_last
                .as_ref()
                .and_then(|t| t.get("smu"))
                .filter(|v| v.as_object().is_some_and(|m| !m.is_empty()))
                .cloned()
        });
        Self {
            smu_last,
            pbo_last: load_pbo_last(),
            tuning_last,
            tuning_restore_error,
            gpu_caps: None,
            fan_state: fan_initial,
            cooler_state: json!({
                "connected": false,
                "name": "",
                "path": "",
                "firmware": "",
                "radiator": false,
                "meter": null,
                "fan": null,
                "pump": null,
                "pump_duty": null,
                "curve": null,
                "devices": {},
                "feedback": ""
            }),
            lighting_state: json!({
                "stage": "idle",
                "needs_auth": false,
                "feedback": "",
                "actual": null,
                "chassis_probe": {"zones": [], "status": "pending"},
                "last_chassis": prefs.last_chassis,
            }),
            turbo_state: json!({
                "stage": "idle",
                "needs_auth": false,
                "actual": null,
                "preferred": prefs.turbo_on_battery,
                "feedback": ""
            }),
            last_telemetry: telemetry::snapshot(),
            last_system: json!({}),
            last_tuning: json!({}),
            prefs,
            subscribers: HashMap::new(),
            next_sub_id: 1,
        }
    }

    fn broadcast(&mut self, event: &str, data: &Value) {
        if self.subscribers.is_empty() {
            return;
        }
        let line = match serde_json::to_string(&json!({"event": event, "data": data})) {
            Ok(s) => format!("{s}\n"),
            Err(_) => return,
        };
        self.subscribers
            .retain(|_, tx| tx.send(line.clone()).is_ok());
    }
}

struct Daemon {
    stop: Arc<AtomicBool>,
    state: Arc<Mutex<SharedState>>,
    wake_poll: Arc<(Mutex<()>, Condvar)>,
    // Local unprivileged fan channel (tuxedo_io) if available
    local_fan_tx: Mutex<Option<mpsc::Sender<fan::Request>>>,
    // Cooler in-process channel
    cooler_tx: Mutex<Option<mpsc::Sender<(cooler::Request, Option<mpsc::Sender<Value>>)>>>,
    // Child workers (for lighting, turbo, or root fan)
    lighting_child: Mutex<Option<RunningChild>>,
    turbo_child: Mutex<Option<RunningChild>>,
    authorized: Mutex<Option<AuthorizedControls>>,
    system_lock: Mutex<()>,
    pbo_lock: Mutex<()>,
    pbo_auto_attempted: AtomicBool,
    system_lane: mpsc::Sender<Box<dyn FnOnce() + Send>>,
    tuning_lane: mpsc::Sender<Box<dyn FnOnce() + Send>>,
    fan_lane: mpsc::Sender<Box<dyn FnOnce() + Send>>,
}

impl Daemon {
    fn new(prefs: UiPrefs) -> Arc<Self> {
        Arc::new(Self {
            stop: Arc::new(AtomicBool::new(false)),
            state: Arc::new(Mutex::new(SharedState::new(prefs))),
            wake_poll: Arc::new((Mutex::new(()), Condvar::new())),
            local_fan_tx: Mutex::new(None),
            cooler_tx: Mutex::new(None),
            lighting_child: Mutex::new(None),
            turbo_child: Mutex::new(None),
            authorized: Mutex::new(None),
            system_lock: Mutex::new(()),
            pbo_lock: Mutex::new(()),
            pbo_auto_attempted: AtomicBool::new(false),
            system_lane: spawn_lane(),
            tuning_lane: spawn_lane(),
            fan_lane: spawn_lane(),
        })
    }

    fn start_workers(self: &Arc<Self>) {
        if fan::privileged_recovery_pending() {
            let d = Arc::clone(self);
            let _ = self.fan_lane.send(Box::new(move || {
                if let Err(error) = d.start_service(Service::Fan, true) {
                    d.handle_worker_event(Service::Fan, "exit", &json!({
                        "detail": format!("Pending fan recovery: {error}")
                    }));
                }
            }));
        } else {
            self.start_local_fan_if_available();
        }
        self.start_cooler_thread();
        self.start_telemetry_thread();
        if self.state.lock().unwrap().tuning_last.is_some() {
            let d = Arc::clone(self);
            let _ = self.tuning_lane.send(Box::new(move || {
                let _ = d.restore_saved_tuning();
            }));
        }
        // Probe lighting & restore turbo preference silently (non-elevated)
        let d = Arc::clone(self);
        thread::spawn(move || {
            let (lighting_usb, turbo_pref) = {
                let st = d.state.lock().unwrap();
                let has_ite = st.last_telemetry["lighting_usb"]
                    .as_array()
                    .is_some_and(|a| !a.is_empty());
                (has_ite, st.prefs.turbo_on_battery)
            };
            if lighting_usb {
                let _ = d.start_service(Service::Lighting, false);
            }
            if turbo_pref {
                let _ = d.start_service(Service::Turbo, false);
            }
        });
    }

    fn start_local_fan_if_available(self: &Arc<Self>) {
        let session = match fan::Session::open_unprivileged_only() {
            Ok(session) => session,
            Err(err) => {
                if fan::local_recovery_pending() {
                    self.handle_worker_event(Service::Fan, "exit", &json!({"detail": err}));
                }
                return;
            }
        };
        let (tx, rx) = mpsc::channel::<fan::Request>();
        *self.local_fan_tx.lock().unwrap() = Some(tx);
        let d = Arc::clone(self);
        let d_cb = Arc::clone(self);
        thread::spawn(move || {
            let _ = session.run(rx, move |report| {
                let mut st = d_cb.state.lock().unwrap();
                let mut full = report;
                if let Some(obj) = full.as_object_mut() {
                    obj.insert("stage".into(), json!("ready"));
                    obj.insert("unprivileged".into(), json!(true));
                }
                st.fan_state = full.clone();
                st.broadcast("fan", &full);
                Ok(())
            });
            *d.local_fan_tx.lock().unwrap() = None;
        });
    }

    fn start_cooler_thread(self: &Arc<Self>) {
        let (tx, rx) = mpsc::channel::<(cooler::Request, Option<mpsc::Sender<Value>>)>();
        *self.cooler_tx.lock().unwrap() = Some(tx);
        let d = Arc::clone(self);
        thread::spawn(move || {
            let Ok(mut dev) = cooler::Cooler::new() else {
                let mut st = d.state.lock().unwrap();
                st.cooler_state["feedback"] = json!("BlueZ unavailable");
                return;
            };
            let auto_connect = d.state.lock().unwrap().prefs.cooler_auto_reconnect;
            if auto_connect {
                if let Some(ev) = dev.auto_connect_if_idle() {
                    let mut st = d.state.lock().unwrap();
                    let mut cs = dev.state();
                    cs["feedback"] = json!(format!("Connected to {}", ev["name"].as_str().unwrap_or("Cooler")));
                    st.cooler_state = cs.clone();
                    st.broadcast("cooler", &cs);
                } else {
                    let mut st = d.state.lock().unwrap();
                    let mut cs = dev.state();
                    cs["feedback"] = json!("Ready to scan or connect");
                    st.cooler_state = cs;
                }
            }
            let mut last_reconnect = Instant::now();
            while !d.stop.load(Ordering::Acquire) {
                let mut raw_batch = Vec::new();
                while let Ok(item) = rx.try_recv() {
                    raw_batch.push(item);
                }
                let batch = if raw_batch.len() > 1 {
                    coalesce_cooler_batch(raw_batch, &dev.state())
                } else {
                    raw_batch
                };
                for (req, reply_tx) in batch {
                    let reply = dev.apply(req);
                    let mut cs = dev.state();
                    let out = match reply {
                        Ok(val) => {
                            if let Some(reason) = val.get("reason").and_then(Value::as_str) {
                                cs["feedback"] = json!(reason);
                            } else if let Some(comp) = val.get("component").and_then(Value::as_str) {
                                cs["feedback"] = json!(format!("Applied cooler {comp}"));
                            } else if val.get("event").and_then(Value::as_str) == Some("connected") {
                                cs["feedback"] = json!(format!("Connected to {}", cs["name"].as_str().unwrap_or("Cooler")));
                            } else if val.get("event").and_then(Value::as_str) == Some("devices") {
                                let cnt = cs["devices"].as_object().map(|m| m.len()).unwrap_or(0);
                                cs["feedback"] = json!(if cnt > 0 { format!("Found {cnt} cooler(s)") } else { "No coolers found".into() });
                            }
                            json!({"ok": true, "reply": val, "state": cs})
                        }
                        Err(err) => {
                            cs["feedback"] = json!(err.clone());
                            json!({"ok": false, "error": err, "state": cs})
                        }
                    };
                    {
                        let mut st = d.state.lock().unwrap();
                        st.cooler_state = cs.clone();
                        st.broadcast("cooler", &cs);
                    }
                    if let Some(tx) = reply_tx {
                        let _ = tx.send(out);
                    }
                    // Keep draining BLE notifications between queued writes so flow sensor never starves.
                    let _ = dev.pump_step_process(Duration::ZERO);
                }

                let events = dev.pump_step_process(Duration::from_millis(80));
                if !events.is_empty() {
                    let cs = dev.state();
                    let mut st = d.state.lock().unwrap();
                    st.cooler_state = cs.clone();
                    st.broadcast("cooler", &cs);
                }

                // Gentle auto-reconnect every 30s if enabled and disconnected and subscribers exist
                let (want_auto, has_subs) = {
                    let st = d.state.lock().unwrap();
                    (st.prefs.cooler_auto_reconnect, !st.subscribers.is_empty())
                };
                if want_auto && has_subs && !dev.is_connected() && last_reconnect.elapsed() >= Duration::from_secs(30) {
                    last_reconnect = Instant::now();
                    if dev.auto_connect_if_idle().is_some() {
                        let cs = dev.state();
                        let mut st = d.state.lock().unwrap();
                        st.cooler_state = cs.clone();
                        st.broadcast("cooler", &cs);
                    }
                }
            }
            dev.disconnect();
        });
    }

    fn start_telemetry_thread(self: &Arc<Self>) {
        let d = Arc::clone(self);
        thread::spawn(move || {
            let mut last_tuning_at = Instant::now() - Duration::from_secs(60);
            while !d.stop.load(Ordering::Acquire) {
                let (has_subs, poll_ms, tuning_poll, gpu_poll) = {
                    let st = d.state.lock().unwrap();
                    (
                        !st.subscribers.is_empty(),
                        st.prefs.poll_ms.clamp(1000, 10_000),
                        st.prefs.tuning_poll,
                        st.prefs.gpu_poll,
                    )
                };
                if !has_subs {
                    unsafe {
                        libc::malloc_trim(0);
                    }
                    let (lk, cv) = &*d.wake_poll;
                    let guard = lk.lock().unwrap();
                    let _ = cv.wait_timeout(guard, Duration::from_secs(5));
                    continue;
                }

                let snap = telemetry::snapshot();
                let mut gpu_metrics: Option<Value> = None;
                if gpu_poll
                    && snap["nvidia_runtime"].as_str() == Some("active")
                {
                    if let Ok(g) = system::run(system::Request::Gpu) {
                        gpu_metrics = Some(g);
                    }
                }
                {
                    let mut st = d.state.lock().unwrap();
                    st.last_telemetry = snap.clone();
                    let payload = json!({
                        "telemetry": snap,
                        "gpu_metrics": gpu_metrics,
                    });
                    st.broadcast("telemetry", &payload);
                }

                let tuning_interval = Duration::from_millis(poll_ms.max(6000));
                if tuning_poll && last_tuning_at.elapsed() >= tuning_interval {
                    last_tuning_at = Instant::now();
                    let t = d.read_tuning_with_caps();
                    let mut st = d.state.lock().unwrap();
                    st.last_tuning = t.clone();
                    st.broadcast("tuning", &t);
                }

                let (lk, cv) = &*d.wake_poll;
                let guard = lk.lock().unwrap();
                let _ = cv.wait_timeout(guard, Duration::from_millis(poll_ms));
            }
        });
    }

    fn spawn_hw_worker(&self, mode: &str, elevate: bool) -> Result<(RunningChild, std::process::ChildStdout, Arc<Mutex<Child>>, thread::JoinHandle<String>), String> {
        let helper = sibling_bin("revo-ctrl-hw");
        let mut cmd = if elevate {
            let mut c = Command::new(pkexec_bin()?);
            c.arg("--disable-internal-agent").arg(&helper);
            c
        } else {
            Command::new(&helper)
        };
        cmd.arg(mode)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        let mut child = cmd
            .spawn()
            .map_err(|e| format!("Failed spawning {mode}: {e}"))?;
        let stdout = child.stdout.take().expect("piped stdout");
        let stderr = child.stderr.take().expect("piped stderr");
        let stdin = child.stdin.take();
        let child = Arc::new(Mutex::new(child));
        let errors = thread::spawn(move || {
            BufReader::new(stderr)
                .lines()
                .map_while(Result::ok)
                .last()
                .unwrap_or_default()
        });
        Ok((
            RunningChild {
                stdin,
                pending_auth: elevate.then(|| child.clone()),
            },
            stdout,
            child,
            errors,
        ))
    }

    fn start_authorized(self: &Arc<Self>, service: Service, elevate: bool) -> Result<bool, String> {
        if service == Service::Cooler {
            return Ok(false);
        }
        let turbo_pref = self.state.lock().unwrap().prefs.turbo_on_battery;
        let mut slot = self.authorized.lock().unwrap();
        if let Some(running) = slot.as_mut() {
            let need_add = !running.services.contains(&service);
            if running.ready {
                let Some(input) = running.process.stdin.as_mut() else {
                    *slot = None;
                    return if elevate {
                        drop(slot);
                        self.start_authorized(service, true)
                    } else {
                        Ok(false)
                    };
                };
                if let Some(req) = service_init_req(service, turbo_pref) {
                    if write_line(input, &json!({"service": service, "request": req})).is_err() {
                        *slot = None;
                        return if elevate {
                            drop(slot);
                            self.start_authorized(service, true)
                        } else {
                            Ok(false)
                        };
                    }
                }
                if need_add {
                    running.services.push(service);
                }
                return Ok(true);
            }
            if need_add {
                running.services.push(service);
            }
            return Ok(true);
        }
        if !elevate {
            return Ok(false);
        }
        let (process, stdout, child, errors) = self.spawn_hw_worker("--controls-session", true)?;
        *slot = Some(AuthorizedControls {
            process,
            ready: false,
            services: vec![service],
            pending: Vec::new(),
        });
        drop(slot);

        let d = Arc::clone(self);
        thread::spawn(move || {
            for line in BufReader::new(stdout).lines().map_while(Result::ok) {
                let Ok(event) = serde_json::from_str::<Value>(&line) else {
                    continue;
                };
                if event["ready"] == true {
                    let mut slot = d.authorized.lock().unwrap();
                    if let Some(running) = slot.as_mut().filter(|r| !r.ready) {
                        running.process.pending_auth = None;
                        running.ready = true;
                        let turbo_pref = d.state.lock().unwrap().prefs.turbo_on_battery;
                        let pending = std::mem::take(&mut running.pending);
                        if let Some(input) = running.process.stdin.as_mut() {
                            for &svc in &running.services {
                                let Some(req) = service_init_req(svc, turbo_pref) else {
                                    continue;
                                };
                                let _ = write_line(input, &json!({"service": svc, "request": req}));
                            }
                            for (svc, req) in pending {
                                let _ = write_line(input, &json!({"service": svc, "request": req}));
                            }
                        }
                    }
                } else {
                    if let Ok(svc) = serde_json::from_value::<Service>(event["service"].clone()) {
                        let kind = event["kind"].as_str().unwrap_or("message");
                        d.handle_worker_event(svc, kind, &event["data"]);
                    }
                }
            }
            let code = child
                .lock()
                .ok()
                .and_then(|mut c| c.wait().ok())
                .and_then(|s| s.code());
            let detail = errors.join().unwrap_or_default();
            let running = d.authorized.lock().unwrap().take();
            if let Some(r) = running {
                let data = json!({"code": code, "detail": detail});
                for svc in r.services {
                    d.handle_worker_event(svc, "exit", &data);
                }
            }
        });
        Ok(true)
    }

    fn start_service(self: &Arc<Self>, service: Service, elevate: bool) -> Result<(), String> {
        if service == Service::Fan && self.local_fan_tx.lock().unwrap().is_some() {
            return Ok(());
        }
        if self.start_authorized(service, elevate)? {
            return Ok(());
        }
        let mode = match service {
            Service::Lighting => "--lighting-session",
            Service::Turbo => "--turbo-session",
            Service::Fan => return Err("Root privileges required for hwmon/EC fan control".into()),
            Service::Cooler => return Ok(()),
        };
        let slot_lock = match service {
            Service::Lighting => &self.lighting_child,
            Service::Turbo => &self.turbo_child,
            _ => return Ok(()),
        };
        let mut slot = slot_lock.lock().unwrap();
        if slot.as_ref().is_some_and(|r| r.stdin.is_some()) {
            return Ok(());
        }
        let (process, stdout, child, errors) = self.spawn_hw_worker(mode, false)?;
        *slot = Some(process);
        drop(slot);

        let d = Arc::clone(self);
        thread::spawn(move || {
            for line in BufReader::new(stdout).lines().map_while(Result::ok) {
                let data = serde_json::from_str::<Value>(&line)
                    .unwrap_or_else(|_| json!({"error": "Invalid worker reply"}));
                if service == Service::Turbo && data["ready"] == true {
                    let pref = d.state.lock().unwrap().prefs.turbo_on_battery;
                    let mut slot = d.turbo_child.lock().unwrap();
                    if let Some(input) = slot.as_mut().and_then(|r| r.stdin.as_mut()) {
                        let _ = write_line(input, &json!({"action": "turbo_policy", "enabled": pref}));
                    }
                    continue;
                }
                d.handle_worker_event(service, "message", &data);
            }
            let code = child
                .lock()
                .ok()
                .and_then(|mut c| c.wait().ok())
                .and_then(|s| s.code());
            let detail = errors.join().unwrap_or_default();
            match service {
                Service::Lighting => *d.lighting_child.lock().unwrap() = None,
                Service::Turbo => *d.turbo_child.lock().unwrap() = None,
                _ => {}
            }
            d.handle_worker_event(service, "exit", &json!({"code": code, "detail": detail}));
        });
        Ok(())
    }

    fn handle_worker_event(&self, service: Service, kind: &str, data: &Value) {
        // The shared helper also emits an initial fan report when started for
        // lighting or turbo. Only the worker owning the session knows its targets.
        if service == Service::Fan && self.local_fan_tx.lock().unwrap().is_some() {
            return;
        }
        let mut st = self.state.lock().unwrap();
        match service {
            Service::Lighting => {
                if kind == "message" {
                    if let Some(state) = data.get("state") {
                        st.lighting_state["stage"] = json!("ready");
                        st.lighting_state["needs_auth"] = json!(false);
                        st.lighting_state["actual"] = state.clone();
                        st.lighting_state["feedback"] = json!("Connected");
                    }
                    if let Some(probe) = data.get("chassis_probe") {
                        st.lighting_state["chassis_probe"] = probe.clone();
                    }
                    if let Some(chassis) = data.get("chassis") {
                        let zone = chassis["zone"].as_str().unwrap_or("");
                        let name = chassis["name"].as_str().unwrap_or("");
                        let br = chassis["brightness"].as_u64().unwrap_or(0);
                        st.lighting_state["feedback"] = json!(if zone.is_empty() {
                            format!("Chassis {name} {br}%")
                        } else {
                            format!("Chassis {zone} {name} {br}%")
                        });
                    }
                    if let Some(err) = data.get("error").and_then(Value::as_str) {
                        st.lighting_state["feedback"] = json!(err);
                    }
                } else {
                    let code = data["code"].as_i64();
                    st.lighting_state["stage"] = json!("idle");
                    st.lighting_state["needs_auth"] = json!(code == Some(77));
                    st.lighting_state["feedback"] = json!(if code == Some(77) {
                        "Authorization required to access ITE HID lighting"
                    } else if code == Some(126) {
                        "Authorization cancelled"
                    } else {
                        data["detail"].as_str().unwrap_or("Lighting disconnected")
                    });
                }
                let ls = st.lighting_state.clone();
                st.broadcast("lighting", &ls);
            }
            Service::Turbo => {
                if kind == "message" {
                    if let Some(t) = data.get("turbo") {
                        st.turbo_state["stage"] = json!("ready");
                        st.turbo_state["needs_auth"] = json!(false);
                        st.turbo_state["actual"] = t.clone();
                        if let Some(en) = t["enabled"].as_bool() {
                            st.prefs.turbo_on_battery = en;
                            st.turbo_state["preferred"] = json!(en);
                        }
                        st.turbo_state["feedback"] = json!("Active");
                    }
                } else {
                    let code = data["code"].as_i64();
                    st.turbo_state["stage"] = json!("idle");
                    st.turbo_state["needs_auth"] = json!(code == Some(77));
                    st.turbo_state["actual"] = Value::Null;
                    st.turbo_state["feedback"] = json!(if code == Some(77) {
                        "Authorization required for CPU turbo control"
                    } else {
                        data["detail"].as_str().unwrap_or("Turbo session ended")
                    });
                }
                let ts = st.turbo_state.clone();
                st.broadcast("turbo", &ts);
            }
            Service::Fan => {
                if kind == "message" {
                    let mut full = data.clone();
                    if let Some(obj) = full.as_object_mut() {
                        obj.insert("stage".into(), json!("ready"));
                        obj.insert("unprivileged".into(), json!(false));
                    }
                    st.fan_state = full.clone();
                } else {
                    st.fan_state["stage"] = json!("idle");
                    st.fan_state["active"] = Value::Null;
                    st.fan_state["active_channels"] = json!({});
                    let pending = fan::privileged_recovery_pending() || fan::local_recovery_pending();
                    st.fan_state["restoring"] = json!(pending);
                    st.fan_state["restore_failed"] = json!(pending);
                    st.fan_state["note"] = json!(data["detail"].as_str().unwrap_or("Fan session ended"));
                }
                let fs_val = st.fan_state.clone();
                st.broadcast("fan", &fs_val);
            }
            Service::Cooler => {}
        }
        drop(st);
        if kind != "message" {
            evict_authorized_service(&self.authorized, service);
        }
    }

    fn send_authorized_existing(&self, service: Service, req: &Value, turbo_pref: bool) -> bool {
        let mut auth = self.authorized.lock().unwrap();
        let Some(running) = auth.as_mut() else {
            return false;
        };
        let need_init = !running.services.contains(&service);
        if !running.ready {
            if need_init {
                running.services.push(service);
            }
            running.pending.push((service, req.clone()));
            return true;
        }
        let Some(input) = running.process.stdin.as_mut() else {
            *auth = None;
            return false;
        };
        if need_init {
            if let Some(init_req) = service_init_req(service, turbo_pref) {
                if write_line(input, &json!({"service": service, "request": init_req})).is_err() {
                    *auth = None;
                    return false;
                }
            }
            running.services.push(service);
        }
        if write_line(input, &json!({"service": service, "request": req})).is_err() {
            *auth = None;
            return false;
        }
        true
    }

    fn send_service(self: &Arc<Self>, service: Service, req: &Value, auto_elevate: bool) -> Result<(), String> {
        if service == Service::Fan {
            let parsed = serde_json::from_value::<fan::Request>(req.clone());
            let mut slot = self.local_fan_tx.lock().unwrap();
            if let Some(tx) = slot.as_ref() {
                let parsed = parsed.map_err(|e| e.to_string())?;
                if tx.send(parsed).is_ok() {
                    return Ok(());
                }
                *slot = None;
            }
        }
        // Check unprivileged worker first
        let slot_opt = match service {
            Service::Lighting => Some(&self.lighting_child),
            Service::Turbo => Some(&self.turbo_child),
            _ => None,
        };
        if let Some(slot_lock) = slot_opt {
            let mut slot = slot_lock.lock().unwrap();
            if let Some(input) = slot.as_mut().and_then(|r| r.stdin.as_mut()) {
                if write_line(input, req).is_ok() {
                    return Ok(());
                }
            }
            *slot = None;
        }
        let turbo_pref = self.state.lock().unwrap().prefs.turbo_on_battery;
        if self.send_authorized_existing(service, req, turbo_pref) {
            return Ok(());
        }
        if auto_elevate {
            self.start_service(service, true)?;
            if self.send_authorized_existing(service, req, turbo_pref) {
                return Ok(());
            }
            if let Some(slot_lock) = slot_opt {
                let mut slot = slot_lock.lock().unwrap();
                if let Some(input) = slot.as_mut().and_then(|r| r.stdin.as_mut()) {
                    return write_line(input, req);
                }
            }
            return Err("Worker stdin unavailable".into());
        }
        Err("Service not started".into())
    }

    fn tuning_apply(self: &Arc<Self>, config: &Value) -> Result<Value, String> {
        self.tuning_apply_internal(config, true)
    }

    fn tuning_ensure(&self) -> Result<Value, String> {
        if let Some(error) = self.state.lock().unwrap().tuning_restore_error.clone() {
            return Err(error);
        }
        Ok(json!({ "tuning": self.read_tuning_with_caps() }))
    }

    fn restore_saved_tuning(self: &Arc<Self>) -> Result<Value, String> {
        let saved = self.state.lock().unwrap().tuning_last.clone();
        let Some(mut config) = saved else {
            return self.tuning_ensure();
        };
        config.as_object_mut().expect("saved tuning object").remove("verify");
        let result = self.tuning_apply_internal(&config, false);
        let error = match &result {
            Ok(report) => report["results"].as_array().and_then(|items| {
                let errors: Vec<_> = items.iter().filter_map(|item| item["error"].as_str()).collect();
                (!errors.is_empty()).then(|| errors.join("; "))
            }),
            Err(err) => Some(err.clone()),
        };
        self.state.lock().unwrap().tuning_restore_error = error;
        result
    }

    fn tuning_apply_internal(self: &Arc<Self>, config: &Value, persist: bool) -> Result<Value, String> {
        // The pkexec helper runs as root; the governor files must belong to the session user.
        tuning::ensure_runtime_dir();
        let json_str = serde_json::to_string(config).map_err(|e| e.to_string())?;
        let output = pkexec_hw_output(&["--tuning-apply", &json_str], "Failed starting tuning session")?;
        if output.status.success() {
            let mut val: Value = serde_json::from_slice(&output.stdout)
                .map_err(|e| format!("Invalid tuning output: {e}"))?;
            if let Some(smu) = config.get("smu") {
                if smu.as_object().is_some_and(|m| !m.is_empty()) {
                    save_smu_last(smu);
                    self.state.lock().unwrap().smu_last = Some(smu.clone());
                }
            }
            if persist {
                let previous = self.state.lock().unwrap().tuning_last.clone();
                match persist_tuning_apply(&tuning_last_path(), previous, config, &val) {
                    Ok(saved) => {
                        let mut st = self.state.lock().unwrap();
                        if (saved.is_some() || st.tuning_last.is_some()) && val["failed"] == 0 {
                            st.tuning_restore_error = None;
                        }
                        st.tuning_last = saved;
                    }
                    Err(err) => {
                        let failed = val["failed"].as_u64().unwrap_or(0);
                        val["failed"] = json!(failed + 1);
                        if let Some(items) = val["results"].as_array_mut() {
                            items.push(json!({
                                "target": "tuning/save",
                                "ok": false,
                                "error": format!("Could not save tuning: {err}")
                            }));
                        }
                    }
                }
            }
            let updated = self.read_tuning_with_caps();
            let mut st = self.state.lock().unwrap();
            st.last_tuning = updated.clone();
            st.broadcast("tuning", &updated);
            if let Some(obj) = val.as_object_mut() {
                obj.insert("tuning".into(), updated);
            }
            return Ok(val);
        }
        let detail = String::from_utf8_lossy(&output.stderr).trim().to_owned();
        if !detail.is_empty() {
            return Err(detail);
        }
        Err(match output.status.code() {
            Some(126) => "System authorization cancelled".into(),
            Some(77) => "Insufficient permissions to apply tuning".into(),
            _ => "Failed to apply tuning".into(),
        })
    }

    fn pbo_read(self: &Arc<Self>) -> Result<Value, String> {
        let _guard = self.pbo_lock.lock().unwrap();
        let output = pkexec_hw_output(&["--pbo-read"], "Failed starting PBO read");
        let msg = match output {
            Err(e) => e,
            Ok(output) if output.status.success() => {
                match serde_json::from_slice::<Value>(&output.stdout) {
                    Ok(val) => {
                        let mut st = self.state.lock().unwrap();
                        let mut merged = st.pbo_last.clone().unwrap_or_else(|| json!({}));
                        merge_pbo_read(&mut merged, &val);
                        save_pbo_last(&merged);
                        st.pbo_last = Some(merged);
                        let event = json!({ "status": pbo::status(), "hw": val, "last": st.pbo_last });
                        st.broadcast("pbo", &event);
                        return Ok(event);
                    }
                    Err(e) => format!("Invalid PBO output: {e}"),
                }
            }
            Ok(output) => {
                let detail = String::from_utf8_lossy(&output.stderr).trim().to_owned();
                if !detail.is_empty() {
                    detail
                } else if output.status.code() == Some(126) {
                    "System authorization cancelled".into()
                } else {
                    "Failed to read PBO state".into()
                }
            }
        };
        let mut st = self.state.lock().unwrap();
        let event = json!({ "error": msg, "status": pbo::status(), "last": st.pbo_last });
        st.broadcast("pbo", &event);
        Err(msg)
    }

    fn pbo_apply(self: &Arc<Self>, config: &Value) -> Result<Value, String> {
        let _guard = self.pbo_lock.lock().unwrap();
        let json_str = serde_json::to_string(config).map_err(|e| e.to_string())?;
        let output = pkexec_hw_output(&["--pbo-apply", &json_str], "Failed starting PBO apply");
        let msg = match output {
            Err(e) => e,
            Ok(output) if output.status.success() => {
                match serde_json::from_slice::<Value>(&output.stdout) {
                    Ok(val) => {
                        let mut st = self.state.lock().unwrap();
                        let mut saved = st.pbo_last.clone().unwrap_or_else(|| json!({}));
                        merge_pbo_apply(&mut saved, config, &val);
                        save_pbo_last(&saved);
                        st.pbo_last = Some(saved.clone());
                        let event = json!({ "status": pbo::status(), "last": saved, "report": val });
                        st.broadcast("pbo", &event);
                        return Ok(val);
                    }
                    Err(e) => format!("Invalid PBO output: {e}"),
                }
            }
            Ok(output) => {
                let detail = String::from_utf8_lossy(&output.stderr).trim().to_owned();
                if !detail.is_empty() {
                    detail
                } else if output.status.code() == Some(126) {
                    "System authorization cancelled".into()
                } else {
                    "Failed to apply PBO tuning".into()
                }
            }
        };
        let mut st = self.state.lock().unwrap();
        let event = json!({ "error": msg, "status": pbo::status(), "last": st.pbo_last });
        st.broadcast("pbo", &event);
        Err(msg)
    }

    fn cooler_call(&self, req: cooler::Request) -> Value {
        let Some(tx) = self.cooler_tx.lock().unwrap().clone() else {
            return json!({"ok": false, "error": "Cooler subsystem unavailable"});
        };
        let (rtx, rrx) = mpsc::channel();
        if tx.send((req, Some(rtx))).is_err() {
            return json!({"ok": false, "error": "Cooler thread stopped"});
        }
        rrx.recv_timeout(Duration::from_secs(15))
            .unwrap_or_else(|_| json!({"ok": false, "error": "Cooler request timed out"}))
    }

    fn apply_preset(self: &Arc<Self>, id_or_name: &str) -> Result<Value, String> {
        let Some(preset) = tuning::find_preset(id_or_name) else {
            return Err(format!("Preset not found: {id_or_name}"));
        };
        let config_val = serde_json::to_value(&preset.config).map_err(|e| e.to_string())?;
        let report = self.tuning_apply(&config_val)?;
        let mut notes = Vec::new();
        if let Some(extra) = preset.extra.as_ref() {
            if let Some(profile) = extra.get("profile").and_then(Value::as_str).filter(|s| !s.is_empty()) {
                let _guard = self.system_lock.lock().unwrap();
                if let Ok(sys) = system::run(system::Request::Power { value: profile.to_owned() }) {
                    let mut st = self.state.lock().unwrap();
                    st.last_system = sys.clone();
                    st.broadcast("system", &sys);
                    notes.push(format!("profile={profile}"));
                }
            }
            if let Some(turbo_on) = extra.get("turbo").and_then(Value::as_bool) {
                let _ = self.send_service(Service::Turbo, &json!({"action": "turbo_policy", "enabled": turbo_on}), true);
                notes.push(format!("turbo={turbo_on}"));
            }
            if let Some(fan_cfg) = extra.get("fan").and_then(Value::as_object) {
                let takeover = fan_cfg.get("takeover").and_then(Value::as_bool).unwrap_or(false);
                let channel = fan_cfg.get("channel").and_then(Value::as_str).unwrap_or("tuxedo/fan1");
                if takeover {
                    let mode = fan_cfg.get("mode").and_then(Value::as_str).unwrap_or("curve");
                    let req = if mode == "software_auto" {
                        json!({"action": "fan_software_auto", "channel": channel})
                    } else if mode == "manual" {
                        json!({"action": "fan_manual", "channel": channel, "duty": fan_cfg.get("duty").and_then(Value::as_u64).unwrap_or(45)})
                    } else {
                        json!({
                            "action": "fan_curve",
                            "channel": channel,
                            "points": fan_cfg.get("points").cloned().unwrap_or_else(|| json!([])),
                            "source": fan_cfg.get("source").and_then(Value::as_str).unwrap_or("cpu"),
                            "enabled": true
                        })
                    };
                    let _ = self.send_service(Service::Fan, &req, true);
                    notes.push("fan=takeover".into());
                } else {
                    let _ = self.send_service(Service::Fan, &json!({"action": "fan_restore"}), false);
                }
            }
            let connected = self.state.lock().unwrap().cooler_state["connected"]
                .as_bool()
                .unwrap_or(false);
            if connected {
                if let Some(cooler_cfg) = extra.get("cooler").and_then(Value::as_object) {
                    if let Some(pm) = cooler_cfg.get("pumpMode").and_then(Value::as_str) {
                        let pd = cooler_cfg.get("pumpDuty").and_then(Value::as_u64).map(|v| v as u8);
                        let _ = self.cooler_call(cooler::Request::Pump { mode: pm.to_owned(), duty: pd });
                    }
                    if let Some(fd) = cooler_cfg.get("fanDuty").and_then(Value::as_u64) {
                        let _ = self.cooler_call(cooler::Request::Fan { duty: fd as u8 });
                    }
                    notes.push("cooler=synced".into());
                }
                if let Some(curve_cfg) = extra.get("curve").and_then(Value::as_object) {
                    let enabled = curve_cfg.get("enabled").and_then(Value::as_bool).unwrap_or(false);
                    if enabled {
                        let src = match curve_cfg.get("source").and_then(Value::as_str) {
                            Some("gpu") => fan::Source::Gpu,
                            _ => fan::Source::Cpu,
                        };
                        let pts: Vec<fan::Point> = curve_cfg
                            .get("points")
                            .and_then(|v| serde_json::from_value(v.clone()).ok())
                            .unwrap_or_default();
                        let _ = self.cooler_call(cooler::Request::FanCurve { enabled: true, source: src, points: pts });
                    }
                }
            }
        }
        Ok(json!({ "preset": preset.name, "report": report, "notes": notes }))
    }

    fn open_or_raise_ui(self: &Arc<Self>, mode: Option<&str>) {
        if let Some(m) = mode {
            let mut st = self.state.lock().unwrap();
            st.prefs.mode = m.to_owned();
            save_ui_prefs(&st.prefs);
        }
        let has_client = {
            let mut st = self.state.lock().unwrap();
            if !st.subscribers.is_empty() {
                st.broadcast("ui_command", &json!({"action": "show", "mode": mode}));
                true
            } else {
                false
            }
        };
        if !has_client {
            let ui_bin = sibling_bin("revo-ctrl-ui");
            let mut cmd = Command::new(ui_bin);
            if std::env::var_os("MALLOC_ARENA_MAX").is_none() {
                cmd.env("MALLOC_ARENA_MAX", "2");
            }
            if let Some(m) = mode {
                cmd.arg(format!("--mode={m}"));
            }
            if let Ok(mut child) = cmd
                .stdin(Stdio::null())
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .spawn()
            {
                thread::spawn(move || {
                    let _ = child.wait();
                });
            }
        }
    }

    fn shutdown(self: &Arc<Self>) {
        self.stop.store(true, Ordering::Release);
        tuning::gpu_power_release();
        {
            let mut st = self.state.lock().unwrap();
            st.broadcast("ui_command", &json!({"action": "quit"}));
        }
        if let Some(tx) = self.local_fan_tx.lock().unwrap().take() {
            let _ = tx.send(fan::Request::FanStop);
        }
        if let Some(r) = self.lighting_child.lock().unwrap().as_mut() {
            r.stop();
        }
        if let Some(r) = self.turbo_child.lock().unwrap().as_mut() {
            r.stop();
        }
        if let Some(r) = self.authorized.lock().unwrap().as_mut() {
            r.process.stop();
        }
        let (_, cv) = &*self.wake_poll;
        cv.notify_all();
    }

    fn ensure_gpu_caps(&self) -> Vec<u64> {
        if let Some(existing) = self.state.lock().unwrap().gpu_caps.clone() {
            return existing;
        }
        let fetched: Vec<u64> = tuning::gpu_caps()
            .ok()
            .and_then(|v| v["supported_mem_clocks"].as_array().cloned())
            .map(|arr| arr.into_iter().filter_map(|x| x.as_u64()).collect())
            .unwrap_or_default();
        if !fetched.is_empty() {
            self.state.lock().unwrap().gpu_caps = Some(fetched.clone());
        }
        fetched
    }

    fn read_tuning_with_caps(&self) -> Value {
        let mut tun = tuning::status();
        let caps = self.ensure_gpu_caps();
        if !caps.is_empty() {
            if let Some(row) = tun["gpu"]["gpus"].as_array_mut().and_then(|g| g.first_mut()) {
                row["supported_mem_clocks"] = json!(caps);
            }
        }
        tun
    }

    fn full_snapshot(self: &Arc<Self>) -> Value {
        let sys = {
            let _guard = self.system_lock.lock().unwrap();
            system::run(system::Request::Read).unwrap_or_else(|e| json!({"error": e}))
        };
        let tun = self.read_tuning_with_caps();
        let caps = self.ensure_gpu_caps();
        let presets = tuning::presets();
        let mut st = self.state.lock().unwrap();
        st.last_system = sys.clone();
        st.last_tuning = tun.clone();
        json!({
            "telemetry": st.last_telemetry,
            "catalog": catalog::snapshot(),
            "system": sys,
            "tuning": tun,
            "gpu_caps": {"supported_mem_clocks": caps},
            "smu_last": st.smu_last,
            "pbo": pbo::status(),
            "pbo_last": st.pbo_last,
            "presets": presets,
            "fan": st.fan_state,
            "fan_ec_config": fan::read_profile_text().unwrap_or_default(),
            "cooler": st.cooler_state,
            "lighting": st.lighting_state,
            "turbo": st.turbo_state,
            "prefs": st.prefs,
        })
    }

    fn handle_rpc(self: &Arc<Self>, req: Value, sub_tx: Option<&mpsc::Sender<String>>) -> (Value, bool) {
        let cmd = req["cmd"].as_str().unwrap_or("");
        match cmd {
            "ping" => (json!({"pong": true}), false),
            "open_ui" => {
                self.open_or_raise_ui(req["mode"].as_str());
                (json!({"opened": true}), false)
            }
            "subscribe" => {
                let need_pbo_read = {
                    let mut st = self.state.lock().unwrap();
                    if let Some(tx) = sub_tx {
                        let id = st.next_sub_id;
                        st.next_sub_id += 1;
                        st.subscribers.insert(id, tx.clone());
                    }
                    if let Some(ms) = req["poll_ms"].as_u64() {
                        st.prefs.poll_ms = ms.clamp(1000, 10_000);
                    }
                    if let Some(tp) = req["tuning_poll"].as_bool() {
                        st.prefs.tuning_poll = tp;
                    }
                    st.pbo_last.is_none()
                        && pbo::status()["available"].as_bool() == Some(true)
                        && !self.pbo_auto_attempted.swap(true, Ordering::AcqRel)
                };
                if need_pbo_read {
                    let d = Arc::clone(self);
                    let _ = self.tuning_lane.send(Box::new(move || {
                        let _ = d.pbo_read();
                    }));
                }
                let (_, cv) = &*self.wake_poll;
                cv.notify_all();
                (self.full_snapshot(), false)
            }
            "set_poll" => {
                let mut st = self.state.lock().unwrap();
                if let Some(ms) = req["poll_ms"].as_u64() {
                    st.prefs.poll_ms = ms.clamp(1000, 10_000);
                }
                if let Some(gp) = req["gpu_poll"].as_bool() {
                    st.prefs.gpu_poll = gp;
                }
                if let Some(tp) = req["tuning_poll"].as_bool() {
                    st.prefs.tuning_poll = tp;
                }
                save_ui_prefs(&st.prefs);
                let (_, cv) = &*self.wake_poll;
                cv.notify_all();
                (json!({"prefs": st.prefs}), false)
            }
            "snapshot" => (self.full_snapshot(), false),
            "system_read" => {
                let _guard = self.system_lock.lock().unwrap();
                match system::run(system::Request::Read) {
                    Ok(v) => {
                        self.state.lock().unwrap().last_system = v.clone();
                        (v, false)
                    }
                    Err(e) => return (json!({"error": e}), true),
                }
            }
            "system_gpu" => match system::run(system::Request::Gpu) {
                Ok(v) => (v, false),
                Err(e) => (json!({"error": e}), true),
            },
            "system_set" => {
                let Ok(sreq) = serde_json::from_value::<system::Request>(req["request"].clone()) else {
                    return (json!({"error": "Invalid system request"}), true);
                };
                let _guard = self.system_lock.lock().unwrap();
                match system::run(sreq) {
                    Ok(v) => {
                        let mut st = self.state.lock().unwrap();
                        st.last_system = v.clone();
                        st.broadcast("system", &v);
                        (v, false)
                    }
                    Err(e) => return (json!({"error": e}), true),
                }
            }
            "tuning_read" => {
                let t = self.read_tuning_with_caps();
                self.state.lock().unwrap().last_tuning = t.clone();
                (t, false)
            }
            "tuning_apply" => match self.tuning_apply(&req["config"]) {
                Ok(v) => (v, false),
                Err(e) => (json!({"error": e}), true),
            },
            "tuning_ensure" => match self.tuning_ensure() {
                Ok(v) => (v, false),
                Err(e) => (json!({"error": e}), true),
            },
            "tuning_restore" => match self.restore_saved_tuning() {
                Ok(v) => (v, false),
                Err(e) => (json!({"error": e}), true),
            },
            "pbo_read" => match self.pbo_read() {
                Ok(v) => (v, false),
                Err(e) => (json!({"error": e}), true),
            },
            "pbo_apply" => match self.pbo_apply(&req["config"]) {
                Ok(v) => (v, false),
                Err(e) => (json!({"error": e}), true),
            },
            "presets_list" => (tuning::presets(), false),
            "preset_save" => {
                let id = req["id"].as_str();
                let name = req["name"].as_str().unwrap_or("");
                let cfg = req["config"].clone();
                let extra = req.get("extra").cloned();
                match tuning::save_preset(id, name, cfg, extra) {
                    Ok(v) => {
                        self.state.lock().unwrap().broadcast("presets", &v);
                        (v, false)
                    }
                    Err(e) => (json!({"error": e}), true),
                }
            }
            "preset_delete" => {
                let id = req["id"].as_str().unwrap_or("");
                match tuning::delete_preset(id) {
                    Ok(v) => {
                        self.state.lock().unwrap().broadcast("presets", &v);
                        (v, false)
                    }
                    Err(e) => (json!({"error": e}), true),
                }
            }
            "preset_apply" => {
                let id = req["id"].as_str().unwrap_or("");
                match self.apply_preset(id) {
                    Ok(v) => (v, false),
                    Err(e) => (json!({"error": e}), true),
                }
            }
            "fan_read" => {
                let requested = self.send_service(Service::Fan, &json!({"action": "fan_status"}), false);
                if requested.is_ok() || fan::privileged_recovery_pending() || fan::local_recovery_pending() {
                    (self.state.lock().unwrap().fan_state.clone(), false)
                } else {
                    let s = fan::status();
                    self.state.lock().unwrap().fan_state = s.clone();
                    (s, false)
                }
            }
            "fan_cmd" => {
                let f_req = req["request"].clone();
                let action = f_req["action"].as_str().unwrap_or("");
                let elevate = match action {
                    "fan_status" => false,
                    "fan_restore" => fan::privileged_recovery_pending(),
                    _ => true,
                };
                match self.send_service(Service::Fan, &f_req, elevate) {
                    Ok(()) => (json!({"ok": true}), false),
                    Err(e) => (json!({"error": e}), true),
                }
            }
            "fan_ec_save" => {
                let text = req["text"].as_str().unwrap_or("");
                match fan::write_profile_text(text) {
                    Ok(()) => (json!({"text": text.trim()}), false),
                    Err(e) => (json!({"error": e}), true),
                }
            }
            "cooler_cmd" => {
                let Ok(creq) = serde_json::from_value::<cooler::Request>(req["request"].clone()) else {
                    return (json!({"error": "Invalid cooler request"}), true);
                };
                let res = self.cooler_call(creq);
                let is_err = !res["ok"].as_bool().unwrap_or(false);
                (res, is_err)
            }
            "lighting_connect" => {
                let elevate = req["elevate"].as_bool().unwrap_or(true);
                match self.start_service(Service::Lighting, elevate) {
                    Ok(()) => (json!({"ok": true}), false),
                    Err(e) => (json!({"error": e}), true),
                }
            }
            "lighting_cmd" => {
                let lreq = req["request"].clone();
                if lreq["action"].as_str() == Some("chassis") {
                    if let Some(zone) = lreq["zone"].as_str() {
                        let mut st = self.state.lock().unwrap();
                        if !st.prefs.last_chassis.is_object() {
                            st.prefs.last_chassis = json!({});
                        }
                        if let Some(obj) = st.prefs.last_chassis.as_object_mut() {
                            obj.insert(zone.to_owned(), lreq.clone());
                        }
                        st.lighting_state["last_chassis"] = st.prefs.last_chassis.clone();
                        save_ui_prefs(&st.prefs);
                    }
                }
                match self.send_service(Service::Lighting, &lreq, true) {
                    Ok(()) => (json!({"ok": true}), false),
                    Err(e) => (json!({"error": e}), true),
                }
            }
            "turbo_set" => {
                let enabled = req["enabled"].as_bool().unwrap_or(false);
                {
                    let mut st = self.state.lock().unwrap();
                    st.prefs.turbo_on_battery = enabled;
                    st.turbo_state["preferred"] = json!(enabled);
                    save_ui_prefs(&st.prefs);
                }
                match self.send_service(Service::Turbo, &json!({"action": "turbo_policy", "enabled": enabled}), true) {
                    Ok(()) => (json!({"ok": true}), false),
                    Err(e) => (json!({"error": e}), true),
                }
            }
            "ui_prefs_set" => {
                let mut st = self.state.lock().unwrap();
                if let Some(v) = req["language"].as_str() { st.prefs.language = v.to_owned(); }
                if let Some(v) = req["theme"].as_str() { st.prefs.theme = v.to_owned(); }
                if let Some(v) = req["accent"].as_str() { st.prefs.accent = v.to_owned(); }
                if let Some(v) = req["mode"].as_str() { st.prefs.mode = v.to_owned(); }
                if let Some(v) = req["poll_ms"].as_u64() { st.prefs.poll_ms = v.clamp(1000, 10_000); }
                if let Some(v) = req["gpu_poll"].as_bool() { st.prefs.gpu_poll = v; }
                if let Some(v) = req["tuning_poll"].as_bool() { st.prefs.tuning_poll = v; }
                if let Some(v) = req["close_to_tray"].as_bool() { st.prefs.close_to_tray = v; }
                if let Some(v) = req["cooler_auto_reconnect"].as_bool() { st.prefs.cooler_auto_reconnect = v; }
                save_ui_prefs(&st.prefs);
                let prefs_val = json!(st.prefs);
                st.broadcast("prefs", &prefs_val);
                let (_, cv) = &*self.wake_poll;
                cv.notify_all();
                (prefs_val, false)
            }
            "quit" => {
                self.shutdown();
                (json!({"quitting": true}), false)
            }
            _ => (json!({"error": format!("Unknown command: {cmd}")}), true),
        }
    }
}

fn send_one_rpc(socket: &Path, payload: &Value) -> Option<Value> {
    let mut stream = UnixStream::connect(socket).ok()?;
    let _ = stream.set_read_timeout(Some(Duration::from_secs(3)));
    let line = format!("{payload}\n");
    stream.write_all(line.as_bytes()).ok()?;
    let mut reply = String::new();
    BufReader::new(stream).read_line(&mut reply).ok()?;
    serde_json::from_str(reply.trim()).ok()
}

fn send_rpc_reply(tx: &mpsc::Sender<String>, id: &Value, (data, is_err): (Value, bool)) {
    let resp = if is_err {
        json!({"id": id, "ok": false, "error": data["error"]})
    } else {
        json!({"id": id, "ok": true, "data": data})
    };
    if let Ok(s) = serde_json::to_string(&resp) {
        let _ = tx.send(format!("{s}\n"));
    }
}

fn handle_client(daemon: Arc<Daemon>, stream: UnixStream) {
    let Ok(writer_stream) = stream.try_clone() else {
        return;
    };
    let (tx, rx) = mpsc::channel::<String>();
    let writer = thread::spawn(move || {
        let mut out = writer_stream;
        while let Ok(msg) = rx.recv() {
            if out.write_all(msg.as_bytes()).is_err() {
                break;
            }
            let _ = out.flush();
        }
    });

    let mut reader = BufReader::new(stream);
    let mut line = String::new();
    while !daemon.stop.load(Ordering::Acquire) {
        line.clear();
        match reader.read_line(&mut line) {
            Ok(0) | Err(_) => break,
            Ok(_) => {
                let trimmed = line.trim();
                if trimmed.is_empty() {
                    continue;
                }
                let Ok(req) = serde_json::from_str::<Value>(trimmed) else {
                    continue;
                };
                let id = req.get("id").cloned().unwrap_or(json!(0));
                let cmd = req["cmd"].as_str().unwrap_or("");
                if cmd == "quit" {
                    send_rpc_reply(&tx, &id, (json!({"quitting": true}), false));
                    drop(tx);
                    let _ = writer.join();
                    daemon.shutdown();
                    return;
                }
                match cmd {
                    // Instant in-memory/file RPCs stay inline so replies arrive in <1ms.
                    "ping" | "open_ui" | "subscribe" | "set_poll" | "presets_list"
                    | "preset_save" | "preset_delete" | "fan_ec_save" | "ui_prefs_set" => {
                        send_rpc_reply(&tx, &id, daemon.handle_rpc(req, Some(&tx)));
                    }
                    // System display/power/governor calls serialize on their own lane so they never block fan/lighting/PBO or GPU queries.
                    "system_read" | "system_set" => {
                        let d = Arc::clone(&daemon);
                        let reply_tx = tx.clone();
                        let _ = daemon.system_lane.send(Box::new(move || {
                            send_rpc_reply(&reply_tx, &id, d.handle_rpc(req, None));
                        }));
                    }
                    // SMU/tuning/PBO/preset calls serialize on the tuning lane so pkexec/SMU calls never race or stall other controls.
                    "tuning_read" | "tuning_apply" | "tuning_ensure" | "tuning_restore" | "pbo_read" | "pbo_apply" | "preset_apply" => {
                        let d = Arc::clone(&daemon);
                        let reply_tx = tx.clone();
                        let _ = daemon.tuning_lane.send(Box::new(move || {
                            send_rpc_reply(&reply_tx, &id, d.handle_rpc(req, None));
                        }));
                    }
                    // Fan commands serialize on their own lane so rapid curve -> manual/auto transitions preserve exact arrival order.
                    "fan_cmd" => {
                        let d = Arc::clone(&daemon);
                        let reply_tx = tx.clone();
                        let _ = daemon.fan_lane.send(Box::new(move || {
                            send_rpc_reply(&reply_tx, &id, d.handle_rpc(req, None));
                        }));
                    }
                    // Independent device/snapshot commands run concurrently without blocking the client reader.
                    _ => {
                        let d = Arc::clone(&daemon);
                        let reply_tx = tx.clone();
                        thread::spawn(move || {
                            send_rpc_reply(&reply_tx, &id, d.handle_rpc(req, None));
                        });
                    }
                }
            }
        }
    }
    drop(tx);
    let _ = writer.join();
    // Clean up subscriber on disconnect; wake telemetry loop so it can pause if empty
    let sub_empty = {
        let mut st = daemon.state.lock().unwrap();
        st.subscribers.retain(|_, s| s.send(String::new()).is_ok());
        st.subscribers.is_empty()
    };
    if sub_empty {
        let (_, cv) = &*daemon.wake_poll;
        cv.notify_all();
    }
}

fn main() -> ExitCode {
    unsafe {
        libc::mallopt(libc::M_ARENA_MAX, 2);
        libc::mallopt(libc::M_MMAP_THRESHOLD, 64 * 1024);
    }

    let args: Vec<String> = std::env::args().skip(1).collect();
    let open_mode = args.iter().find_map(|a| a.strip_prefix("--open="));
    let daemon_only = args.iter().any(|a| a == "--daemon-only");

    let sock = runtime_socket_path();
    if send_one_rpc(&sock, &json!({"id": 0, "cmd": "ping"})).is_some() {
        if !daemon_only {
            let _ = send_one_rpc(
                &sock,
                &json!({"id": 1, "cmd": "open_ui", "mode": open_mode}),
            );
        }
        return ExitCode::SUCCESS;
    }

    if let Some(parent) = sock.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let _ = fs::remove_file(&sock);
    let listener = match UnixListener::bind(&sock) {
        Ok(l) => l,
        Err(e) => {
            eprintln!("Failed binding {}: {e}", sock.display());
            return ExitCode::FAILURE;
        }
    };
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = fs::set_permissions(&sock, fs::Permissions::from_mode(0o600));
    }
    eprintln!("revo-ctrl-daemon listening on {}", sock.display());
    let _ = listener.set_nonblocking(true);

    let prefs = load_ui_prefs();
    let daemon = Daemon::new(prefs);
    daemon.start_workers();

    // Start tray thread (pure D-Bus StatusNotifierItem)
    let tray_daemon = Arc::clone(&daemon);
    let tray_stop = Arc::clone(&daemon.stop);
    let tray_thread = thread::spawn(move || {
        let snap_fn = {
            let d = Arc::clone(&tray_daemon);
            move || -> TraySnapshot {
                let snap_t = telemetry::snapshot();
                let mut st = d.state.lock().unwrap();
                st.last_telemetry = snap_t.clone();
                let zh = system_is_zh(&st.prefs.language);
                let cpu_t = snap_t["temperatures"]
                    .as_array()
                    .and_then(|arr| {
                        arr.iter()
                            .filter(|s| matches!(s["chip"].as_str(), Some("k10temp" | "coretemp" | "zenpower")))
                            .filter_map(|s| s["celsius"].as_f64())
                            .max_by(|a, b| a.total_cmp(b))
                    });
                let gpu = snap_t["nvidia_runtime"].as_str().unwrap_or("unknown");
                let fan_mode = if st.fan_state["restore_failed"] == true {
                    if zh { "恢复失败" } else { "restore failed" }
                } else if st.fan_state["restoring"] == true {
                    if zh { "恢复中" } else { "restoring" }
                } else {
                    match st.fan_state["active"]["kind"].as_str() {
                        Some("software_auto") => if zh { "软件自动" } else { "Software Auto" },
                        Some(kind) => kind,
                        None => "auto",
                    }
                };
                let status_line = match (zh, cpu_t) {
                    (true, Some(c)) => format!("CPU {:.0}°C · dGPU {} · 风扇 {}", c, gpu, fan_mode),
                    (false, Some(c)) => format!("CPU {:.0}°C · dGPU {} · Fan {}", c, gpu, fan_mode),
                    (true, None) => format!("dGPU {} · 风扇 {}", gpu, fan_mode),
                    (false, None) => format!("dGPU {} · Fan {}", gpu, fan_mode),
                };
                let presets = tuning::presets()["presets"]
                    .as_array()
                    .map(|arr| {
                        arr.iter()
                            .filter_map(|p| {
                                Some((p["id"].as_str()?.to_owned(), p["name"].as_str()?.to_owned()))
                            })
                            .collect()
                    })
                    .unwrap_or_default();
                let sys = system::run(system::Request::Read).unwrap_or_default();
                let power_active = sys["power"]["active"].as_str().unwrap_or("").to_owned();
                let power_options = sys["power"]["options"]
                    .as_array()
                    .map(|arr| {
                        arr.iter()
                            .filter_map(|o| o["name"].as_str().map(str::to_owned))
                            .collect()
                    })
                    .unwrap_or_default();
                TraySnapshot {
                    status_line,
                    presets,
                    power_active,
                    power_options,
                    zh,
                }
            }
        };
        let act_fn = {
            let d = Arc::clone(&tray_daemon);
            move |action: TrayAction| match action {
                TrayAction::OpenUi(mode) => d.open_or_raise_ui(mode),
                TrayAction::ApplyPreset(id) => {
                    let d2 = Arc::clone(&d);
                    thread::spawn(move || {
                        let _ = d2.apply_preset(&id);
                    });
                }
                TrayAction::SetPower(val) => {
                    let d2 = Arc::clone(&d);
                    thread::spawn(move || {
                        let _guard = d2.system_lock.lock().unwrap();
                        if let Ok(sys) = system::run(system::Request::Power { value: val }) {
                            let mut st = d2.state.lock().unwrap();
                            st.last_system = sys.clone();
                            st.broadcast("system", &sys);
                        }
                    });
                }
                TrayAction::Quit => d.shutdown(),
            }
        };
        run_tray(tray_stop, snap_fn, act_fn);
    });

    if let Some(m) = open_mode {
        daemon.open_or_raise_ui(Some(m));
    } else if !daemon_only {
        daemon.open_or_raise_ui(None);
    }

    while !daemon.stop.load(Ordering::Acquire) {
        match listener.accept() {
            Ok((stream, _)) => {
                let d = Arc::clone(&daemon);
                thread::spawn(move || handle_client(d, stream));
            }
            Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => {
                thread::sleep(Duration::from_millis(60));
            }
            Err(_) => break,
        }
    }

    let _ = fs::remove_file(&sock);
    let _ = tray_thread.join();
    ExitCode::SUCCESS
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pbo_merge_read_replaces_stale_all_co_and_keeps_per_core() {
        let mut dst = json!({"all_co": -10, "ppt_w": 120});
        let hw = json!({
            "fmax_mhz": 5750,
            "scalar": 3,
            "co_readable": true,
            "per_core_co": [-20, -15, -20, -25]
        });
        merge_pbo_read(&mut dst, &hw);
        assert!(dst.get("all_co").is_none());
        assert_eq!(dst["per_core_co"], json!([-20, -15, -20, -25]));
        assert_eq!(dst["fmax_mhz"], 5750);
        assert_eq!(dst["scalar"], 3);
        assert_eq!(dst["ppt_w"], 120);
    }

    #[test]
    fn pbo_merge_read_ignores_co_when_unreadable() {
        let mut dst = json!({"all_co": -15});
        let hw = json!({"fmax_mhz": 5600, "scalar": null, "co_readable": false, "per_core_co": [null, null]});
        merge_pbo_read(&mut dst, &hw);
        assert_eq!(dst["all_co"], -15);
        assert!(dst.get("per_core_co").is_none());
        assert_eq!(dst["fmax_mhz"], 5600);
    }

    #[test]
    fn pbo_merge_apply_prefers_verified_readback() {
        let mut dst = json!({"all_co": -10});
        let cfg = json!({"all_co": -20, "fmax_mhz": 5700});
        let rep = json!({"verified": true, "readback": {"values": [-20, -20, -20, -20]}});
        merge_pbo_apply(&mut dst, &cfg, &rep);
        assert!(dst.get("all_co").is_none());
        assert_eq!(dst["per_core_co"], json!([-20, -20, -20, -20]));
        assert_eq!(dst["fmax_mhz"], 5700);
    }

    #[test]
    fn pbo_merge_apply_skips_failed_targets_and_keeps_real_readback() {
        let mut dst = json!({"fmax_mhz": 5450, "per_core_co": [-10, -10]});
        let cfg = json!({"per_core_co": [-30, -30], "fmax_mhz": 5800, "scalar": 3});
        let rep = json!({
            "applied": [{"target": "pbo.scalar", "value": 3}, {"target": "pbo.per_core_co", "cores": 2}],
            "failed": [{"target": "pbo.fmax_mhz", "error": "Unsupported (0xF9)"}],
            "verified": false,
            "readback": {"values": [-10, -10]}
        });
        merge_pbo_apply(&mut dst, &cfg, &rep);
        assert_eq!(dst["fmax_mhz"], 5450);
        assert_eq!(dst["scalar"], 3);
        assert_eq!(dst["per_core_co"], json!([-10, -10]));
    }

    #[test]
    fn evict_authorized_service_clears_slot_when_empty() {
        let slot = Mutex::new(Some(AuthorizedControls {
            process: RunningChild {
                stdin: None,
                pending_auth: None,
            },
            ready: true,
            services: vec![Service::Fan, Service::Lighting],
            pending: vec![
                (Service::Fan, json!({"action": "fan_status"})),
                (Service::Lighting, json!({"action": "effect"})),
            ],
        }));

        evict_authorized_service(&slot, Service::Fan);
        {
            let guard = slot.lock().unwrap();
            let running = guard.as_ref().expect("slot stays active for Lighting");
            assert_eq!(running.services, vec![Service::Lighting]);
            assert_eq!(running.pending.len(), 1);
            assert_eq!(running.pending[0].0, Service::Lighting);
        }

        evict_authorized_service(&slot, Service::Lighting);
        assert!(slot.lock().unwrap().is_none());
    }

    #[test]
    fn run_cmd_output_timeout_kills_hung_child() {
        let ok = run_cmd_output_timeout(
            Command::new("echo").arg("hi"),
            Duration::from_secs(2),
            "echo",
        )
        .unwrap();
        assert_eq!(String::from_utf8_lossy(&ok.stdout).trim(), "hi");

        let err = run_cmd_output_timeout(
            Command::new("sleep").arg("5"),
            Duration::from_millis(150),
            "sleep",
        )
        .unwrap_err();
        assert!(err.contains("timed out"), "unexpected error: {err}");
    }

    #[test]
    fn coalesce_cooler_batch_keeps_latest_slider_updates() {
        let (tx1, rx1) = mpsc::channel();
        let (tx2, rx2) = mpsc::channel();
        let (tx3, _rx3) = mpsc::channel();
        let batch = vec![
            (
                cooler::Request::Pump {
                    mode: "7v".into(),
                    duty: Some(30),
                },
                Some(tx1),
            ),
            (cooler::Request::Fan { duty: 25 }, Some(tx2)),
            (
                cooler::Request::Pump {
                    mode: "8v".into(),
                    duty: Some(60),
                },
                Some(tx3),
            ),
        ];
        let kept = coalesce_cooler_batch(batch, &json!({"connected": true}));
        assert_eq!(kept.len(), 2);
        assert!(matches!(
            kept[0].0,
            cooler::Request::Fan { duty: 25 }
        ));
        assert!(matches!(
            kept[1].0,
            cooler::Request::Pump {
                duty: Some(60),
                ..
            }
        ));
        assert_eq!(rx1.try_recv().unwrap()["reply"]["event"], "coalesced");
        assert!(rx2.try_recv().is_err());
    }

    #[test]
    fn merge_tuning_apply_keeps_only_succeeded_targets_and_clears_reset_locks() {
        let mut dst = json!({
            "gpu": {
                "index": 0,
                "powerLimitW": 130,
                "lockGpuClocks": {"min": 1500, "max": 2400}
            }
        });
        let cfg = json!({
            "gpu": {
                "index": 0,
                "powerLimitW": 175,
                "resetGpuClocks": true
            },
            "cpu": {
                "policies": [
                    {"id": "policy0", "governor": "performance", "maxFreqKhz": 5200000}
                ]
            }
        });
        let rep = json!({
            "results": [
                {"target": "gpu/reset-gpu-clocks", "ok": true},
                {"target": "gpu/power-limit", "ok": false, "error": "Firmware ceiling stayed at 95 W"},
                {"target": "cpu/policy0/scaling_governor", "ok": true},
                {"target": "cpu/policy0/scaling_max_freq", "ok": false, "error": "EACCES"}
            ]
        });
        merge_tuning_apply(&mut dst, &cfg, &rep);
        assert_eq!(dst["gpu"]["powerLimitW"], 130);
        assert!(dst["gpu"].get("lockGpuClocks").is_none());
        assert_eq!(dst["cpu"]["policies"][0]["governor"], "performance");
        assert!(dst["cpu"]["policies"][0].get("maxFreqKhz").is_none());
    }

    #[test]
    fn clearing_the_last_clock_lock_survives_a_restart() {
        let dir = std::env::temp_dir().join(format!("revo-tuning-reset-{}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        let path = dir.join("tuning-last.json");
        for (lock, reset, target) in [
            ("lockGpuClocks", "resetGpuClocks", "gpu/reset-gpu-clocks"),
            ("lockMemoryClocks", "resetMemoryClocks", "gpu/reset-memory-clocks"),
        ] {
            let original = json!({"gpu": {"index": 0, (lock): {"min": 800, "max": 1500}}});
            save_tuning_last(&path, &original).unwrap();
            let config = json!({"gpu": {"index": 0, (reset): true}});
            let apply = |ok| {
                let report = json!({"results": [{"target": target, "ok": ok}]});
                persist_tuning_apply(&path, load_tuning_last(&path).unwrap(), &config, &report).unwrap()
            };
            assert_eq!(apply(false), Some(original.clone()));
            assert_eq!(load_tuning_last(&path).unwrap(), Some(original));
            let updated = apply(true);
            assert_eq!(load_tuning_last(&path).unwrap(), None);
            assert_eq!(updated, None);
        }
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn invalid_saved_cpu_policy_list_is_rejected_before_merge() {
        let dir = std::env::temp_dir().join(format!("revo-tuning-invalid-{}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        let path = dir.join("tuning-last.json");
        fs::write(&path, r#"{"cpu":{"policies":"bad"}}"#).unwrap();
        assert!(load_tuning_last(&path).is_err());
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn rejected_gpu_update_leaves_all_saved_gpu_settings_intact() {
        let original = json!({"gpu": {"index": 0, "powerLimitW": 60}});
        let mut saved = original.clone();
        let request = json!({"gpu": {
            "index": 1, "powerLimitW": 50, "lockGpuClocks": {"min": 800, "max": 1600}
        }});
        let report = json!({"results": [{"target": "gpu/power-limit", "ok": false}]});
        merge_tuning_apply(&mut saved, &request, &report);
        assert_eq!(saved, original);
    }
}
