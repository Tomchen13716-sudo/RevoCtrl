//! Performance tuning: CPU frequency/governor/EPP/boost, RAPL powercap, AMD SMU, NVIDIA GPU, and presets.

use crate::linux;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    fs::{self, File, OpenOptions},
    io::{self, Read, Write},
    os::unix::{
        fs::{MetadataExt, OpenOptionsExt, PermissionsExt},
        io::AsRawFd,
    },
    path::{Path, PathBuf},
    process::{Command, Stdio},
    thread,
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};

const SYSFS: &str = "/sys";
pub const PRESET_FILE: &str = "presets.v1.json";
const LEGACY_PRESET_FILE: &str = "tuning-presets.v1.json";
const CPU_FREQ_DIR: &str = "devices/system/cpu/cpufreq";
const AMD_PSTATE_DIR: &str = "devices/system/cpu/amd_pstate";
const POWERCAP_DIR: &str = "class/powercap";

fn sys(path: &str) -> PathBuf {
    Path::new(SYSFS).join(path)
}

fn words(value: Option<String>) -> Vec<String> {
    value
        .unwrap_or_default()
        .split_whitespace()
        .map(str::to_owned)
        .collect()
}

fn policy_status(dir: &Path) -> Option<Value> {
    let id = linux::name(dir).to_owned();
    let read = |node: &str| linux::text(dir.join(node));
    let cpus = read("affected_cpus")?;
    let number = |node: &str| read(node).and_then(|value| value.parse::<u64>().ok());
    let governors = words(read("scaling_available_governors"));
    let epps = words(read("energy_performance_available_preferences"));
    let frequencies = read("scaling_available_frequencies")
        .unwrap_or_default()
        .split_whitespace()
        .filter_map(|value| value.parse::<u64>().ok())
        .collect::<Vec<u64>>();
    Some(json!({
        "id": id,
        "cpus": cpus.split_whitespace().collect::<Vec<_>>().join(" "),
        "driver": read("scaling_driver"),
        "cpuinfo_min_khz": number("cpuinfo_min_freq"),
        "cpuinfo_max_khz": number("cpuinfo_max_freq"),
        "governor": read("scaling_governor"),
        "available_governors": if governors.is_empty() {
            read("scaling_governor").map(|value| vec![value]).unwrap_or_default()
        } else {
            governors
        },
        "min_freq_khz": number("scaling_min_freq"),
        "max_freq_khz": number("scaling_max_freq"),
        "cur_freq_khz": number("scaling_cur_freq"),
        "epp": read("energy_performance_preference"),
        "available_epps": epps,
        "boost": read("boost")
            .map(|value| value.trim() != "0")
            .or_else(|| crate::turbo::global_boost(Path::new(SYSFS))),
        "scaling_available_frequencies": frequencies,
    }))
}

fn amd_pstate_mode() -> Option<String> {
    linux::text(sys(AMD_PSTATE_DIR).join("status"))
}

fn amd_dynamic_epp() -> Option<String> {
    linux::text(sys(AMD_PSTATE_DIR).join("dynamic_epp"))
}

mod powercap;

fn nvidia(args: &[&str]) -> Result<String, String> {
    let bin = linux::find_bin("nvidia-smi", &["/usr/bin", "/usr/local/bin", "/bin"], true)
        .ok_or_else(|| "nvidia-smi not found".to_owned())?;
    run_tool(&bin.to_string_lossy(), args)
}

fn run_tool_timeout(program: &str, args: &[&str], limit: &str) -> Result<String, String> {
    let output = linux::run_timeout_output(program, args, limit)?;
    let out = String::from_utf8_lossy(&output.stdout).trim().to_owned();
    if !output.status.success() {
        let err = String::from_utf8_lossy(&output.stderr).trim().to_owned();
        return Err(if err.is_empty() { out } else { err });
    }
    Ok(out)
}

fn run_tool(program: &str, args: &[&str]) -> Result<String, String> {
    run_tool_timeout(program, args, "5s")
}

const GPU_FIELDS_MODERN: &str = "index,name,persistence_mode,temperature.gpu,utilization.gpu,memory.total,memory.used,power.draw,power.limit,enforced.power.limit,power.min_limit,power.max_limit,power.default_limit,clocks.current.sm,clocks.max.sm,clocks.current.memory,clocks.max.mem";
const GPU_FIELDS_COMPAT: &str = "index,name,persistence_mode,temperature.gpu,utilization.gpu,memory.total,memory.used,power.draw,power.limit,power.min_limit,power.max_limit,clocks.current.sm,clocks.max.sm,clocks.current.memory,clocks.max.mem";

/// Classify GeForce RTX generations we tune (30 = Ampere, 40 = Ada, 50 = Blackwell).
/// Unknown/older cards keep working through the same NVML/sysfs paths.
fn gpu_series(name: &str) -> (&'static str, &'static str) {
    let upper = name.to_ascii_uppercase();
    if upper.contains("RTX 50") {
        ("RTX 50", "Blackwell")
    } else if upper.contains("RTX 40") {
        ("RTX 40", "Ada Lovelace")
    } else if upper.contains("RTX 30") {
        ("RTX 30", "Ampere")
    } else if upper.contains("RTX 20") {
        ("RTX 20", "Turing")
    } else if upper.contains("GTX") {
        ("GTX", "Pascal or newer")
    } else {
        ("unknown", "unknown")
    }
}

fn gpu_row(line: &str, fields: &str) -> Option<Value> {
    let fields: Vec<&str> = fields.split(',').collect();
    let cells: Vec<&str> = line.split(',').map(str::trim).collect();
    if cells.len() < fields.len() {
        return None;
    }
    let column = |name: &str| -> Option<&str> {
        fields.iter().position(|field| *field == name).and_then(|index| cells.get(index)).copied()
    };
    let number = |name: &str| -> Value {
        column(name)
            .and_then(|value| value.parse::<f64>().ok())
            .filter(|value| value.is_finite())
            .map(Value::from)
            .unwrap_or(Value::Null)
    };
    let text = |name: &str| -> Value {
        column(name)
            .filter(|value| !value.is_empty() && !value.starts_with('['))
            .map(|value| json!(value))
            .unwrap_or(Value::Null)
    };
    let name = column("name").unwrap_or("").to_owned();
    let (series, architecture) = gpu_series(&name);
    let mut row = json!({
        "index": number("index"),
        "name": name,
        "series": series,
        "architecture": architecture,
        "persistence": text("persistence_mode"),
        "power_draw_w": number("power.draw"),
        "power_limit_w": number("power.limit"),
        "enforced_power_limit_w": number("enforced.power.limit"),
        "power_min_w": number("power.min_limit"),
        "power_max_w": number("power.max_limit"),
        "power_default_w": number("power.default_limit"),
        "sm_clock_mhz": number("clocks.current.sm"),
        "sm_max_mhz": number("clocks.max.sm"),
        "sm_min_mhz": null,
        "mem_clock_mhz": number("clocks.current.memory"),
        "mem_max_mhz": number("clocks.max.mem"),
        "temperature_c": number("temperature.gpu"),
        "memory_total_mib": number("memory.total"),
        "memory_used_mib": number("memory.used"),
        "utilization": number("utilization.gpu"),
        "lock_gpu_min_mhz": null,
        "lock_gpu_max_mhz": null,
        "lock_mem_min_mhz": null,
        "lock_mem_max_mhz": null,
        "supported_mem_clocks": [],
    });
    // Older drivers expose no `enforced.power.limit`; the current limit is the
    // closest driver-reported ceiling for status/readback.
    if row["enforced_power_limit_w"].is_null() && !row["power_limit_w"].is_null() {
        row["enforced_power_limit_w"] = row["power_limit_w"].clone();
    }
    Some(row)
}

fn query_gpu_rows(fields: &str) -> Result<Vec<Value>, String> {
    let query = format!("--query-gpu={fields}");
    let rows = nvidia(&[&query, "--format=csv,noheader,nounits"])?;
    let gpus: Vec<Value> = rows.lines().filter_map(|line| gpu_row(line, fields)).collect();
    if gpus.is_empty() {
        Err(format!("Unexpected nvidia-smi GPU output: {rows}"))
    } else {
        Ok(gpus)
    }
}

fn merge_gpu_runtime_targets(row: &mut Value) {
    if !row["software_cap_w"].is_null() {
        row["power_limit_w"] = Value::Null;
        row["software_cap_w"] = Value::Null;
    }
    if let Some(target) = gpu_power_target() {
        row["power_limit_w"] = Value::from(target);
        row["software_cap_w"] = Value::from(target);
    }
    let gpu_lock = gpu_clock_target();
    row["lock_gpu_min_mhz"] = gpu_lock.map_or(Value::Null, |pair| Value::from(pair.min));
    row["lock_gpu_max_mhz"] = gpu_lock.map_or(Value::Null, |pair| Value::from(pair.max));
    let mem_lock = gpu_mem_clock_target();
    row["lock_mem_min_mhz"] = mem_lock.map_or(Value::Null, |pair| Value::from(pair.min));
    row["lock_mem_max_mhz"] = mem_lock.map_or(Value::Null, |pair| Value::from(pair.max));
}

fn gpu_status() -> Value {
    use std::sync::Mutex;
    static LAST_GPU: Mutex<Option<Value>> = Mutex::new(None);
    let rt = crate::telemetry::nvidia_runtime_status();
    if matches!(
        rt,
        crate::telemetry::GpuRuntime::Suspended | crate::telemetry::GpuRuntime::NotDetected
    ) {
        if let Some(mut cached) = LAST_GPU.lock().unwrap().clone() {
            if let Some(row) = cached["gpus"].as_array_mut().and_then(|gpus| gpus.first_mut()) {
                for live_key in [
                    "power_draw_w",
                    "sm_clock_mhz",
                    "mem_clock_mhz",
                    "temperature_c",
                    "utilization",
                ] {
                    row[live_key] = Value::Null;
                }
                merge_gpu_runtime_targets(row);
            }
            return cached;
        }
    } else {
        // `enforced.power.limit` / `power.default_limit` are absent on older
        // drivers (common on RTX 30 series). Retry with the universal columns
        // instead of hiding the whole GPU panel when one optional column fails.
        let mut gpus = query_gpu_rows(GPU_FIELDS_MODERN)
            .or_else(|_| query_gpu_rows(GPU_FIELDS_COMPAT))
            .unwrap_or_default();
        if let Some(row) = gpus.first_mut() {
            merge_gpu_runtime_targets(row);
        }
        if !gpus.is_empty() {
            let val = json!({ "available": true, "gpus": gpus });
            *LAST_GPU.lock().unwrap() = Some(val.clone());
            return val;
        }
    }
    let mut gpus = Vec::new();
    for dir in linux::entries(Path::new("/proc/driver/nvidia/gpus")) {
        if !dir.is_dir() {
            continue;
        }
        let information = linux::text(dir.join("information")).unwrap_or_default();
        let field = |wanted: &str| {
            information.lines().find_map(|line| {
                let (key, value) = line.split_once(':')?;
                (key.trim() == wanted).then(|| value.trim().to_owned())
            })
        };
        let name = field("Model").unwrap_or_default();
        let (series, architecture) = gpu_series(&name);
        let mut row = json!({
            "index": field("Device Minor").and_then(|value| value.parse::<u64>().ok()).unwrap_or(0),
            "name": name,
            "series": series,
            "architecture": architecture,
            "persistence": null,
            "power_draw_w": null,
            "power_limit_w": null,
            "enforced_power_limit_w": null,
            "power_min_w": null,
            "power_max_w": null,
            "power_default_w": null,
            "sm_clock_mhz": null,
            "sm_max_mhz": null,
            "sm_min_mhz": null,
            "mem_clock_mhz": null,
            "mem_max_mhz": null,
            "temperature_c": null,
            "memory_total_mib": null,
            "memory_used_mib": null,
            "utilization": null,
            "lock_gpu_min_mhz": null,
            "lock_gpu_max_mhz": null,
            "lock_mem_min_mhz": null,
            "lock_mem_max_mhz": null,
            "supported_mem_clocks": [],
        });
        if gpus.is_empty() {
            merge_gpu_runtime_targets(&mut row);
        }
        gpus.push(row);
    }
    json!({ "available": !gpus.is_empty(), "gpus": gpus })
}

pub fn gpu_caps() -> Result<Value, String> {
    gpu_caps_for(crate::telemetry::nvidia_runtime_status())
}

fn gpu_caps_for(rt: crate::telemetry::GpuRuntime) -> Result<Value, String> {
    if matches!(
        rt,
        crate::telemetry::GpuRuntime::Suspended | crate::telemetry::GpuRuntime::NotDetected
    ) {
        return Ok(json!({ "supported_mem_clocks": [] }));
    }
    let output = nvidia(&["--query-supported-clocks=mem", "--format=csv,noheader"])?;
    let mut clocks: Vec<u64> = Vec::new();
    for line in output.lines() {
        if let Some(value) = line
            .trim()
            .split_whitespace()
            .next()
            .and_then(|value| value.parse::<u64>().ok())
        {
            if !clocks.contains(&value) {
                clocks.push(value);
            }
        }
    }
    Ok(json!({ "supported_mem_clocks": clocks }))
}

fn smu_tool() -> Option<String> {
    let mut dirs = vec![
        PathBuf::from("/usr/local/bin"),
        PathBuf::from("/usr/bin"),
        PathBuf::from("/bin"),
    ];
    dirs.extend(std::env::split_paths(&std::env::var("PATH").unwrap_or_default()));
    for dir in dirs {
        for tool in ["ryzenadj", "ryzenadj-ng"] {
            let path = dir.join(tool);
            if path.is_file() {
                return Some(path.to_string_lossy().into_owned());
            }
        }
    }
    None
}

const SMU_DIR: &str = "/sys/kernel/ryzen_smu_drv";

fn smu_node(name: &str) -> Option<PathBuf> {
    let path = Path::new(SMU_DIR).join(name);
    path.exists().then_some(path)
}

pub fn smu_tool_path() -> Option<String> {
    linux::find_bin("smu_debug_tool", &["/usr/local/bin", "/usr/bin"], true)
        .map(|path| path.to_string_lossy().into_owned())
}

fn read_node(name: &str) -> Option<String> {
    smu_node(name).and_then(|path| linux::text(&path))
}

fn smu_status() -> Value {
    let driver = Path::new(SMU_DIR).is_dir();
    let pm_table = smu_node("pm_table").is_some();
    let tool = smu_tool_path();
    let adj = smu_tool();
    json!({
        "available": (driver && is_zen5_mobile() && smu_node("mp1_smu_cmd").is_some() && smu_node("smu_args").is_some()) || adj.is_some(),
        "driver": driver,
        "version": read_node("version"),
        "codename": read_node("codename"),
        "mp1_if": read_node("mp1_if_version"),
        "pm_table": pm_table,
        "path": if driver { json!(SMU_DIR) } else { Value::Null },
        "tool": tool,
        "ryzenadj": adj,
        "limits_readable": false,
    })
}

pub fn smu_send(message: u32, args: &[u32]) -> Result<Value, String> {
    if !Path::new(SMU_DIR).is_dir() {
        return Err("ryzen_smu driver not loaded (run `sudo modprobe ryzen_smu`)".to_owned());
    }
    let args_path = Path::new(SMU_DIR).join("smu_args");
    let cmd_path = Path::new(SMU_DIR).join("mp1_smu_cmd");
    let mut words = [0u32; 6];
    for (slot, value) in words.iter_mut().zip(args.iter()) {
        *slot = *value;
    }
    let mut payload = [0u8; 24];
    for (index, word) in words.iter().enumerate() {
        payload[index * 4..index * 4 + 4].copy_from_slice(&word.to_le_bytes());
    }
    let mut file = OpenOptions::new()
        .write(true)
        .open(&args_path)
        .map_err(|error| format!("{}: {error}", args_path.display()))?;
    file.write_all(&payload)
        .map_err(|error| format!("{}: {error}", args_path.display()))?;
    file.flush().ok();
    drop(file);

    let mut file = OpenOptions::new()
        .write(true)
        .open(&cmd_path)
        .map_err(|error| format!("{}: {error}", cmd_path.display()))?;
    file.write_all(&message.to_le_bytes())
        .map_err(|error| format!("{}: {error}", cmd_path.display()))?;
    file.flush().ok();
    drop(file);

    let mut response = [0u8; 4];
    let status = fs::read(&cmd_path)
        .map(|bytes| {
            let len = bytes.len().min(4);
            response[..len].copy_from_slice(&bytes[..len]);
            u32::from_le_bytes(response)
        })
        .ok();
    let ok = match status {
        Some(code) => message == 0 || code == 0x01,
        None => false,
    };
    Ok(json!({
        "message": format!("0x{message:02X}"),
        "args": words,
        "status": status.map(|code| format!("0x{code:02X}")),
        "ok": ok,
    }))
}

pub fn status() -> Value {
    let policies: Vec<Value> = linux::entries(sys(CPU_FREQ_DIR))
        .iter()
        .filter(|dir| dir.is_dir() && linux::name(dir).starts_with("policy"))
        .filter_map(|dir| policy_status(dir))
        .collect();
    json!({
        "cpu": {
            "available": !policies.is_empty(),
            "driver": policies.first().and_then(|value| value["driver"].as_str().map(str::to_owned)),
            "policies": policies,
        },
        "amdPstate": amd_pstate_mode(),
        "amdDynamicEpp": amd_dynamic_epp(),
        "power": powercap::status(&sys(POWERCAP_DIR)),
        "smu": smu_status(),
        "gpu": gpu_status(),
        "fan": crate::fan::status(),
    })
}

#[derive(Debug, Clone, Default, Deserialize, Serialize)]
#[serde(rename_all = "camelCase", default)]
pub struct CpuPolicyRequest {
    pub id: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub governor: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub min_freq_khz: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub max_freq_khz: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub epp: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub boost: Option<bool>,
}

#[derive(Debug, Clone, Default, Deserialize, Serialize)]
#[serde(rename_all = "camelCase", default)]
pub struct CpuRequest {
    pub policies: Vec<CpuPolicyRequest>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub amd_status: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub dynamic_epp: Option<String>,
    /// Explicit global CPU boost selector (Intel no_turbo / cpufreq boost).
    #[serde(skip_serializing_if = "Option::is_none")]
    pub boost: Option<bool>,
}

#[derive(Debug, Clone, Default, Deserialize, Serialize)]
#[serde(rename_all = "camelCase", default)]
pub struct PowerDomainRequest {
    pub id: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub enabled: Option<bool>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub limit_mw: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub constraint: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub constraint_name: Option<String>,
}

#[derive(Debug, Clone, Default, Deserialize, Serialize)]
#[serde(rename_all = "camelCase", default)]
pub struct PowerRequest {
    pub domains: Vec<PowerDomainRequest>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Deserialize, Serialize)]
#[serde(rename_all = "camelCase", default)]
pub struct ClockPair {
    pub min: u64,
    pub max: u64,
}

impl ClockPair {
    fn normalized(self) -> Self {
        Self {
            min: self.min.min(self.max),
            max: self.min.max(self.max),
        }
    }
}

#[derive(Debug, Clone, Default, Deserialize, Serialize)]
#[serde(rename_all = "camelCase", default)]
pub struct GpuRequest {
    #[serde(skip_serializing_if = "Option::is_none")]
    pub index: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub power_limit_w: Option<f64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub lock_gpu_clocks: Option<ClockPair>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub lock_memory_clocks: Option<ClockPair>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub reset_gpu_clocks: Option<bool>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub reset_memory_clocks: Option<bool>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub persistence: Option<bool>,
}

#[derive(Debug, Clone, Default, Deserialize, Serialize)]
#[serde(rename_all = "camelCase", default)]
pub struct SmuRequest {
    #[serde(skip_serializing_if = "Option::is_none")]
    pub stapm_limit_mw: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub fast_limit_mw: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub slow_limit_mw: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub stapm_time: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub slow_time: Option<u64>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub tctl_temp: Option<u64>,
}

#[derive(Debug, Clone, Default, Deserialize, Serialize)]
#[serde(rename_all = "camelCase", default)]
pub struct Request {
    pub cpu: CpuRequest,
    pub power: PowerRequest,
    pub gpu: GpuRequest,
    pub smu: SmuRequest,
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub verify: bool,
}

fn write_node(path: &Path, value: &str) -> Result<String, String> {
    let mut file: File = OpenOptions::new()
        .write(true)
        .open(path)
        .map_err(|error| format!("{}: {error}", path.display()))?;
    file.write_all(value.as_bytes())
        .map_err(|error| format!("{}: {error}", path.display()))?;
    file.flush().ok();
    Ok(linux::text(path).unwrap_or_default())
}

mod boost;
pub use boost::BoostBudget;

struct Report {
    gpu_boost: Option<BoostBudget>,
    items: Vec<Value>,
}

impl Report {
    fn record(&mut self, target: &str, result: Result<String, String>) {
        match result {
            Ok(back) => self.items.push(json!({ "target": target, "ok": true, "value": back })),
            Err(error) => self.items.push(json!({ "target": target, "ok": false, "error": error })),
        }
    }
}

fn valid_sysfs_id(id: &str) -> bool {
    !id.is_empty()
        && !id.contains('/')
        && !id.contains('\\')
        && id != "."
        && id != ".."
        && !id.contains("..")
}

fn write_policy_boost(dir: &Path, boost: bool) -> Result<String, String> {
    let value = if boost { "1" } else { "0" };
    write_node(&dir.join("boost"), value)?;
    let readback = linux::text(dir.join("boost")).unwrap_or_default();
    if readback.trim() != value {
        return Err(format!(
            "Kernel did not accept boost state (wrote {value}, read '{}')",
            readback.trim()
        ));
    }
    Ok(format!("CPU boost {}", if boost { "enabled" } else { "disabled" }))
}

/// Global `cpufreq/boost` changes every policy. Use it only when this request
/// covers all policies with one value; otherwise report an error instead of
/// silently overwriting another policy's boost setting.
fn global_boost_scope(requested: &[(String, bool)], all_policies: &[String]) -> Result<bool, String> {
    let Some(first) = requested.first() else {
        return Err("No CPU boost request".to_owned());
    };
    if requested.iter().any(|(_, value)| *value != first.1) {
        return Err("Conflicting CPU boost values across policies".to_owned());
    }
    let covers_all = !all_policies.is_empty()
        && all_policies.iter().all(|id| requested.iter().any(|(requested_id, _)| requested_id == id));
    if !covers_all {
        return Err(
            "Per-policy boost node is unavailable; change CPU Boost for all policies together".to_owned()
        );
    }
    Ok(first.1)
}

fn apply_cpu(request: &CpuRequest, report: &mut Report) {
    let mut global_boost_requests: Vec<(String, bool)> = Vec::new();
    for policy in &request.policies {
        if !valid_sysfs_id(&policy.id) {
            report.record(&format!("cpu/{}", policy.id), Err("Invalid policy id".to_owned()));
            continue;
        }
        let dir = sys(&format!("{CPU_FREQ_DIR}/{}", policy.id));
        if !dir.is_dir() {
            report.record(
                &format!("cpu/{}", policy.id),
                Err(format!("{} does not exist", dir.display())),
            );
            continue;
        }
        let bound = |node: &str| {
            linux::text(dir.join(node)).and_then(|value| value.parse::<u64>().ok())
        };
        let min_bound = bound("cpuinfo_min_freq").unwrap_or(100_000);
        let max_bound = bound("cpuinfo_max_freq").unwrap_or(8_000_000);
        let (current_min, current_max) = (
            bound("scaling_min_freq").unwrap_or(min_bound),
            bound("scaling_max_freq").unwrap_or(max_bound),
        );
        let min = policy.min_freq_khz.map(|value| value.clamp(min_bound, max_bound));
        let max = policy.max_freq_khz.map(|value| value.clamp(min_bound, max_bound));
        let writes: Vec<(&str, u64)> = match (min, max) {
            (Some(min), Some(max)) => {
                let (min, max) = if min > max { (max, min) } else { (min, max) };
                let order: [(&str, u64); 2] = if min >= current_max {
                    [("scaling_max_freq", max), ("scaling_min_freq", min)]
                } else {
                    [("scaling_min_freq", min), ("scaling_max_freq", max)]
                };
                order.to_vec()
            }
            (Some(min), None) => vec![("scaling_min_freq", min.min(current_max))],
            (None, Some(max)) => vec![("scaling_max_freq", max.max(current_min))],
            (None, None) => Vec::new(),
        };
        for (node, value) in writes {
            report.record(
                &format!("cpu/{}/{}", policy.id, node),
                write_node(&dir.join(node), &value.to_string()),
            );
        }
        let choice = |node: &str, available_node: &str, value: &str| {
            let available = words(linux::text(dir.join(available_node)));
            if available.is_empty() || available.iter().any(|item| item == value) {
                write_node(&dir.join(node), value)
            } else {
                Err(format!("{value} not in {}", available.join("/")))
            }
        };
        if let Some(governor) = policy.governor.as_deref().filter(|value| !value.is_empty()) {
            report.record(
                &format!("cpu/{}/scaling_governor", policy.id),
                choice("scaling_governor", "scaling_available_governors", governor),
            );
        }
        if let Some(epp) = policy.epp.as_deref().filter(|value| !value.is_empty()) {
            report.record(
                &format!("cpu/{}/energy_performance_preference", policy.id),
                choice(
                    "energy_performance_preference",
                    "energy_performance_available_preferences",
                    epp,
                ),
            );
        }
        if let Some(boost) = policy.boost {
            if dir.join("boost").exists() {
                report.record(&format!("cpu/{}/boost", policy.id), write_policy_boost(&dir, boost));
            } else {
                global_boost_requests.push((policy.id.clone(), boost));
            }
        }
    }
    if let Some(boost) = request.boost {
        report.record(
            "cpu/boost",
            crate::turbo::set_boost(Path::new(SYSFS), boost).map(|()| {
                format!("CPU boost {}", if boost { "enabled" } else { "disabled" })
            }).map_err(|error| error.to_string()),
        );
    }
    if request.boost.is_none() && !global_boost_requests.is_empty() {
        let all_policies: Vec<String> = linux::entries(sys(CPU_FREQ_DIR))
            .into_iter()
            .filter(|path| path.is_dir())
            .filter_map(|path| {
                let name = linux::name(&path);
                (valid_sysfs_id(name) && name.starts_with("policy")).then(|| name.to_owned())
            })
            .collect();
        match global_boost_scope(&global_boost_requests, &all_policies) {
            Ok(boost) => report.record(
                "cpu/boost",
                crate::turbo::set_boost(Path::new(SYSFS), boost).map(|()| {
                    format!("CPU boost {}", if boost { "enabled" } else { "disabled" })
                }).map_err(|error| error.to_string()),
            ),
            Err(error) => {
                for (id, _) in &global_boost_requests {
                    report.record(&format!("cpu/{id}/boost"), Err(error.clone()));
                }
            }
        }
    }
    for (node, mode) in [
        ("status", request.amd_status.as_deref()),
        ("dynamic_epp", request.dynamic_epp.as_deref()),
    ] {
        if let Some(mode) = mode.filter(|value| !value.is_empty()) {
            let path = sys(&format!("{AMD_PSTATE_DIR}/{node}"));
            // AMD-only knobs are sent by older/cross-platform clients too;
            // ignore them on Intel or kernels without amd_pstate instead of
            // failing the whole CPU apply.
            if !path.exists() {
                continue;
            }
            report.record(
                &format!("amd_pstate/{node}"),
                write_node(&path, mode),
            );
        }
    }
}

// ---------------------------------------------------------------------------
// Laptop GPU power cap.
//
// Mobile GPUs refuse `nvidia-smi -pl` ("not supported in current scope"), so a
// detached root governor regulates the SM clock lock against the measured board
// power draw until the GPU sits at the watt target picked in the UI slider.
// ---------------------------------------------------------------------------

/// Lowest safe SM clock for the governor's lock window.
const GPU_CLOCK_FLOOR_MHZ: u64 = 210;
/// Sampling period of the governor loop.
const GPU_POWER_TICK: Duration = Duration::from_millis(500);
/// Only re-apply the clock lock when the cap moves this much.
const GPU_CLOCK_DEADBAND_MHZ: u64 = 20;

fn runtime_uid() -> u32 {
    std::env::var("PKEXEC_UID")
        .ok()
        .and_then(|value| value.parse::<u32>().ok())
        .unwrap_or_else(|| unsafe { libc::geteuid() })
}

fn runtime_gid(uid: u32) -> u32 {
    if uid == 0 {
        return 0;
    }
    let mut pwd = std::mem::MaybeUninit::<libc::passwd>::uninit();
    let mut buf = vec![0u8; 1024];
    let mut result: *mut libc::passwd = std::ptr::null_mut();
    let rc = unsafe {
        libc::getpwuid_r(
            uid,
            pwd.as_mut_ptr(),
            buf.as_mut_ptr().cast::<libc::c_char>(),
            buf.len(),
            &mut result,
        )
    };
    if rc == 0 && !result.is_null() {
        unsafe { (*result).pw_gid }
    } else {
        uid
    }
}

fn chown_fd_to_runtime_user(fd: libc::c_int) {
    if unsafe { libc::geteuid() } != 0 {
        return;
    }
    let uid = runtime_uid();
    if uid == 0 {
        return;
    }
    let gid = runtime_gid(uid);
    unsafe {
        libc::fchown(fd, uid, gid);
    }
}

fn chown_runtime_dir(dir: &Path) {
    if unsafe { libc::geteuid() } != 0 {
        return;
    }
    let uid = runtime_uid();
    if uid == 0 {
        return;
    }
    let Ok(cpath) = std::ffi::CString::new(dir.as_os_str().to_string_lossy().as_bytes()) else {
        return;
    };
    let gid = runtime_gid(uid);
    unsafe {
        libc::lchown(cpath.as_ptr(), uid, gid);
    }
}

fn runtime_state_dir() -> PathBuf {
    // pkexec scrubs XDG_RUNTIME_DIR; the helper must land in the caller's runtime dir.
    if std::env::var_os("PKEXEC_UID").is_none() {
        if let Some(dir) = std::env::var_os("XDG_RUNTIME_DIR")
            .map(PathBuf::from)
            .filter(|dir| dir.is_dir())
        {
            return dir.join("revo-ctrl");
        }
    }
    let uid = runtime_uid();
    let run_user = PathBuf::from(format!("/run/user/{uid}"));
    if run_user.is_dir() {
        return run_user.join("revo-ctrl");
    }
    if unsafe { libc::geteuid() } == 0 {
        return PathBuf::from(format!("/run/revo-ctrl/runtime-{uid}"));
    }
    linux::config_home().join("revo-ctrl").join("runtime")
}

/// Create the runtime state dir as the invoking user so the governor and the
/// daemon can both reach the control files.
pub fn ensure_runtime_dir() {
    let dir = runtime_state_dir();
    match fs::symlink_metadata(&dir) {
        Ok(meta) if meta.file_type().is_symlink() => return,
        Ok(_) => {}
        Err(_) => {
            let _ = fs::create_dir_all(&dir);
        }
    }
    let _ = fs::set_permissions(&dir, fs::Permissions::from_mode(0o700));
    chown_runtime_dir(&dir);
}

fn gpu_power_target_path() -> PathBuf {
    runtime_state_dir().join("gpu-power.target")
}

fn gpu_power_lock_path() -> PathBuf {
    runtime_state_dir().join("gpu-power.lock")
}

fn gpu_clock_target_path() -> PathBuf {
    runtime_state_dir().join("gpu-clock.target")
}

fn gpu_mem_clock_target_path() -> PathBuf {
    runtime_state_dir().join("gpu-mem-clock.target")
}

/// Daemon control socket, resolved next to the runtime state dir.
fn daemon_socket_path() -> PathBuf {
    if std::env::var_os("PKEXEC_UID").is_none() {
        if let Some(dir) = std::env::var_os("XDG_RUNTIME_DIR")
            .map(PathBuf::from)
            .filter(|dir| dir.is_dir())
        {
            return dir.join("revo-ctrl.sock");
        }
    }
    let uid = runtime_uid();
    let run_user = PathBuf::from(format!("/run/user/{uid}"));
    if run_user.is_dir() {
        return run_user.join("revo-ctrl.sock");
    }
    if unsafe { libc::geteuid() } == 0 {
        return PathBuf::from("/run/revo-ctrl/revo-ctrl.sock");
    }
    linux::config_home().join("revo-ctrl").join("revo-ctrl.sock")
}

fn open_owned_no_follow(path: &Path, create: bool) -> io::Result<File> {
    let mut opts = OpenOptions::new();
    opts.read(true).write(create).create(create).truncate(false).custom_flags(libc::O_NOFOLLOW);
    if create {
        opts.mode(0o600);
    }
    let file = opts.open(path)?;
    let meta = file.metadata()?;
    let expected_uid = runtime_uid();
    if !meta.is_file() || (meta.uid() != expected_uid && meta.uid() != 0) {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            "Unsafe runtime file ownership or type",
        ));
    }
    Ok(file)
}

fn write_runtime_file(path: &Path, contents: &str) -> Result<(), String> {
    ensure_runtime_dir();
    let mut file = open_owned_no_follow(path, true)
        .map_err(|error| format!("{}: {error}", path.display()))?;
    chown_fd_to_runtime_user(file.as_raw_fd());
    use std::io::{Seek, Write};
    file.set_len(0)
        .and_then(|()| file.seek(io::SeekFrom::Start(0)))
        .and_then(|_| file.write_all(contents.as_bytes()))
        .map_err(|error| format!("{}: {error}", path.display()))
}

fn read_clock_target(path: &Path) -> Option<ClockPair> {
    let file = open_owned_no_follow(path, false).ok()?;
    let mut buf = String::new();
    file.take(128).read_to_string(&mut buf).ok()?;
    let (low, high) = buf.trim().split_once(',')?;
    let a = low.trim().parse::<u64>().ok()?;
    let b = high.trim().parse::<u64>().ok()?;
    Some(ClockPair {
        min: a.min(b),
        max: a.max(b),
    })
}

pub fn gpu_clock_target() -> Option<ClockPair> {
    read_clock_target(&gpu_clock_target_path())
}

pub fn gpu_mem_clock_target() -> Option<ClockPair> {
    read_clock_target(&gpu_mem_clock_target_path())
}

/// Last accepted target, including Dynamic Boost at maximum with no governor.
pub fn gpu_power_target() -> Option<f64> {
    let file = open_owned_no_follow(&gpu_power_target_path(), false).ok()?;
    let mut buf = String::new();
    file.take(128).read_to_string(&mut buf).ok()?;
    buf.trim()
        .parse::<f64>()
        .ok()
        .filter(|watts| watts.is_finite() && *watts > 0.0)
}

/// Ask the governor to hand the GPU back (it resets the clocks and exits).
pub fn gpu_power_release() {
    let _ = fs::remove_file(gpu_power_target_path());
}

fn power_governor_index(pid: i32) -> Option<String> {
    if pid <= 1 || pid == std::process::id() as i32 {
        return None;
    }
    let args = linux::process_args(pid as u32)?;
    if args.first().map(|arg| arg.as_slice()) != Some(&b"--gpu-power-governor"[..]) {
        return None;
    }
    let index = std::str::from_utf8(args.get(1)?).ok()?.parse::<u32>().ok()?;
    Some(index.to_string())
}

/// Stop the running governor while keeping its target available for rollback.
fn stop_power_governor() -> Result<Option<String>, String> {
    let lock_path = gpu_power_lock_path();
    let file = match open_owned_no_follow(&lock_path, false) {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(format!("Power governor lock: {error}")),
    };
    if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } == 0 {
        unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_UN) };
        return Ok(None);
    }
    let mut pid_buf = String::new();
    (&file).take(32).read_to_string(&mut pid_buf).map_err(|error| format!("Power governor PID: {error}"))?;
    let pid: i32 = pid_buf.trim().parse().map_err(|_| "Invalid power governor PID")?;
    let index = power_governor_index(pid).ok_or("Could not identify the running power governor")?;
    if unsafe { libc::kill(pid, libc::SIGTERM) } != 0 {
        return Err(format!("Stop power governor: {}", io::Error::last_os_error()));
    }
    let start = Instant::now();
    while start.elapsed() < Duration::from_millis(1500) {
        if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } == 0 {
            unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_UN) };
            return Ok(Some(index));
        }
        thread::sleep(Duration::from_millis(25));
    }
    Err("Power governor did not release its lock".into())
}

fn store_gpu_power_target(target: Option<f64>) -> Result<(), String> {
    let path = gpu_power_target_path();
    let result = match target {
        Some(watts) => linux::write_atomic(&path, |file| {
            chown_fd_to_runtime_user(file.as_raw_fd());
            writeln!(file, "{watts:.1}")
        }),
        None => match fs::remove_file(&path) {
            Err(err) if err.kind() == io::ErrorKind::NotFound => Ok(()),
            result => result,
        },
    };
    result.map_err(|err| format!("{}: {err}", path.display()))
}

struct GpuPowerProfile {
    min_w: f64,
    max_w: f64,
    default_w: Option<f64>,
    enforced_w: f64,
}

fn parse_gpu_power_profile(output: &str, fields: &str) -> Option<GpuPowerProfile> {
    let fields: Vec<&str> = fields.split(',').collect();
    let cells: Vec<&str> = output.trim().split(',').map(str::trim).collect();
    if cells.len() < fields.len() {
        return None;
    }
    let get = |name: &str| -> Option<&str> {
        fields.iter().position(|field| *field == name).and_then(|index| cells.get(index)).copied()
    };
    let parse = |name: &str| {
        get(name)
            .and_then(|value| value.parse::<f64>().ok())
            .filter(|value| value.is_finite() && *value > 0.0)
    };
    let min_w = parse("power.min_limit")?;
    let max_w = parse("power.max_limit").filter(|value| *value > min_w)?;
    let limit = parse("power.limit");
    // Never invent an enforced ceiling from a default. This probe is only
    // accepted when the driver actually reports one (via enforced.* or limit);
    // otherwise try_gpu_power_profile continues with simpler column sets.
    // An undersized adapter can enforce far below `power.min_limit`; keep that
    // value instead of falling through to a higher configured `power.limit`.
    let enforced_w = parse("enforced.power.limit").or(limit)?;
    // A configured limit cannot establish the firmware baseline for EC writes.
    let default_w = parse("power.default_limit")
        .map(|value| value.clamp(min_w, max_w));
    Some(GpuPowerProfile {
        min_w,
        max_w,
        default_w,
        enforced_w,
    })
}

fn try_gpu_power_profile(index: &str) -> Result<GpuPowerProfile, String> {
    // Newer drivers expose enforced/default power fields; older RTX 30 era
    // drivers only expose min/max/limit. Probe from richest to simplest.
    const PROBES: [&str; 3] = [
        "power.min_limit,power.max_limit,power.default_limit,enforced.power.limit",
        "power.min_limit,power.max_limit,power.default_limit,power.limit",
        "power.min_limit,power.max_limit,power.limit",
    ];
    let mut last_error = String::from("nvidia-smi GPU power query failed");
    for fields in PROBES {
        let query = format!("--query-gpu={fields}");
        match nvidia(&["-i", index, &query, "--format=csv,noheader,nounits"]) {
            Ok(output) => {
                if let Some(profile) = parse_gpu_power_profile(&output, fields) {
                    return Ok(profile);
                }
                last_error = format!("Unexpected GPU power profile from nvidia-smi: {output}");
            }
            Err(error) => last_error = error,
        }
    }
    Err(last_error)
}

fn gpu_power_limits(index: &str) -> Result<(f64, f64), String> {
    try_gpu_power_profile(index).map(|profile| (profile.min_w, profile.max_w))
}

const ACPI_CALL_PATH: &str = "/proc/acpi/call";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct UniwillPowerPlan {
    ctgp_w: u8,
    db_w: u8,
    enable_db: bool,
    expected_enforced_w: u16,
}

fn plan_uniwill_ctgp_db(
    target_w: f64,
    base_w: f64,
    enforced_w: f64,
    max_ctgp_w: u8,
    max_db_w: u8,
) -> UniwillPowerPlan {
    let ctgp_cap_w = base_w + f64::from(max_ctgp_w);
    let hw_max_w = ctgp_cap_w + f64::from(max_db_w);
    let clamped = target_w.clamp(1.0, hw_max_w);
    if clamped <= base_w + 0.5 {
        // Snapping PWBT to +1 W forces NVIDIA NVPCF/RM down from 150/175 W in <1s; governor holds <= base_w.
        let ctgp_w = if enforced_w > base_w + 1.5 { 1 } else { 0 };
        UniwillPowerPlan {
            ctgp_w,
            db_w: 0,
            enable_db: false,
            expected_enforced_w: (base_w + f64::from(ctgp_w)).round() as u16,
        }
    } else if clamped <= ctgp_cap_w + 0.5 || max_db_w == 0 {
        let ctgp_w = ((clamped - base_w).round() as i64).clamp(1, i64::from(max_ctgp_w)) as u8;
        UniwillPowerPlan {
            ctgp_w,
            db_w: 0,
            enable_db: false,
            expected_enforced_w: (base_w + f64::from(ctgp_w)).round() as u16,
        }
    } else {
        // Any target above pure cTGP ceiling enables full Dynamic Boost (e.g. 175 W);
        // values below full max (e.g. 160 W) are held cleanly by the clock governor.
        UniwillPowerPlan {
            ctgp_w: max_ctgp_w,
            db_w: max_db_w,
            enable_db: true,
            expected_enforced_w: hw_max_w.round() as u16,
        }
    }
}

/// Boards on which the INOU/NPCF EC register protocol has been verified.
/// Brand/vendor strings and a loaded acpi_call module only prove that ACPI
/// methods exist, not that the EC addresses mean the same thing.
const UNIWILL_EC_WRITE_BOARDS: &[&str] = &["CANGLONG Series-X6xR55xY"];

fn is_verified_uniwill_board() -> bool {
    linux::text(Path::new("/sys/class/dmi/id/board_name")).is_some_and(|name| {
        UNIWILL_EC_WRITE_BOARDS.iter().any(|board| name.trim().eq_ignore_ascii_case(board))
    })
}

fn acpi_call_raw(expr: &str) -> Result<String, String> {
    if !Path::new(ACPI_CALL_PATH).exists() {
        let modprobe = linux::find_bin("modprobe", &["/usr/sbin", "/sbin", "/usr/bin", "/bin"], false)
            .ok_or_else(|| "modprobe not found for acpi_call".to_owned())?;
        let status = Command::new(modprobe)
            .arg("acpi_call")
            .status()
            .map_err(|error| format!("modprobe acpi_call failed: {error}"))?;
        if !status.success() || !Path::new(ACPI_CALL_PATH).exists() {
            return Err("acpi_call module unavailable".to_owned());
        }
    }
    let mut file = OpenOptions::new()
        .write(true)
        .open(ACPI_CALL_PATH)
        .map_err(|error| format!("{ACPI_CALL_PATH}: {error}"))?;
    file.write_all(expr.as_bytes())
        .map_err(|error| format!("{ACPI_CALL_PATH}: {error}"))?;
    file.flush().ok();
    drop(file);
    let raw = fs::read(ACPI_CALL_PATH).map_err(|error| format!("{ACPI_CALL_PATH}: {error}"))?;
    let trimmed = String::from_utf8_lossy(&raw)
        .trim_matches(|ch: char| ch == '\0' || ch.is_whitespace())
        .to_owned();
    if trimmed.starts_with("Error") || trimmed.eq_ignore_ascii_case("not called") {
        return Err(format!("ACPI call `{expr}` failed: {trimmed}"));
    }
    Ok(trimmed)
}

fn acpi_call_int(expr: &str) -> Result<u64, String> {
    let out = acpi_call_raw(expr)?;
    if let Some(hex) = out.strip_prefix("0x").or_else(|| out.strip_prefix("0X")) {
        u64::from_str_radix(hex, 16)
    } else {
        out.parse::<u64>()
    }
    .map_err(|_| format!("Unexpected ACPI integer from `{expr}`: {out}"))
}

fn resolve_uniwill_caps(
    gfid: u64,
    ctva: u64,
    dbct: u64,
    mxdb: u64,
    default_w: f64,
    max_w: f64,
) -> Result<Option<(u8, u8)>, String> {
    let (max_ctgp_w, max_db_w) = if (1..=100).contains(&ctva) && dbct == 0xff && mxdb <= 50 {
        (ctva as u8, mxdb as u8)
    } else if ctva == 0 && dbct == 0 && mxdb == 0 && gfid != 0 {
        // Cold Linux boot leaves EC 0x0744..0x0746 unpopulated until Control Center writes them.
        let headroom = (max_w - default_w).round();
        if !(1.0..=150.0).contains(&headroom) {
            return Ok(None);
        }
        let headroom_u16 = headroom as u16;
        let db = if headroom_u16 >= 25 { 25u8 } else { 0u8 };
        let ctgp = (headroom_u16 - u16::from(db)).min(100) as u8;
        (ctgp, db)
    } else {
        return Err(format!(
            "Unexpected Uniwill EC limits: GFID=0x{gfid:02x} CTVA=0x{ctva:02x} DBCT=0x{dbct:02x} MXDB=0x{mxdb:02x}"
        ));
    };
    if default_w + f64::from(max_ctgp_w) + f64::from(max_db_w) > max_w + 1.0 {
        return Err(format!(
            "Uniwill limits exceed GPU max: default={default_w} ctgp={max_ctgp_w} db={max_db_w} max={max_w}"
        ));
    }
    Ok(Some((max_ctgp_w, max_db_w)))
}

struct UniwillCapsState {
    max_ctgp_w: u8,
    max_db_w: u8,
    ctva: u64,
    dbct: u64,
    mxdb: u64,
}

fn read_uniwill_caps(profile: &GpuPowerProfile) -> Result<Option<UniwillCapsState>, String> {
    // EC headroom calculations depend on a real default limit. Keep the
    // generic NVIDIA/governor path when the driver omits it.
    let Some(default_w) = profile.default_w else {
        return Ok(None);
    };
    // Unknown boards keep the generic NVIDIA path (and software governor);
    // only a verified board may enter the fixed-register EC write path.
    if !is_verified_uniwill_board() {
        return Ok(None);
    }
    let gfid = match acpi_call_int("\\_SB.INOU.ECRR 0x07D2") {
        Ok(value) => value,
        Err(err) if err.contains("AE_NOT_FOUND") => return Ok(None),
        Err(err) => return Err(err),
    };
    let ctva = acpi_call_int("\\_SB.INOU.ECRR 0x0744")?;
    let dbct = acpi_call_int("\\_SB.INOU.ECRR 0x0745")?;
    let mxdb = acpi_call_int("\\_SB.INOU.ECRR 0x0746")?;
    let Some((max_ctgp_w, max_db_w)) =
        resolve_uniwill_caps(gfid, ctva, dbct, mxdb, default_w, profile.max_w)?
    else {
        return Ok(None);
    };
    Ok(Some(UniwillCapsState {
        max_ctgp_w,
        max_db_w,
        ctva,
        dbct,
        mxdb,
    }))
}

fn ensure_uniwill_ec_caps(caps: &UniwillCapsState) -> Result<(), String> {
    if caps.ctva == u64::from(caps.max_ctgp_w)
        && caps.dbct == 0xff
        && caps.mxdb == u64::from(caps.max_db_w)
    {
        return Ok(());
    }
    acpi_call_raw(&format!("\\_SB.INOU.ECRW 0x0744 0x{:02x}", caps.max_ctgp_w))?;
    acpi_call_raw("\\_SB.INOU.ECRW 0x0745 0xff")?;
    acpi_call_raw(&format!("\\_SB.INOU.ECRW 0x0746 0x{:02x}", caps.max_db_w))?;
    let rb_ctva = acpi_call_int("\\_SB.INOU.ECRR 0x0744")?;
    let rb_dbct = acpi_call_int("\\_SB.INOU.ECRR 0x0745")?;
    let rb_mxdb = acpi_call_int("\\_SB.INOU.ECRR 0x0746")?;
    if rb_ctva != u64::from(caps.max_ctgp_w)
        || rb_dbct != 0xff
        || rb_mxdb != u64::from(caps.max_db_w)
    {
        return Err(format!(
            "Uniwill EC rejected GPU cap init: wrote 0x{:02x}/0xff/0x{:02x}, read 0x{rb_ctva:02x}/0x{rb_dbct:02x}/0x{rb_mxdb:02x}",
            caps.max_ctgp_w, caps.max_db_w
        ));
    }
    Ok(())
}

fn try_unlock_uniwill_gpu_power(index: &str, target_w: f64, profile: &GpuPowerProfile) -> Result<Option<GpuPowerLimit>, String> {
    let Some(default_w) = profile.default_w else {
        return Ok(None);
    };
    let Some(caps) = read_uniwill_caps(profile)? else {
        return Ok(None);
    };
    let cur_acbt = acpi_call_int("\\_SB.NPCF.ACBT")?;
    let cur_dbac = acpi_call_int("\\_SB.NPCF.DBAC")?;
    let cur_0743 = acpi_call_int("\\_SB.INOU.ECRR 0x0743")?;

    let plan = plan_uniwill_ctgp_db(
        target_w,
        default_w,
        profile.enforced_w,
        caps.max_ctgp_w,
        caps.max_db_w,
    );
    if plan.enable_db && target_w > f64::from(plan.expected_enforced_w) {
        return Err(format!("Requested {target_w} W exceeds firmware budget {} W", plan.expected_enforced_w));
    }
    let wanted_acbt = u64::from(plan.ctgp_w) * 8;
    ensure_uniwill_ec_caps(&caps)?;
    if plan.enable_db {
        acpi_call_raw(&format!("\\_SB.INOU.PWBT 0x{wanted_acbt:x}"))?;
        acpi_call_raw("\\_SB.INOU.ECRW 0x0743 0x07")?;
        acpi_call_raw(&format!("\\_SB.INOU.ECRW 0x07D5 0x{:02x}", plan.db_w))?;
        acpi_call_raw(&format!("\\_SB.INOU.PWDB 0x{:x}", u64::from(plan.db_w) * 8))?;
        acpi_call_raw("\\_SB.PCI0.SBRG.EC0._Q84")?;
        // The NPCF/EC readback contract is specific to this board.
        if is_verified_uniwill_board() {
            let gpu = index.parse::<u32>().map_err(|e| e.to_string())?;
            return boost::confirm(gpu, target_w, plan).map(Some);
        }
    } else {
        if cur_dbac == 0 || cur_0743 != 0x02 || profile.enforced_w > default_w + f64::from(caps.max_ctgp_w) + 0.5 {
            acpi_call_raw("\\_SB.INOU.ECRW 0x0743 0x02")?;
            acpi_call_raw("\\_SB.INOU.ECRW 0x07D5 0x00")?;
            acpi_call_raw("\\_SB.INOU.PWDB 0x28")?;
            acpi_call_raw("\\_SB.INOU.PWDB 0x0")?;
            acpi_call_raw("\\_SB.INOU.ECRW 0x07C4 0x20")?;
        }
        // Only call PWBT (not ECRW 0x0788 CTWA) so EC does not re-sync 0x0788 back to CTVA (55 W) 1s later.
        if plan.ctgp_w > 0 || cur_acbt != wanted_acbt {
            acpi_call_raw(&format!("\\_SB.INOU.PWBT 0x{wanted_acbt:x}"))?;
        }
    }

    let expected = f64::from(plan.expected_enforced_w);
    let mut latest = try_gpu_power_profile(index);
    for attempt in 0..20 {
        if latest.as_ref().is_ok_and(|p| {
            (p.enforced_w - expected).abs() <= 0.5 || (plan.enable_db && p.enforced_w >= expected - 0.5)
        }) {
            break;
        }
        if attempt == 5 && !plan.enable_db {
            let _ = acpi_call_raw(&format!("\\_SB.INOU.PWBT 0x{wanted_acbt:x}"));
        }
        thread::sleep(Duration::from_millis(100));
        latest = try_gpu_power_profile(index);
    }
    fixed_power_limit(target_w, latest?.enforced_w).map(Some)
}

fn gpu_power_sample(index: &str) -> Option<(f64, u64, u64)> {
    let output = nvidia(&[
        "-i",
        index,
        "--query-gpu=power.draw,clocks.current.sm,clocks.max.sm",
        "--format=csv,noheader,nounits",
    ])
    .ok()?;
    let mut cells = output.split(',').map(str::trim);
    let power = cells.next()?.parse::<f64>().ok()?;
    let cur_sm = cells.next()?.parse::<u64>().ok()?;
    let sm_max = cells.next()?.parse::<u64>().ok()?;
    (power.is_finite() && sm_max > GPU_CLOCK_FLOOR_MHZ).then_some((power, cur_sm, sm_max))
}

fn gpu_min_mem_clock(index: &str) -> Option<u64> {
    let output = nvidia(&[
        "-i",
        index,
        "--query-supported-clocks=mem",
        "--format=csv,noheader",
    ])
    .ok()?;
    output
        .lines()
        .filter_map(|line| line.trim().split_whitespace().next()?.parse::<u64>().ok())
        .min()
}

/// Next SM clock ceiling for the measured draw inside `[floor, ceiling]`, or
/// `None` when unlocked and no SM clamp is needed.
///
/// When power exceeds target, anchor from the lower of `current` and live
/// `cur_sm` so the first clamp pulls below the actual running clock immediately.
fn next_clock_cap(
    current: u64,
    cur_sm: u64,
    power_w: f64,
    target_w: f64,
    max_w: f64,
    sm_max: u64,
    clock_lock: Option<ClockPair>,
) -> Option<(u64, u64)> {
    let floor_u64 = clock_lock
        .map_or(GPU_CLOCK_FLOOR_MHZ, |pair| pair.min.max(GPU_CLOCK_FLOOR_MHZ))
        .min(sm_max);
    let ceil_u64 = clock_lock
        .map_or(sm_max, |pair| pair.max.min(sm_max))
        .max(floor_u64);
    let floor = floor_u64 as f64;
    let ceiling = ceil_u64 as f64;
    if target_w >= max_w - 0.5 {
        return clock_lock.map(|_| (floor_u64, ceil_u64));
    }
    let target = target_w.clamp(1.0, max_w);
    let anchor = if power_w > target && cur_sm > 0 {
        current.min(cur_sm.max(floor_u64))
    } else {
        current
    };
    let anchor = (anchor as f64).clamp(floor, ceiling);
    let ratio = if power_w > 0.0 {
        (target / power_w).sqrt()
    } else {
        1.1
    };
    let (low, high) = if ratio >= 1.0 { (1.0, 1.12) } else { (0.65, 1.0) };
    let step = ratio.clamp(low, high);
    let capped = (anchor * step).clamp(floor, ceiling);
    let next_cap = (capped.round() as u64).clamp(floor_u64, ceil_u64);
    if clock_lock.is_none()
        && power_w <= target * 0.92
        && next_cap >= sm_max.saturating_sub(GPU_CLOCK_DEADBAND_MHZ)
    {
        return None;
    }
    Some((floor_u64, next_cap))
}

fn nvidia_ok(args: &[&str]) -> bool {
    match nvidia(args) {
        Ok(output) => {
            let lowered = output.to_lowercase();
            !lowered.contains("not supported")
                && !lowered.contains("not permitted")
                && !lowered.contains("insufficient permissions")
        }
        Err(_) => false,
    }
}

/// Detached governor entry point (`revo-ctrl-hw --gpu-power-governor <index>`).
pub fn run_power_governor(index: &str) -> Result<(), String> {
    ensure_runtime_dir();
    let lock_path = gpu_power_lock_path();
    let mut lock = open_owned_no_follow(&lock_path, true)
        .map_err(|error| format!("{}: {error}", lock_path.display()))?;
    chown_fd_to_runtime_user(lock.as_raw_fd());
    if unsafe { libc::flock(lock.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } != 0 {
        // Another governor already owns the cap.
        return Ok(());
    }
    use std::io::Seek;
    // Clear any stale PID before probing. Publishing the PID is the readiness
    // signal, so it must only happen after the driver capability query succeeds.
    lock.set_len(0).map_err(|error| format!("governor: {error}"))?;
    let (_min_w, max_w) = gpu_power_limits(index)?;
    let min_mem_mhz = gpu_min_mem_clock(index);
    lock.rewind()
        .and_then(|_| writeln!(lock, "{}", std::process::id()))
        .map_err(|error| format!("governor: {error}"))?;
    let mut applied: Option<(u64, u64)> = None;
    let mut mem_clamped = false;
    let mut misses = 0u32;
    let mut ticks = 0u32;
    let mut orphaned = 0u32;
    let mut rejected = 0u32;
    let mut aborted = false;
    while let Some(target) = gpu_power_target() {
        ticks += 1;
        // A crashed daemon must not leave the GPU clamped forever.
        if ticks % 20 == 0 && ticks > 20 {
            if std::os::unix::net::UnixStream::connect(daemon_socket_path()).is_err() {
                orphaned += 1;
                if orphaned >= 3 {
                    aborted = true;
                    break;
                }
            } else {
                orphaned = 0;
            }
        }
        if matches!(
            crate::telemetry::nvidia_runtime_status(),
            crate::telemetry::GpuRuntime::Suspended
        ) {
            // Do not wake a suspended dGPU or delete the user's power cap while idle.
            applied = None;
            mem_clamped = false;
            misses = 0;
            thread::sleep(GPU_POWER_TICK);
            continue;
        }
        let Some((power, cur_sm, sm_max)) = gpu_power_sample(index) else {
            misses += 1;
            if misses > 60 {
                aborted = true;
                break;
            }
            thread::sleep(GPU_POWER_TICK);
            continue;
        };
        misses = 0;
        // `min_w` is the minimum driver-settable power limit, not the minimum
        // draw the clock governor can hold; never raise a low target to it.
        let target = target.clamp(1.0, max_w.max(1.0));
        let clock_lock = gpu_clock_target();
        let mem_lock = gpu_mem_clock_target();
        let current = applied.map_or(sm_max, |(_, ceiling)| ceiling);
        match next_clock_cap(current, cur_sm, power, target, max_w, sm_max, clock_lock) {
            Some((floor, cap)) => {
                let stale = applied.is_none_or(|(last_floor, last_cap)| {
                    last_floor != floor || last_cap.abs_diff(cap) >= GPU_CLOCK_DEADBAND_MHZ
                });
                if stale {
                    let window = format!("{floor},{cap}");
                    if nvidia_ok(&["-i", index, "-lgc", &window]) {
                        applied = Some((floor, cap));
                        rejected = 0;
                    } else {
                        rejected += 1;
                        if rejected > 5 {
                            aborted = true;
                            break;
                        }
                    }
                }
            }
            None => {
                if applied.take().is_some() {
                    let _ = nvidia(&["-i", index, "-rgc"]);
                }
            }
        }
        // If SM is already at floor and draw still exceeds target, drop mem clock when unlocked.
        if mem_lock.is_some() {
            mem_clamped = false;
        } else if clock_lock.is_none()
            && power > target * 1.05
            && applied.is_some_and(|(floor, cap)| cap <= floor + GPU_CLOCK_DEADBAND_MHZ)
        {
            if !mem_clamped {
                if let Some(low_mem) = min_mem_mhz {
                    let window = format!("{low_mem},{low_mem}");
                    if nvidia_ok(&["-i", index, "-lmc", &window]) {
                        mem_clamped = true;
                    }
                }
            }
        } else if mem_clamped && power <= target * 0.95 {
            let _ = nvidia(&["-i", index, "-rmc"]);
            mem_clamped = false;
        }
        thread::sleep(GPU_POWER_TICK);
    }
    if applied.is_some() {
        restore_gpu_clock_window(index);
    }
    if mem_clamped {
        restore_gpu_mem_clock_window(index);
    }
    if aborted && gpu_power_target().is_some() {
        // Exiting without a release (daemon gone, GPU gone, -lgc refused): drop stale cap.
        gpu_power_release();
    }
    Ok(())
}

fn spawn_power_governor(index: &str) -> Result<(), String> {
    let mut command = linux::self_command().map_err(|error| format!("governor: {error}"))?;
    command
        .args(["--gpu-power-governor", index])
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null());
    let mut child = unsafe {
        use std::os::unix::process::CommandExt;
        command.pre_exec(|| {
            libc::setsid();
            Ok(())
        });
        command
            .spawn()
            .map_err(|error| format!("governor: {error}"))?
    };
    let pid = child.id();
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        if let Some(status) = child.try_wait().map_err(|error| format!("governor: {error}"))? {
            return Err(format!("Power governor exited during startup ({status})"));
        }
        if open_owned_no_follow(&gpu_power_lock_path(), false)
            .ok()
            .and_then(|file| {
                let mut text = String::new();
                file.take(32).read_to_string(&mut text).ok()?;
                text.trim().parse::<u32>().ok()
            }) == Some(pid)
        {
            // The PID is written only after capability probing; re-check that
            // the child did not immediately fail after publishing it.
            if let Some(status) = child.try_wait().map_err(|error| format!("governor: {error}"))? {
                return Err(format!("Power governor exited during startup ({status})"));
            }
            return Ok(());
        }
        thread::sleep(Duration::from_millis(20));
    }
    let _ = child.kill();
    let _ = child.wait();
    Err("Power governor did not become ready".into())
}

fn nvidia_setting(index: &str, arguments: &[&str]) -> Result<String, String> {
    let mut full = vec!["-i", index];
    full.extend_from_slice(arguments);
    let output = nvidia(&full)?;
    let lowered = output.to_lowercase();
    if ["not supported", "not permitted", "insufficient permissions", "invalid ", "unable to "]
        .iter().any(|needle| lowered.contains(needle))
    {
        return Err(output.trim().to_owned());
    }
    Ok(output)
}

fn reset_clock_target(
    path: &Path,
    reset: impl FnOnce() -> Result<String, String>,
) -> Result<String, String> {
    // The software governor needs the previous window if the driver refuses.
    let output = reset()?;
    match fs::remove_file(path) {
        Ok(()) => Ok(output),
        Err(error) if error.kind() == io::ErrorKind::NotFound => Ok(output),
        Err(error) => Err(format!("Could not clear {}: {error}", path.display())),
    }
}

fn restore_gpu_clock_window(index: &str) {
    if let Some(pair) = gpu_clock_target() {
        let _ = nvidia(&["-i", index, "-lgc", &format!("{},{}", pair.min, pair.max)]);
    } else {
        let _ = nvidia(&["-i", index, "-rgc"]);
    }
}

fn restore_gpu_mem_clock_window(index: &str) {
    if let Some(pair) = gpu_mem_clock_target() {
        let _ = nvidia(&["-i", index, "-lmc", &format!("{},{}", pair.min, pair.max)]);
    } else {
        let _ = nvidia(&["-i", index, "-rmc"]);
    }
}

#[derive(Debug)]
struct GpuPowerLimit {
    boost: Option<BoostBudget>,
    target: Option<f64>,
    start_governor: bool,
    note: String,
}

fn configure_gpu_power(index: &str, watts: f64) -> Result<GpuPowerLimit, String> {
    let result = nvidia(&["-i", index, "-pl", &watts.to_string()]);
    let response = match &result {
        Ok(text) | Err(text) => text.to_lowercase(),
    };
    if !response.contains("not supported") && !response.contains("not permitted") {
        return result.map(|note| GpuPowerLimit { boost: None, target: None, start_governor: false, note });
    }

    let profile = try_gpu_power_profile(index)?;
    let min = profile.min_w.max(1.0);
    if !(min..=profile.max_w).contains(&watts) {
        return Err(format!("GPU target {watts} W outside supported range {min}–{} W", profile.max_w));
    }
    match try_unlock_uniwill_gpu_power(index, watts, &profile)? {
        Some(limit) => Ok(limit),
        None => fixed_power_limit(watts, profile.enforced_w),
    }
}

fn fixed_power_limit(target: f64, enforced: f64) -> Result<GpuPowerLimit, String> {
    if target > enforced + 0.5 {
        return Err(format!("Firmware power ceiling stayed at {enforced:.0} W (target {target:.0} W)"));
    }
    let start_governor = target < enforced - 0.5;
    let note = if start_governor {
        format!("Firmware ceiling {enforced:.0} W; regulating clocks to hold {target:.0} W")
    } else {
        format!("Firmware ceiling {enforced:.0} W (target {target:.0} W; governor idle)")
    };
    Ok(GpuPowerLimit { boost: None, target: Some(target), start_governor, note })
}

fn finish_gpu_power_change(
    candidate: Result<GpuPowerLimit, String>,
    previous: Option<f64>,
    previous_governor: Option<&str>,
    mut store: impl FnMut(Option<f64>) -> Result<(), String>,
    index: &str,
    mut start: impl FnMut(&str) -> Result<(), String>,
) -> Result<GpuPowerLimit, String> {
    let target_may_have_changed = candidate.is_ok();
    let result = candidate.and_then(|limit| {
        store(limit.target)?;
        if limit.start_governor {
            start(index)?;
        }
        Ok(limit)
    });
    let Err(error) = result else { return result };
    let restored = (|| {
        if target_may_have_changed {
            store(previous)?;
        }
        if let Some(old_index) = previous_governor {
            previous.ok_or_else(|| "Previous governor target is missing".to_owned())?;
            start(old_index)?;
        }
        Ok::<_, String>(())
    })();
    match restored {
        Ok(()) if previous_governor.is_some() => Err(format!("{error}. Previous software power limit restored")),
        Ok(()) => Err(error),
        Err(restore_error) => {
            let cleanup = store(None).err();
            let mut error = format!("{error}. Could not restore previous power limit: {restore_error}");
            if let Some(cleanup) = cleanup {
                error.push_str(&format!(". Could not clear stale power target: {cleanup}"));
            }
            Err(error)
        }
    }
}

#[cfg(test)]
mod power_change_tests {
    use super::*;
    use std::cell::{Cell, RefCell};

    #[test]
    fn rejected_power_update_restarts_previous_gpu_with_previous_target() {
        let started = RefCell::new(Vec::new());
        let target = Cell::new(Some(60.0));
        let error = finish_gpu_power_change(
            Err("Driver rejected request".into()), target.get(), Some("1"),
            |watts| { target.set(watts); Ok(()) }, "0",
            |index| { started.borrow_mut().push((index.to_owned(), target.get())); Ok(()) },
        ).unwrap_err();
        assert!(error.contains("Previous software power limit restored"));
        assert_eq!(*started.borrow(), vec![("1".into(), Some(60.0))]);
    }

    #[test]
    fn failed_new_governor_restores_previous_target_before_restart() {
        let started = RefCell::new(Vec::new());
        let target = Cell::new(Some(60.0));
        let error = finish_gpu_power_change(
            Ok(GpuPowerLimit { boost: None, target: Some(50.0), start_governor: true, note: String::new() }),
            target.get(), Some("1"), |watts| { target.set(watts); Ok(()) }, "0",
            |index| {
                started.borrow_mut().push((index.to_owned(), target.get()));
                if index == "0" { Err("Could not start".into()) } else { Ok(()) }
            },
        ).unwrap_err();
        assert!(error.contains("Previous software power limit restored"));
        assert_eq!(*started.borrow(), vec![("0".into(), Some(50.0)), ("1".into(), Some(60.0))]);
    }
}

mod power_source;

fn power_source_error(target: f64, profile: &GpuPowerProfile, source: Option<u32>) -> Option<String> {
    if target <= profile.enforced_w + 0.5
        || profile.default_w.is_some_and(|default_w| profile.enforced_w >= default_w)
    {
        return None;
    }
    let reason = match source {
        Some(2) => "NVIDIA reports an undersized adapter",
        Some(1) => "NVIDIA reports battery power",
        _ => return None,
    };
    Some(format!(
        "{reason}. GPU cap {:.1} W, requested {target:.1} W. Reconnect a full-rated AC adapter and retry.",
        profile.enforced_w
    ))
}

fn apply_gpu(request: &GpuRequest, report: &mut Report) {
    let index_str = request.index.unwrap_or(0).to_string();
    let clock_managed =
        request.lock_gpu_clocks.is_some() || request.reset_gpu_clocks == Some(true);
    let mem_managed =
        request.lock_memory_clocks.is_some() || request.reset_memory_clocks == Some(true);
    // Reject an externally limited increase before disturbing the governor
    // or writing EC settings. Independent clock/persistence changes still apply.
    let power_request = request.power_limit_w.filter(|&watts| {
        // NVML power-source semantics are vendor/brand independent: refuse a
        // boost above the driver's enforced ceiling on battery or undersized
        // adapters before touching clocks or EC firmware.
        if let Ok(profile) = try_gpu_power_profile(&index_str) {
            if let Some(error) = power_source_error(
                watts, &profile, power_source::read(request.index.unwrap_or(0)),
            ) {
                report.record("gpu/power-limit", Err(error));
                return false;
            }
        }
        true
    });
    let manages_limit = clock_managed || mem_managed || power_request.is_some();
    let _lock = if manages_limit {
        ensure_runtime_dir();
        let path = runtime_state_dir().join("gpu-apply.lock");
        match open_owned_no_follow(&path, true) {
            Ok(file) if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) } == 0 => {
                chown_fd_to_runtime_user(file.as_raw_fd());
                Some(file)
            }
            Ok(_) => {
                report.record("gpu/power-limit", Err("Another GPU tuning update is in progress".into()));
                return;
            }
            Err(error) => {
                report.record("gpu/power-limit", Err(format!("GPU tuning lock: {error}")));
                return;
            }
        }
    } else {
        None
    };
    let previous_target = manages_limit.then(gpu_power_target).flatten();
    let previous_governor = if manages_limit {
        match stop_power_governor() {
            Ok(previous_governor) => previous_governor,
            Err(error) => {
                report.record("gpu/power-limit", Err(error));
                return;
            }
        }
    } else {
        None
    };

    if let Some(enabled) = request.persistence {
        report.record("gpu/persistence", nvidia_setting(&index_str, &["-pm", if enabled { "1" } else { "0" }]));
    }

    let mut touched_clocks = false;
    let mut touched_mem = false;
    if request.reset_gpu_clocks == Some(true) && request.lock_gpu_clocks.is_none() {
        let result = reset_clock_target(&gpu_clock_target_path(), || nvidia_setting(&index_str, &["-rgc"]));
        touched_clocks = result.is_ok();
        report.record("gpu/reset-gpu-clocks", result);
    }
    if request.reset_memory_clocks == Some(true) && request.lock_memory_clocks.is_none() {
        let result = reset_clock_target(&gpu_mem_clock_target_path(), || nvidia_setting(&index_str, &["-rmc"]));
        touched_mem = result.is_ok();
        report.record("gpu/reset-memory-clocks", result);
    }
    let mut apply_lock = |label: &str, flag: &str, pair: ClockPair, target_path: PathBuf| -> bool {
        let norm = pair.normalized();
        let window = format!("{},{}", norm.min, norm.max);
        let result = nvidia_setting(&index_str, &[flag, &window]).and_then(|output| {
            write_runtime_file(&target_path, &window)?;
            Ok(output)
        });
        let applied = result.is_ok();
        report.record(label, result);
        applied
    };
    if let Some(pair) = request.lock_gpu_clocks {
        touched_clocks |= apply_lock("gpu/lock-gpu-clocks", "-lgc", pair, gpu_clock_target_path());
    }
    if let Some(pair) = request.lock_memory_clocks {
        touched_mem |= apply_lock(
            "gpu/lock-memory-clocks",
            "-lmc",
            pair,
            gpu_mem_clock_target_path(),
        );
    }

    if let Some(index) = &previous_governor {
        if !touched_clocks || index != &index_str {
            restore_gpu_clock_window(index);
        }
        if !touched_mem || index != &index_str {
            restore_gpu_mem_clock_window(index);
        }
    }
    if let Some(watts) = power_request {
        let candidate = configure_gpu_power(&index_str, watts);
        let result = finish_gpu_power_change(
            candidate, previous_target, previous_governor.as_deref(),
            store_gpu_power_target, &index_str, spawn_power_governor,
        );
        if let Ok(limit) = &result {
            report.gpu_boost = limit.boost;
        }
        report.record("gpu/power-limit", result.map(|limit| limit.note));
    } else if let Some(index) = previous_governor {
        if let Err(error) = spawn_power_governor(&index) {
            let cleanup = store_gpu_power_target(None).err();
            let error = match cleanup {
                Some(cleanup) => format!("{error}. Could not clear stale power target: {cleanup}"),
                None => error,
            };
            report.record("gpu/power-limit", Err(error));
        }
    }
}

const MP1_STAPM_LIMIT: u32 = 0x4F;
const MP1_FAST_LIMIT: u32 = 0x3E;
const MP1_SLOW_LIMIT: u32 = 0x5F;
const MP1_SLOW_TIME: u32 = 0x60;
const MP1_STAPM_TIME: u32 = 0x4E;
const MP1_TCTL_TEMP: u32 = 0x3F;

fn cpu_family_model() -> Option<(u32, u32)> {
    let text = linux::text(Path::new("/proc/cpuinfo"))?;
    let line = text
        .lines()
        .find(|line| line.trim_start().starts_with("cpu family"))?;
    let family: u32 = line.rsplit(':').next()?.trim().parse().ok()?;
    let model_line = text
        .lines()
        .find(|line| line.trim_start().starts_with("model") && !line.starts_with("model name"))?;
    let model: u32 = model_line.rsplit(':').next()?.trim().parse().ok()?;
    Some((family, model))
}

fn is_zen5_mobile() -> bool {
    matches!(cpu_family_model(), Some((0x1A, 68 | 96 | 112)))
}

fn apply_smu(request: &SmuRequest, report: &mut Report) {
    let wanted: [(&str, Option<u64>); 6] = [
        ("-a", request.stapm_limit_mw),
        ("-b", request.fast_limit_mw),
        ("-c", request.slow_limit_mw),
        ("-d", request.slow_time),
        ("-e", request.stapm_time),
        ("-f", request.tctl_temp),
    ];
    if wanted.iter().all(|(_, value)| value.is_none()) {
        return;
    }
    if wanted.iter().any(|(_, v)| v.is_some_and(|value| value > u64::from(u32::MAX))) {
        report.record("smu/ryzenadj", Err("SMU argument exceeds 32 bits".into()));
        return;
    }
    if smu_tool().is_none() && Path::new(SMU_DIR).is_dir() && is_zen5_mobile() {
        let direct: [(&str, u32, Option<u64>); 6] = [
            ("smu/stapm", MP1_STAPM_LIMIT, request.stapm_limit_mw),
            ("smu/fast", MP1_FAST_LIMIT, request.fast_limit_mw),
            ("smu/slow", MP1_SLOW_LIMIT, request.slow_limit_mw),
            ("smu/slow-time", MP1_SLOW_TIME, request.slow_time),
            ("smu/stapm-time", MP1_STAPM_TIME, request.stapm_time),
            ("smu/tctl", MP1_TCTL_TEMP, request.tctl_temp),
        ];
        for (label, message, value) in direct {
            let Some(value) = value else { continue };
            let outcome = smu_send(message, &[value as u32]).and_then(|result| {
                if result["ok"] == json!(true) {
                    Ok(format!("MP1 0x{message:02X} = {value}"))
                } else {
                    Err(format!(
                        "MP1 0x{message:02X} rejected (status {})",
                        result["status"]
                    ))
                }
            });
            report.record(label, outcome);
        }
        return;
    }

    let mut arguments: Vec<String> = Vec::new();
    for (flag, value) in wanted {
        if let Some(value) = value {
            arguments.push(flag.to_owned());
            arguments.push(value.to_string());
        }
    }
    if arguments.is_empty() {
        return;
    }
    let Some(program) = smu_tool() else {
        report.record(
            "smu/ryzenadj",
            Err("Neither ryzenadj nor ryzen_smu driver available".to_owned()),
        );
        return;
    };
    let flags: Vec<&str> = arguments.iter().map(String::as_str).collect();
    report.record("smu/ryzenadj", run_tool(&program, &flags));
}

fn verify_tuning_status(request: &Request, report: &mut Report) {
    if request.cpu.policies.is_empty() {
        if let Some(dir) = linux::entries(&sys(CPU_FREQ_DIR))
            .into_iter()
            .find(|p| p.is_dir() && linux::name(p).starts_with("policy"))
        {
            let result = linux::text(dir.join("scaling_governor"))
                .map(|governor| format!("Current CPU governor: {governor}"))
                .ok_or_else(|| "Could not read CPU governor".to_owned());
            report.record("cpu/verify", result);
        }
    }
    let runtime = crate::telemetry::nvidia_runtime_status();
    if request.gpu.power_limit_w.is_none()
        && runtime != crate::telemetry::GpuRuntime::Suspended
        && (request.gpu.index.is_some() || runtime != crate::telemetry::GpuRuntime::NotDetected)
    {
        let index = request.gpu.index.unwrap_or(0).to_string();
        let result = try_gpu_power_profile(&index)
            .map(|profile| format!("Current GPU power ceiling: {:.1} W", profile.enforced_w));
        report.record("gpu/verify", result);
    }
}

pub fn apply(request: &Request) -> Value {
    let mut report = Report { items: Vec::new(), gpu_boost: None };
    apply_cpu(&request.cpu, &mut report);
    powercap::apply(&sys(POWERCAP_DIR), &request.power, &mut report);
    apply_smu(&request.smu, &mut report);
    apply_gpu(&request.gpu, &mut report);
    if request.verify {
        verify_tuning_status(request, &mut report);
    }
    let failed = report
        .items
        .iter()
        .filter(|item| item["ok"] == json!(false))
        .count();
    json!({
        "gpu_boost": report.gpu_boost,
        "applied": report.items.len() - failed,
        "failed": failed,
        "results": report.items,
    })
}

pub fn run_apply(argument: &str) -> io::Result<Value> {
    let request: Request = serde_json::from_str(argument)
        .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, format!("Invalid config: {error}")))?;
    Ok(apply(&request))
}

fn cli_bool(value: &str) -> Result<bool, String> {
    match value {
        "on" | "1" | "true" | "yes" | "开" => Ok(true),
        "off" | "0" | "false" | "no" | "关" => Ok(false),
        _ => Err(format!("Expected on/off, got {value}")),
    }
}

fn cli_mhz(text: &str) -> Result<u64, String> {
    let trimmed = text.trim();
    let digits = ["MHz", "mhz", "G", "g", "M", "m"]
        .iter()
        .find_map(|suffix| trimmed.strip_suffix(*suffix))
        .unwrap_or(trimmed)
        .trim();
    let value: f64 = digits
        .parse()
        .map_err(|_| format!("Invalid frequency: {text}"))?;
    let giga = text.trim().ends_with('G') || text.trim().ends_with('g');
    Ok(((if giga { value * 1000.0 } else { value }) * 1000.0).round() as u64)
}

fn cli_watt(text: &str) -> Result<f64, String> {
    text.trim()
        .trim_end_matches(['W', 'w'])
        .parse::<f64>()
        .map_err(|_| format!("Invalid wattage: {text}"))
}

fn cli_clock(text: &str) -> Result<Option<ClockPair>, String> {
    let trimmed = text.trim();
    if trimmed.eq_ignore_ascii_case("auto") {
        return Ok(None);
    }
    match trimmed.split_once('-') {
        Some((low, high)) => {
            let low = cli_mhz(low)? / 1000;
            let high = cli_mhz(high)? / 1000;
            Ok(Some(ClockPair {
                min: low,
                max: high.max(low),
            }))
        }
        None => {
            let single = cli_mhz(trimmed)? / 1000;
            Ok(Some(ClockPair {
                min: single,
                max: single,
            }))
        }
    }
}

pub fn cli_tune(pairs: &[String]) -> Result<Value, String> {
    if pairs.is_empty() {
        return Err("Usage: --tune key=value".to_owned());
    }
    let snapshot = status();
    let policy_ids: Vec<String> = snapshot["cpu"]["policies"]
        .as_array()
        .map(|list| {
            list.iter()
                .filter_map(|item| item["id"].as_str().map(str::to_owned))
                .collect()
        })
        .unwrap_or_default();
    let bounds: Vec<(u64, u64)> = snapshot["cpu"]["policies"]
        .as_array()
        .map(|list| {
            list.iter()
                .map(|item| {
                    let low = item["cpuinfo_min_khz"].as_u64().unwrap_or(100_000);
                    let high = item["cpuinfo_max_khz"].as_u64().unwrap_or(8_000_000);
                    (low, high)
                })
                .collect()
        })
        .unwrap_or_default();
    let power_ids: Vec<String> = snapshot["power"]["domains"]
        .as_array()
        .map(|list| {
            list.iter()
                .filter_map(|item| item["id"].as_str().map(str::to_owned))
                .collect()
        })
        .unwrap_or_default();

    let mut policies: Vec<CpuPolicyRequest> = policy_ids
        .iter()
        .map(|id| CpuPolicyRequest {
            id: id.clone(),
            ..CpuPolicyRequest::default()
        })
        .collect();
    let mut domains: Vec<PowerDomainRequest> = Vec::new();
    let mut request = Request::default();
    let mut cpu_touched = false;
    let mut gpu_reset = (false, false);
    let mut platform: Option<String> = None;

    for pair in pairs {
        let (key, value) = pair
            .split_once('=')
            .ok_or_else(|| format!("Expected key=value, got {pair}"))?;
        let value = value.trim();
        if value.is_empty() {
            return Err(format!("{key} missing value"));
        }
        let policy_field = |policies: &mut Vec<CpuPolicyRequest>,
                            touched: &mut bool,
                            apply: &dyn Fn(&mut CpuPolicyRequest, &str) -> Result<(), String>|
         -> Result<(), String> {
            if policies.is_empty() {
                return Err("No cpufreq policies found".to_owned());
            }
            *touched = true;
            for policy in policies.iter_mut() {
                apply(policy, value)?;
            }
            Ok(())
        };
        match key {
            "cpu.governor" => policy_field(&mut policies, &mut cpu_touched, &|policy, value| {
                policy.governor = Some(value.to_owned());
                Ok(())
            })?,
            "cpu.epp" => policy_field(&mut policies, &mut cpu_touched, &|policy, value| {
                policy.epp = Some(value.to_owned());
                Ok(())
            })?,
            "cpu.boost" => {
                let on = cli_bool(value)?;
                policy_field(&mut policies, &mut cpu_touched, &|policy, _| {
                    policy.boost = Some(on);
                    Ok(())
                })?;
            }
            "cpu.min" | "cpu.max" => {
                let low = key == "cpu.min";
                let bound_index = if low { 0 } else { 1 };
                let freqs = if value.eq_ignore_ascii_case("auto") {
                    bounds
                        .iter()
                        .map(|bounds| if low { bounds.0 } else { bounds.1 })
                        .collect::<Vec<u64>>()
                } else {
                    vec![cli_mhz(value)?; policy_ids.len().max(1)]
                };
                if policies.is_empty() {
                    return Err("No cpufreq policies found".to_owned());
                }
                cpu_touched = true;
                for (index, policy) in policies.iter_mut().enumerate() {
                    let freq = freqs
                        .get(index)
                        .copied()
                        .or_else(|| freqs.first().copied())
                        .unwrap_or_else(|| {
                            bounds
                                .first()
                                .map(|bound| if bound_index == 0 { bound.0 } else { bound.1 })
                                .unwrap_or(0)
                        });
                    if low {
                        policy.min_freq_khz = Some(freq);
                    } else {
                        policy.max_freq_khz = Some(freq);
                    }
                }
            }
            "cpu.pstate" => request.cpu.amd_status = Some(value.to_owned()),
            "cpu.dynamic-epp" | "cpu.dynamic_epp" => {
                request.cpu.dynamic_epp = Some(value.to_owned())
            }
            "gpu.power" => {
                if value.eq_ignore_ascii_case("auto") {
                    let default = snapshot["gpu"]["gpus"]
                        .as_array()
                        .and_then(|list| list.first())
                        .and_then(|gpu| gpu["power_default_w"].as_f64())
                        .ok_or_else(|| "GPU default power limit unavailable".to_owned())?;
                    request.gpu.power_limit_w = Some(default);
                } else {
                    request.gpu.power_limit_w = Some(cli_watt(value)?);
                }
            }
            "gpu.clock" => match cli_clock(value)? {
                Some(pair) => request.gpu.lock_gpu_clocks = Some(pair),
                None => gpu_reset.0 = true,
            },
            "gpu.memclock" => match cli_clock(value)? {
                Some(pair) => request.gpu.lock_memory_clocks = Some(pair),
                None => gpu_reset.1 = true,
            },
            "gpu.persist" => request.gpu.persistence = Some(cli_bool(value)?),
            "platform.profile" | "profile" => platform = Some(value.to_owned()),
            "smu.stapm" => request.smu.stapm_limit_mw = Some((cli_watt(value)? * 1000.0) as u64),
            "smu.fast" => request.smu.fast_limit_mw = Some((cli_watt(value)? * 1000.0) as u64),
            "smu.slow" => request.smu.slow_limit_mw = Some((cli_watt(value)? * 1000.0) as u64),
            "smu.stapm-time" | "smu.stapm_time" => {
                request.smu.stapm_time = Some(value.parse().map_err(|_| format!("Not seconds: {value}"))?)
            }
            "smu.slow-time" | "smu.slow_time" => {
                request.smu.slow_time = Some(value.parse().map_err(|_| format!("Not seconds: {value}"))?)
            }
            "smu.tctl" => {
                request.smu.tctl_temp = Some(value.parse().map_err(|_| format!("Not Celsius: {value}"))?)
            }
            _ => {
                let mut parts = key.split('.');
                let (Some("power"), Some(domain), Some(constraint)) =
                    (parts.next(), parts.next(), parts.next())
                else {
                    return Err(format!("Unknown parameter: {key}"));
                };
                let domain = domain
                    .parse::<usize>()
                    .ok()
                    .and_then(|index| power_ids.get(index))
                    .ok_or_else(|| format!("No power domain #{domain}"))?
                    .to_owned();
                let constraint: u32 = constraint
                    .parse()
                    .map_err(|_| format!("Invalid constraint index: {constraint}"))?;
                powercap::set_constraint(&mut domains, domain, constraint, value)?;
            }
        }
    }

    if cpu_touched {
        request.cpu.policies = policies;
    }
    request.power.domains = domains;
    request.gpu.reset_gpu_clocks = gpu_reset.0.then_some(true);
    request.gpu.reset_memory_clocks = gpu_reset.1.then_some(true);

    let mut report = apply(&request);
    if let Some(value) = platform {
        let path = Path::new("/sys/firmware/acpi/platform_profile");
        let item = match write_node(path, &value) {
            Ok(back) => json!({ "target": "platform/profile", "ok": true, "value": back }),
            Err(error) => json!({ "target": "platform/profile", "ok": false, "error": error }),
        };
        let failed = item["ok"] == json!(false);
        if let Some(items) = report["results"].as_array_mut() {
            items.push(item);
        }
        let applied = report["applied"].as_u64().unwrap_or(0) + u64::from(!failed);
        let failed_total = report["failed"].as_u64().unwrap_or(0) + u64::from(failed);
        report["applied"] = json!(applied);
        report["failed"] = json!(failed_total);
    }
    if report["failed"].as_u64().unwrap_or(0) > 0 {
        let first = report["results"]
            .as_array()
            .and_then(|items| items.iter().find(|item| item["ok"] == json!(false)))
            .and_then(|item| item["error"].as_str())
            .unwrap_or("Some parameters failed");
        return Err(first.to_owned());
    }
    Ok(report)
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct Preset {
    pub id: String,
    pub name: String,
    pub updated_at: u64,
    pub config: Request,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub extra: Option<Value>,
}

fn preset_path() -> PathBuf {
    linux::config_dir().join(PRESET_FILE)
}

fn legacy_preset_path() -> PathBuf {
    linux::legacy_config_dir().join(LEGACY_PRESET_FILE)
}

fn read_presets() -> Vec<Preset> {
    let path = preset_path();
    if path.exists() {
        return fs::read_to_string(&path)
            .ok()
            .and_then(|text| serde_json::from_str::<Vec<Preset>>(&text).ok())
            .unwrap_or_default();
    }
    // Seamless one-time import from legacy RevoPanel presets if revo-ctrl has none yet.
    let legacy = legacy_preset_path();
    if let Ok(text) = fs::read_to_string(&legacy) {
        if let Ok(imported) = serde_json::from_str::<Vec<Preset>>(&text) {
            let _ = write_presets(&imported);
            return imported;
        }
    }
    Vec::new()
}

fn write_presets(presets: &[Preset]) -> Result<(), String> {
    let path = preset_path();
    let dir = path.parent().ok_or_else(|| "Invalid preset directory".to_owned())?;
    fs::create_dir_all(dir).map_err(|error| format!("{}: {error}", dir.display()))?;
    let temp = dir.join(format!("{PRESET_FILE}.tmp"));
    let text = serde_json::to_string_pretty(presets).map_err(|error| error.to_string())?;
    fs::write(&temp, text).map_err(|error| format!("{}: {error}", temp.display()))?;
    fs::rename(&temp, &path).map_err(|error| format!("{}: {error}", path.display()))
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|value| value.as_millis() as u64)
        .unwrap_or_default()
}

fn listing(presets: &[Preset]) -> Value {
    json!({ "path": preset_path().display().to_string(), "presets": presets })
}

pub fn presets() -> Value {
    listing(&read_presets())
}

pub fn find_preset(id_or_name: &str) -> Option<Preset> {
    let presets = read_presets();
    presets
        .iter()
        .find(|p| p.id == id_or_name || p.name.eq_ignore_ascii_case(id_or_name))
        .cloned()
}

pub fn save_preset(
    id: Option<&str>,
    name: &str,
    config: Value,
    extra: Option<Value>,
) -> Result<Value, String> {
    let request: Request =
        serde_json::from_value(config).map_err(|error| format!("Invalid config: {error}"))?;
    let name = name.trim();
    if name.is_empty() {
        return Err("Preset name cannot be empty".to_owned());
    }
    let mut presets = read_presets();
    let stamp = now_ms();
    let existing = presets.iter_mut().find(|preset| {
        id.map(|value| preset.id == value)
            .unwrap_or_else(|| preset.name.eq_ignore_ascii_case(name))
    });
    match existing {
        Some(preset) => {
            preset.name = name.to_owned();
            preset.updated_at = stamp;
            preset.config = request;
            preset.extra = extra;
        }
        None => presets.push(Preset {
            id: id
                .filter(|value| !value.is_empty())
                .map(str::to_owned)
                .unwrap_or_else(|| format!("preset-{stamp}")),
            name: name.to_owned(),
            updated_at: stamp,
            config: request,
            extra,
        }),
    }
    write_presets(&presets)?;
    Ok(listing(&presets))
}

pub fn delete_preset(id: &str) -> Result<Value, String> {
    let mut presets = read_presets();
    presets.retain(|preset| preset.id != id);
    write_presets(&presets)?;
    Ok(listing(&presets))
}

#[cfg(test)]
mod tests {
    use super::{
        gpu_caps_for, gpu_row, next_clock_cap, parse_gpu_power_profile, plan_uniwill_ctgp_db,
        read_clock_target, resolve_uniwill_caps, run_tool, run_tool_timeout, write_runtime_file,
        ClockPair, Request, UniwillPowerPlan, GPU_CLOCK_FLOOR_MHZ,
    };
    use crate::telemetry::GpuRuntime;

    #[test]
    fn gpu_row_parses_live_power_draw_and_enforced_limit() {
        let row = gpu_row(
            "0, NVIDIA GeForce RTX 5090 Laptop GPU, Disabled, 49, 22, 24463, 1600, \
             26.40, [N/A], 95.00, 5.00, 175.00, 95.00, 1425, 3090, 9001, 14001",
            super::GPU_FIELDS_MODERN,
        )
        .unwrap();
        assert_eq!(row["power_draw_w"], serde_json::json!(26.4));
        assert!(row["power_limit_w"].is_null());
        assert_eq!(row["enforced_power_limit_w"], serde_json::json!(95.0));
        assert_eq!(row["sm_clock_mhz"], serde_json::json!(1425.0));
        assert_eq!(row["mem_clock_mhz"], serde_json::json!(9001.0));
        assert_eq!(row["series"], serde_json::json!("RTX 50"));
        assert_eq!(row["architecture"], serde_json::json!("Blackwell"));
    }

    #[test]
    fn gpu_row_works_for_older_drivers_without_enforced_field() {
        // RTX 30 / 40 drivers do not expose `enforced.power.limit` or
        // `power.default_limit`: missing columns fall back to power.limit,
        // series/architecture classification still works.
        let row = gpu_row(
            "0, NVIDIA GeForce RTX 3060 Laptop GPU, Disabled, 45, 10, 6144, 900, \
             15.20, 80.00, 5.00, 130.00, 900, 1700, 6000, 7000",
            super::GPU_FIELDS_COMPAT,
        )
        .unwrap();
        assert_eq!(row["series"], serde_json::json!("RTX 30"));
        assert_eq!(row["architecture"], serde_json::json!("Ampere"));
        assert_eq!(row["enforced_power_limit_w"], serde_json::json!(80.0));
        assert_eq!(row["power_limit_w"], serde_json::json!(80.0));
        assert_eq!(row["sm_max_mhz"], serde_json::json!(1700.0));

        let row40 = gpu_row(
            "0, NVIDIA GeForce RTX 4070 Laptop GPU, Disabled, 50, 20, 8188, 1200, \
             20.00, 90.00, 5.00, 140.00, 1100, 2100, 7000, 8000",
            super::GPU_FIELDS_COMPAT,
        )
        .unwrap();
        assert_eq!(row40["series"], serde_json::json!("RTX 40"));
        assert_eq!(row40["architecture"], serde_json::json!("Ada Lovelace"));
    }

    #[test]
    fn gpu_caps_skips_nvidia_when_inactive() {
        for rt in [GpuRuntime::Suspended, GpuRuntime::NotDetected] {
            assert_eq!(
                gpu_caps_for(rt).unwrap(),
                serde_json::json!({ "supported_mem_clocks": [] })
            );
        }
    }

    #[test]
    fn run_tool_handles_success_failure_and_timeout() {
        assert_eq!(run_tool("echo", &["ok"]).as_deref(), Ok("ok"));
        assert!(run_tool("false", &[]).is_err());
        let err = run_tool_timeout("sleep", &["5"], "1s").unwrap_err();
        assert!(err.contains("timed out"), "unexpected error: {err}");
    }

    #[test]
    fn cap_tracks_power_and_clock_lock_window() {
        // Anchors from live cur_sm when dropping so it immediately undercuts active clock.
        let (floor, cap) = next_clock_cap(3090, 1800, 170.0, 80.0, 175.0, 3090, None).unwrap();
        assert_eq!(floor, GPU_CLOCK_FLOOR_MHZ);
        assert!(cap < 1800, "cap {cap} should drop below live cur_sm 1800");
        assert!(cap >= GPU_CLOCK_FLOOR_MHZ);
        // Below target: more clock.
        let (_, up) = next_clock_cap(1500, 1500, 50.0, 80.0, 175.0, 3090, None).unwrap();
        assert!(up > 1500, "cap {up} should rise");
        assert!(up <= 3090);
        // Comfortably below target at ceiling releases an unlocked SM clock.
        assert!(next_clock_cap(3090, 1000, 25.0, 147.0, 175.0, 3090, None).is_none());
        // Full ceiling target releases an unlocked SM clock.
        assert!(next_clock_cap(1500, 1500, 60.0, 175.0, 175.0, 3090, None).is_none());
        // Full ceiling target preserves an explicit SM clock lock window.
        let lock = Some(ClockPair { min: 2000, max: 2600 });
        assert_eq!(
            next_clock_cap(2200, 2200, 60.0, 175.0, 175.0, 3090, lock),
            Some((2000, 2600))
        );
        // Locked window clamps governor floor & ceiling inside [pair.min, pair.max].
        let (lfloor, lcap) = next_clock_cap(2600, 2500, 170.0, 80.0, 175.0, 3090, lock).unwrap();
        assert_eq!(lfloor, 2000);
        assert!(lcap >= 2000 && lcap < 2500, "locked cap {lcap} should stay inside [2000, 2500)");
        // Never below the floor.
        assert_eq!(
            next_clock_cap(GPU_CLOCK_FLOOR_MHZ, 210, 200.0, 1.0, 175.0, 3090, None),
            Some((GPU_CLOCK_FLOOR_MHZ, GPU_CLOCK_FLOOR_MHZ))
        );
    }

    #[test]
    fn clock_reset_only_forgets_the_target_after_the_driver_accepts_it() {
        use super::{fs, reset_clock_target};
        let dir = std::env::temp_dir().join(format!("revo-clock-reset-{}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        for name in ["gpu-clock.target", "gpu-mem-clock.target"] {
            let path = dir.join(name);
            fs::write(&path, "1200,1600").unwrap();
            assert!(reset_clock_target(&path, || Err("rejected".into())).is_err());
            assert_eq!(read_clock_target(&path), Some(ClockPair { min: 1200, max: 1600 }));
            reset_clock_target(&path, || Ok("reset".into())).unwrap();
            assert!(!path.exists());
            reset_clock_target(&path, || Ok("reset".into())).unwrap();
        }
        assert!(reset_clock_target(&dir, || Ok("reset".into())).is_err());
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn runtime_clock_target_roundtrips() {
        let dir = std::env::temp_dir().join(format!("revo-ctrl-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let file = dir.join("gpu-clock.target");
        write_runtime_file(&file, "2000,2600").unwrap();
        assert_eq!(
            read_clock_target(&file),
            Some(ClockPair { min: 2000, max: 2600 })
        );
        write_runtime_file(&file, "2800,1900").unwrap();
        assert_eq!(
            read_clock_target(&file),
            Some(ClockPair { min: 1900, max: 2800 })
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn uniwill_caps_handles_cold_boot_and_initialized_ec() {
        assert_eq!(resolve_uniwill_caps(0x1b, 0x37, 0xff, 0x19, 95.0, 175.0), Ok(Some((55, 25))));
        assert_eq!(resolve_uniwill_caps(0x1b, 0, 0, 0, 95.0, 175.0), Ok(Some((55, 25))));
        assert!(resolve_uniwill_caps(0x1b, 0x37, 0x00, 0x19, 95.0, 175.0).is_err());
        assert_eq!(resolve_uniwill_caps(0, 0, 0, 0, 95.0, 175.0).is_err(), true);
    }

    #[test]
    fn uniwill_ctgp_db_plan_covers_5_to_175w() {
        // Stock 95W -> below base uses governor without raising EC cTGP/DB.
        assert_eq!(
            plan_uniwill_ctgp_db(5.0, 95.0, 95.0, 55, 25),
            UniwillPowerPlan {
                ctgp_w: 0,
                db_w: 0,
                enable_db: false,
                expected_enforced_w: 95,
            }
        );
        // Dropping from unlocked 175W to <=95W snaps cTGP to +1W (96W) for fast <1s settle.
        assert_eq!(
            plan_uniwill_ctgp_db(60.0, 95.0, 175.0, 55, 25),
            UniwillPowerPlan {
                ctgp_w: 1,
                db_w: 0,
                enable_db: false,
                expected_enforced_w: 96,
            }
        );
        // 96..=150W uses pure cTGP offset without Dynamic Boost.
        assert_eq!(
            plan_uniwill_ctgp_db(130.0, 95.0, 95.0, 55, 25),
            UniwillPowerPlan {
                ctgp_w: 35,
                db_w: 0,
                enable_db: false,
                expected_enforced_w: 130,
            }
        );
        assert_eq!(
            plan_uniwill_ctgp_db(150.0, 95.0, 130.0, 55, 25),
            UniwillPowerPlan {
                ctgp_w: 55,
                db_w: 0,
                enable_db: false,
                expected_enforced_w: 150,
            }
        );
        // 151..=175W uses max cTGP (55W) + full Dynamic Boost (25W -> 175W), with governor holding <175W.
        assert_eq!(
            plan_uniwill_ctgp_db(160.0, 95.0, 150.0, 55, 25),
            UniwillPowerPlan {
                ctgp_w: 55,
                db_w: 25,
                enable_db: true,
                expected_enforced_w: 175,
            }
        );
        assert_eq!(
            plan_uniwill_ctgp_db(220.0, 95.0, 95.0, 55, 25),
            UniwillPowerPlan {
                ctgp_w: 55,
                db_w: 25,
                enable_db: true,
                expected_enforced_w: 175,
            }
        );
    }

    #[test]
    fn undersized_supply_blocks_increases_only_below_base_power() {
        use super::power_source_error;
        // Enforced ceiling below the settable minimum (undersized adapter):
        // must be kept, not rejected in favour of a higher configured limit.
        let mut profile = parse_gpu_power_profile(
            "60, 175, 95, 40",
            "power.min_limit,power.max_limit,power.default_limit,enforced.power.limit",
        )
        .unwrap();
        assert_eq!(profile.enforced_w, 40.0);
        let error = power_source_error(175.0, &profile, Some(2)).unwrap();
        assert!(error.contains("undersized") && error.contains("40.0 W") && error.contains("175.0 W"));
        assert!(power_source_error(90.0, &profile, Some(1)).is_some());
        for source in [None, Some(0), Some(99)] {
            assert!(power_source_error(175.0, &profile, source).is_none());
        }
        assert!(power_source_error(35.0, &profile, Some(2)).is_none());
        profile.enforced_w = 95.0;
        assert!(power_source_error(175.0, &profile, Some(2)).is_none());
        assert!(parse_gpu_power_profile(
            "5, 175, 95, [N/A]",
            "power.min_limit,power.max_limit,power.default_limit,enforced.power.limit",
        )
        .is_none());
        let legacy = parse_gpu_power_profile(
            "5, 175, 95, 80",
            "power.min_limit,power.max_limit,power.default_limit,power.limit",
        )
        .unwrap();
        assert_eq!((legacy.enforced_w, legacy.default_w), (80.0, Some(95.0)));
        let minimal = parse_gpu_power_profile(
            "5, 130, 80",
            "power.min_limit,power.max_limit,power.limit",
        )
        .unwrap();
        assert_eq!((minimal.min_w, minimal.max_w, minimal.enforced_w), (5.0, 130.0, 80.0));
        assert!(parse_gpu_power_profile(
            "5, 175, [N/A], [N/A]",
            "power.min_limit,power.max_limit,power.default_limit,power.limit",
        )
        .is_none());
        assert_eq!(parse_gpu_power_profile(
            "5, 175, 95, 180",
            "power.min_limit,power.max_limit,power.default_limit,enforced.power.limit",
        ).unwrap().enforced_w, 180.0);
        assert!(parse_gpu_power_profile("[N/A], [N/A]", "power.min_limit,power.max_limit").is_none());
    }

    #[test]
    fn legacy_configured_limit_cannot_supply_a_firmware_default() {
        for (fields, output) in [
            ("power.min_limit,power.max_limit,power.default_limit,power.limit", "60,175,[N/A],95"),
            ("power.min_limit,power.max_limit,power.limit", "60,175,95"),
        ] {
            let profile = parse_gpu_power_profile(output, fields).unwrap();
            assert_eq!(profile.default_w, None);
            assert_eq!(profile.enforced_w, 95.0);
            assert!(super::read_uniwill_caps(&profile).unwrap().is_none());
            for source in [1, 2] {
                assert!(super::power_source_error(175.0, &profile, Some(source)).is_some());
                assert!(super::power_source_error(80.0, &profile, Some(source)).is_none());
            }
            assert!(super::power_source_error(175.0, &profile, Some(0)).is_none());
        }
    }

    #[test]
    fn missing_default_limit_keeps_enforced_limit_and_skips_ec_path() {
        let profile = parse_gpu_power_profile(
            "60, 175, [N/A], 40",
            "power.min_limit,power.max_limit,power.default_limit,enforced.power.limit",
        )
        .unwrap();
        assert_eq!(profile.enforced_w, 40.0);
        assert_eq!(profile.default_w, None);
        assert!(super::read_uniwill_caps(&profile).unwrap().is_none());
        let error = super::power_source_error(150.0, &profile, Some(2)).unwrap();
        assert!(error.contains("40.0 W") && error.contains("undersized"));
        assert!(super::power_source_error(40.0, &profile, Some(2)).is_none());
    }

    #[test]
    fn gpu_power_profile_and_verify_flag_parse_cleanly() {
        let profile = parse_gpu_power_profile(
            "5.00, 175.00, 95.00, 130.00",
            "power.min_limit,power.max_limit,power.default_limit,enforced.power.limit",
        )
        .unwrap();
        assert_eq!(profile.min_w, 5.0);
        assert_eq!(profile.max_w, 175.0);
        assert_eq!(profile.default_w, Some(95.0));
        assert_eq!(profile.enforced_w, 130.0);
        assert!(parse_gpu_power_profile("[N/A], [N/A]", "power.min_limit,power.max_limit").is_none());

        let req_verify: Request = serde_json::from_str(r#"{"verify":true}"#).unwrap();
        assert!(req_verify.verify);
        let req_plain: Request = serde_json::from_str(r#"{}"#).unwrap();
        assert!(!req_plain.verify);
    }
}
