//! Built-in laptop fan controller:
//! 1. Uniwill / MECHREVO `/dev/tuxedo_io` (unprivileged when udev group permits)
//! 2. Standard kernel `hwmon` PWM nodes
//! 3. Fallback `ec_sys` debugfs EC RAM registers

mod recovery;
#[cfg(test)]
mod tuxedo_tests;

use crate::{fan_ec, linux, tuxedo};
use recovery::{Journal, Snapshot};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    collections::BTreeMap,
    fs::{self, File, OpenOptions},
    io::{self, BufReader, Seek, SeekFrom, Write},
    os::unix::{
        fs::{MetadataExt, OpenOptionsExt, PermissionsExt},
        io::AsRawFd,
        net::{UnixListener, UnixStream},
    },
    path::{Path, PathBuf},
    sync::mpsc::{self, Receiver, RecvTimeoutError, Sender},
    thread,
    time::{Duration, Instant},
};

const PWM_MAX: f64 = 255.0;
const MIN_FAN_DUTY: u8 = 25;
// Same Balanced preset as the built-in fan editor.
const BALANCED: [Point; 5] = [
    Point { c: 35, duty: 30 },
    Point { c: 50, duty: 40 },
    Point { c: 65, duty: 58 },
    Point { c: 80, duty: 82 },
    Point { c: 92, duty: 100 },
];
/// Poll interval of the fan session loop.
const TICK: Duration = Duration::from_millis(1_000);
/// Manual duty must be re-written this often so the EC firmware curve does not
/// reclaim the fans (it starts decaying within ~2s of a single write).
/// Half of `TICK` so no tick can skip the write: a tick whose phase just
/// missed the deadline still fires on the next one, keeping the worst-case
/// physical interval at `KEEPALIVE + TICK` = 1.5s.
const KEEPALIVE: Duration = Duration::from_millis(500);
/// Coalesce a rapid reversal before W_UW_FANAUTO invalidates the 96-byte
/// driver table. Count sensor I/O against this budget, not on top of it.
const TUXEDO_AUTO_GRACE: Duration = Duration::from_millis(250);
const AUTO_GRACE_MAX_TEMP_C: f64 = 75.0;
const AUTO_GRACE_MIN_DUTY: u8 = 60;
const STEP: i32 = 8;
const DEADBAND: i32 = 2;
pub const TEMP_MIN: i32 = 20;
pub const TEMP_MAX: i32 = 105;

pub const SOCKET: &str = "/run/revo-ctrl/fan.sock";
const ROOT_EC_PROFILE: &str = "/etc/revo-ctrl/fan-ec";

const NO_PWM_HINT: &str =
    "No hwmon PWM or tuxedo_io fan node available; EC controls fans unless ec_sys is enabled.";

fn sysfs() -> PathBuf {
    PathBuf::from("/sys/class/hwmon")
}

#[derive(Debug, Clone, Copy, Default, Deserialize, Serialize, PartialEq, Eq)]
#[serde(rename_all = "lowercase")]
pub enum Source {
    #[default]
    Cpu,
    Gpu,
}

#[derive(Debug, Clone, Copy, Default, Deserialize, Serialize)]
#[serde(default)]
pub struct Point {
    pub c: i32,
    pub duty: i32,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum Request {
    FanStatus,
    FanCurve {
        channel: String,
        #[serde(default)]
        points: Vec<Point>,
        #[serde(default)]
        source: Source,
        #[serde(default = "enabled_default")]
        enabled: bool,
    },
    FanSoftwareAuto { channel: String },
    FanManual {
        channel: String,
        duty: u8,
    },
    FanRestore,
    FanEcDump,
    FanEcApply {
        #[serde(default)]
        points: Vec<Point>,
        #[serde(default)]
        source: Source,
        #[serde(default)]
        duty: Option<u8>,
    },
    FanEcRestore,
    FanStop,
}

fn enabled_default() -> bool {
    true
}

struct Channel {
    id: String,
    chip: String,
    label: Option<String>,
    tuxedo: Option<u8>,
    pwm: PathBuf,
    enable: Option<PathBuf>,
    rpm: Option<PathBuf>,
    temp: Option<PathBuf>,
    duty: u8,
    mode: String,
    writable: bool,
}

fn percent(raw: u32) -> u8 {
    ((raw.min(255) as f64) * 100.0 / PWM_MAX).round() as u8
}

fn raw_duty(duty: u8) -> u32 {
    ((duty.min(100) as f64) * PWM_MAX / 100.0).round() as u32
}

fn number(path: &Path) -> Option<u32> {
    linux::text(path).and_then(|value| value.parse::<u32>().ok())
}

fn mode_of(value: Option<String>) -> String {
    match value.as_deref().map(str::trim) {
        Some("0") => "full".into(),
        Some("1") => "manual".into(),
        Some("2") => "auto".into(),
        Some("3") => "disengaged".into(),
        Some(other) => format!("mode {other}"),
        None => "direct".into(),
    }
}

fn put(file: &mut File, bytes: &[u8]) -> io::Result<()> {
    let _ = file.set_len(0);
    file.seek(SeekFrom::Start(0))?;
    file.write_all(bytes)?;
    file.flush()
}

fn can_write(path: &Path) -> bool {
    OpenOptions::new().write(true).open(path).is_ok()
}

fn scan_at(root: &Path) -> Vec<Channel> {
    let mut found = Vec::new();
    for dir in linux::entries(root) {
        if !dir.is_dir() {
            continue;
        }
        let chip = linux::text(dir.join("name")).unwrap_or_else(|| linux::name(&dir).to_owned());
        for index in 1..=8_u32 {
            let pwm = dir.join(format!("pwm{index}"));
            if !pwm.is_file() {
                continue;
            }
            let Some(raw) = number(&pwm) else {
                continue;
            };
            let enable = dir.join(format!("pwm{index}_enable"));
            let rpm = dir.join(format!("fan{index}_input"));
            let temp = dir.join("temp1_input");
            found.push(Channel {
                id: format!("{}/pwm{index}", linux::name(&dir)),
                chip: chip.clone(),
                label: linux::text(dir.join(format!("fan{index}_label"))),
                tuxedo: None,
                duty: percent(raw),
                mode: mode_of(linux::text(&enable)),
                writable: can_write(&pwm),
                pwm,
                enable: enable.is_file().then_some(enable),
                rpm: rpm.is_file().then_some(rpm),
                temp: temp.is_file().then_some(temp),
            });
        }
    }
    found.sort_by_key(|channel| (channel.rpm.is_none(), channel.id.clone()));
    found
}

fn tuxedo_channels((duty1, duty2): (u8, u8)) -> Vec<Channel> {
    [(1u8, duty1), (2u8, duty2)]
        .into_iter()
        .map(|(index, duty)| Channel {
            id: format!("tuxedo/fan{index}"),
            chip: "uniwill".to_owned(),
            label: Some(if index == 1 { "CPU Fan" } else { "GPU Fan" }.to_owned()),
            tuxedo: Some(index),
            pwm: PathBuf::from(tuxedo::DEVICE),
            enable: None,
            rpm: None,
            temp: None,
            duty,
            mode: "auto".to_owned(),
            writable: true,
        })
        .collect()
}

pub fn chip_temps(root: &Path) -> Vec<(String, f64)> {
    read_chip_temps(root, |_| true)
}

// Avoid waiting on unrelated devices (e.g. NVMe and DIMMs) for the CPU
// reading in a TUXEDO acknowledgement. The discrete GPU is read via the EC.
fn read_chip_temps(root: &Path, include: impl Fn(&str) -> bool) -> Vec<(String, f64)> {
    let mut temps = Vec::new();
    for dir in linux::entries(root) {
        if !dir.is_dir() {
            continue;
        }
        let chip = linux::text(dir.join("name")).unwrap_or_else(|| linux::name(&dir).to_owned());
        if !include(&chip) {
            continue;
        }
        let mut warmest: Option<f64> = None;
        for entry in linux::entries(&dir) {
            let name = linux::name(&entry);
            if !(name.starts_with("temp") && name.ends_with("_input")) {
                continue;
            }
            if let Some(milli) = number(&entry) {
                let celsius = milli as f64 / 1000.0;
                warmest = Some(warmest.map_or(celsius, |last| last.max(celsius)));
            }
        }
        if let Some(celsius) = warmest {
            temps.push((chip, celsius));
        }
    }
    temps
}

fn pick(temps: &[(String, f64)], names: &[&str]) -> Option<f64> {
    temps
        .iter()
        .filter(|(chip, _)| names.iter().any(|name| chip.contains(name)))
        .map(|(_, celsius)| *celsius)
        .fold(None, |last, celsius| {
            Some(last.map_or(celsius, |value: f64| value.max(celsius)))
        })
}

const CPU_CHIPS: &[&str] = &["k10temp", "zenpower", "coretemp", "cpu_thermal", "soc_thermal"];
const CPU_FALLBACK: &[&str] = &[
    "acpitz", "thermal", "thinkpad", "asus", "nct6775", "it87", "dell_smm", "hp",
];

pub fn cpu_temp(temps: &[(String, f64)]) -> Option<f64> {
    pick(temps, CPU_CHIPS).or_else(|| pick(temps, CPU_FALLBACK))
}

fn read_cpu_temp(root: &Path) -> Option<f64> {
    cpu_temp(&read_chip_temps(root, |chip| {
        CPU_CHIPS.iter().chain(CPU_FALLBACK).any(|name| chip.contains(name))
    }))
}

pub fn gpu_temp(temps: &[(String, f64)]) -> Option<f64> {
    pick(temps, &["amdgpu", "nouveau", "nvidia", "radeon"])
}

pub fn curve_duty(points: &[Point], celsius: f64) -> u8 {
    if points.is_empty() {
        return 0;
    }
    if celsius <= points[0].c as f64 {
        return points[0].duty.clamp(0, 100) as u8;
    }
    let last = points[points.len() - 1];
    if celsius >= last.c as f64 {
        return last.duty.clamp(0, 100) as u8;
    }
    for pair in points.windows(2) {
        let (from, to) = (pair[0], pair[1]);
        if celsius <= to.c as f64 {
            let span = (to.c - from.c).max(1) as f64;
            let ratio = (celsius - from.c as f64) / span;
            let value = from.duty as f64 + ratio * (to.duty - from.duty) as f64;
            return value.round().clamp(0.0, 100.0) as u8;
        }
    }
    last.duty.clamp(0, 100) as u8
}

/// One curve step towards `target`, or `None` when inside the deadband.
fn step_towards(applied: u8, target: u8) -> Option<u8> {
    let delta = target as i32 - applied as i32;
    (delta.abs() >= DEADBAND)
        .then(|| (applied as i32 + delta.clamp(-STEP, STEP)).clamp(0, 100) as u8)
}

pub fn normalize(points: Vec<Point>) -> Vec<Point> {
    let mut cleaned: Vec<Point> = Vec::new();
    let mut sorted: Vec<Point> = points
        .into_iter()
        .map(|point| Point {
            c: point.c.clamp(TEMP_MIN, TEMP_MAX),
            duty: point.duty.clamp(0, 100),
        })
        .collect();
    sorted.sort_by_key(|point| point.c);
    for point in sorted {
        if cleaned.last().is_none_or(|last| point.c - last.c >= 1) {
            cleaned.push(point);
        }
    }
    cleaned
}

fn channel_json(channel: &Channel) -> Value {
    let rpm = channel.rpm.as_ref().and_then(|path| number(path));
    let temp = channel
        .temp
        .as_ref()
        .and_then(|path| number(path))
        .map(|milli| milli as f64 / 1000.0);
    let backend = if channel.tuxedo.is_some() {
        "tuxedo"
    } else {
        "hwmon"
    };
    json!({
        "id": channel.id,
        "backend": backend,
        "chip": channel.chip,
        "label": channel.label,
        "duty": channel.duty,
        "mode": channel.mode,
        "rpm": rpm,
        "temp_c": temp,
        "writable": channel.writable,
        "needs_root": !channel.writable,
    })
}

pub fn status() -> Value {
    status_at(&sysfs())
}

fn status_at(root: &Path) -> Value {
    status_with(root, tuxedo::open().ok())
}

fn status_with(root: &Path, uw: Option<tuxedo::Fans>) -> Value {
    let channels = match &uw {
        Some(fans) => tuxedo_channels(fans.read_duties()),
        None => scan_at(root),
    };
    let temps = chip_temps(root);
    let ec_present = Path::new(fan_ec::EC_IO).exists();
    json!({
        "available": !channels.is_empty(),
        "channels": channels.iter().map(channel_json).collect::<Vec<_>>(),
        "cpu_temp": cpu_temp(&temps),
        "gpu_temp": uw.as_ref().map_or_else(|| gpu_temp(&temps), |fans| fans.gpu_temperature()),
        "ec": if channels.is_empty() { json!({"present": ec_present, "path": fan_ec::EC_IO}) } else { Value::Null },
        "tuxedo": match &uw {
            Some(_) => json!({"present": true, "device": tuxedo::DEVICE}),
            None => json!({"present": false, "device": tuxedo::DEVICE}),
        },
        "hint": if channels.is_empty() { NO_PWM_HINT } else { "" },
    })
}

pub fn dump_ec() -> Result<Value, String> {
    let mut ec = fan_ec::Ec::open()?;
    Ok(fan_ec::dump(&mut ec))
}

struct Handles {
    pwm: File,
    enable: Option<File>,
    original: Option<(u8, Option<u32>)>,
}

fn pwm_device(channel: &Channel) -> io::Result<PathBuf> {
    if let Some(device) = channel.pwm.parent().and_then(|dir| dir.join("device").canonicalize().ok()) {
        return Ok(device.join(&channel.chip).join(channel.pwm.file_name().expect("PWM node")));
    }
    channel.pwm.canonicalize()
}

fn restore_pwm(handles: &mut Handles, duty: u8, mode: Option<u32>) -> Result<(), String> {
    if mode.is_some() != handles.enable.is_some() {
        return Err("Fan mode interface changed".into());
    }
    let duty = put(&mut handles.pwm, duty.to_string().as_bytes());
    if let (Some(file), Some(mode)) = (&mut handles.enable, mode) {
        put(file, mode.to_string().as_bytes()).map_err(|error| format!("Restore mode: {error}"))?;
    }
    if mode.is_none() || mode == Some(1) {
        duty.map_err(|error| format!("Restore PWM: {error}"))?;
    }
    Ok(())
}

pub fn privileged_recovery_pending() -> bool {
    recovery::root_pending()
}

pub fn local_recovery_pending() -> bool {
    recovery::user_pending()
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Kind {
    SoftwareAuto,
    Curve,
    Manual,
}

impl Kind {
    fn name(self) -> &'static str {
        match self {
            Self::SoftwareAuto => "software_auto",
            Self::Curve => "curve",
            Self::Manual => "manual",
        }
    }
}

#[derive(Clone)]
struct Active {
    id: String,
    points: Vec<Point>,
    source: Source,
    kind: Kind,
    temp_c: Option<f64>,
    applied: u8,
    last_assert: Instant,
}

#[derive(Clone)]
struct EcActive {
    profile: fan_ec::Profile,
    points: Vec<Point>,
    source: Source,
    kind: Kind,
    applied: u8,
    original_duty: u8,
    original_mode: Option<u8>,
    last_assert: Instant,
}

trait TuxedoControl: Send {
    fn read_duties(&self) -> (u8, u8);
    fn gpu_temperature(&self) -> Option<f64>;
    fn set_channel_duty(&self, channel: u8, duty: u8) -> Result<(), String>;
    fn auto(&self) -> Result<(), String>;
}

impl TuxedoControl for tuxedo::Fans {
    fn read_duties(&self) -> (u8, u8) {
        self.read_duties()
    }

    fn gpu_temperature(&self) -> Option<f64> {
        self.gpu_temperature()
    }

    fn set_channel_duty(&self, channel: u8, duty: u8) -> Result<(), String> {
        self.set_channel_duty(channel, duty)
    }

    fn auto(&self) -> Result<(), String> {
        self.auto()
    }
}

pub struct Session {
    root: PathBuf,
    channels: Vec<Channel>,
    handles: BTreeMap<String, Handles>,
    active: Vec<Active>,
    ec: Option<fan_ec::Ec>,
    ec_active: Option<EcActive>,
    uw: Option<Box<dyn TuxedoControl>>,
    cached_tuxedo_duties: Option<(u8, u8)>,
    tuxedo_needs_auto: bool,
    pending_tuxedo_auto: Option<Instant>,
    retry_restore: bool,
    journal: Option<Journal>,
    stop: bool,
}

impl Session {
    pub fn open() -> Result<Session, String> {
        Self::open_session(true)
    }

    pub fn open_unprivileged_only() -> Result<Session, String> {
        Self::open_session(false)
    }

    fn open_session(allow_ec: bool) -> Result<Self, String> {
        let root = sysfs();
        let (journal, entries) = Journal::open_for_session()
            .map_err(|error| format!("Could not open fan recovery file: {error}"))?;
        let candidate = match entries.first() {
            Some(Snapshot::Pwm { .. }) => Self::open_pwm_at(&root),
            Some(Snapshot::Ec { .. }) if allow_ec => Self::open_ec_at(&root),
            Some(Snapshot::Ec { .. }) => Err("EC recovery needs the privileged fan worker".into()),
            Some(Snapshot::Tuxedo) => tuxedo::open().map(|fans| Self::with_tuxedo(&root, fans)),
            None => {
                if let Ok(fans) = tuxedo::open() {
                    Ok(Self::with_tuxedo(&root, fans))
                } else {
                    Self::open_pwm_at(&root).or_else(|error| {
                        if allow_ec { Self::open_ec_at(&root) } else { Err(error) }
                    })
                }
            }
        };
        let mut session = candidate.map_err(|error| {
            if entries.is_empty() { error } else { format!("Pending fan recovery: {error}") }
        })?;
        session.recover(journal, entries)?;
        Ok(session)
    }

    fn new(root: &Path, channels: Vec<Channel>) -> Self {
        Self {
            root: root.to_owned(),
            channels,
            handles: BTreeMap::new(),
            active: Vec::new(),
            ec: None,
            ec_active: None,
            uw: None,
            cached_tuxedo_duties: None,
            tuxedo_needs_auto: false,
            pending_tuxedo_auto: None,
            retry_restore: false,
            journal: None,
            stop: false,
        }
    }

    fn with_tuxedo(root: &Path, fans: impl TuxedoControl + 'static) -> Self {
        let channels = tuxedo_channels(fans.read_duties());
        let mut session = Self::new(root, channels);
        session.cached_tuxedo_duties = Some((session.channels[0].duty, session.channels[1].duty));
        session.uw = Some(Box::new(fans));
        session
    }

    fn open_pwm_at(root: &Path) -> Result<Self, String> {
        let mut session = Self::new(root, scan_at(root));
        for channel in &session.channels {
            let Ok(pwm) = OpenOptions::new().read(true).write(true).open(&channel.pwm) else {
                continue;
            };
            let enable = match &channel.enable {
                Some(path) => match OpenOptions::new().read(true).write(true).open(path) {
                    Ok(file) => Some(file),
                    Err(_) => continue,
                },
                None => None,
            };
            session.handles.insert(channel.id.clone(), Handles { pwm, enable, original: None });
        }
        if session.handles.is_empty() {
            return Err(NO_PWM_HINT.into());
        }
        Ok(session)
    }

    fn open_ec_at(root: &Path) -> Result<Self, String> {
        let mut session = Self::new(root, scan_at(root));
        session.ec = Some(fan_ec::Ec::open()?);
        Ok(session)
    }

    fn recover(&mut self, mut journal: Journal, entries: Vec<Snapshot>) -> Result<(), String> {
        let mut errors = Vec::new();
        for entry in entries.into_iter().rev() {
            if let Err(error) = self.restore_snapshot(entry) {
                errors.push(error);
            }
        }
        if !errors.is_empty() {
            return Err(format!("Pending fan recovery: {}", errors.join("; ")));
        }
        journal.clear().map_err(|error| format!("Clear fan recovery file: {error}"))?;
        self.journal = Some(journal);
        Ok(())
    }

    fn restore_snapshot(&mut self, snapshot: Snapshot) -> Result<(), String> {
        match snapshot {
            Snapshot::Pwm { device, duty, mode } => {
                let channel = self.channels.iter()
                    .find(|channel| pwm_device(channel).is_ok_and(|path| path == device))
                    .ok_or_else(|| format!("Fan device {} is unavailable", device.display()))?;
                let handles = self.handles.get_mut(&channel.id)
                    .ok_or_else(|| format!("Fan channel {} is not writable", channel.id))?;
                restore_pwm(handles, duty, mode)
            }
            Snapshot::Ec { duty, mode } => self.restore_ec_registers(duty, mode),
            Snapshot::Tuxedo => {
                let fans = self.uw.as_ref().ok_or("TUXEDO fan control is unavailable")?;
                fans.auto()?;
                self.tuxedo_needs_auto = false;
                self.cached_tuxedo_duties = Some(fans.read_duties());
                Ok(())
            }
        }
    }

    fn save_snapshot(&mut self, snapshot: &Snapshot) -> Result<(), String> {
        if let Some(journal) = self.journal.as_mut() {
            journal.record(snapshot).map_err(|error| format!("Save fan recovery state: {error}"))?;
        }
        Ok(())
    }

    fn finish_restore(&mut self) {
        if !self.retry_restore && self.pending_tuxedo_auto.is_none() {
            if let Some(journal) = self.journal.as_mut() {
                self.retry_restore = journal.clear().is_err();
            }
        }
    }

    pub fn live_channels(&self) -> Vec<Value> {
        self.live_channels_with(true)
    }

    fn live_channels_with(&self, refresh_tuxedo: bool) -> Vec<Value> {
        let duties = self.uw.as_ref().map(|fans| {
            if !refresh_tuxedo {
                if let Some(cached) = self.cached_tuxedo_duties {
                    return cached;
                }
            }
            fans.read_duties()
        });
        self.channels
            .iter()
            .map(|channel| {
                let mut value = channel_json(channel);
                if let (Some(index), Some((d1, d2))) = (channel.tuxedo, duties) {
                    value["duty"] = json!(if index == 2 { d2 } else { d1 });
                } else if let Some(raw) = number(&channel.pwm) {
                    value["duty"] = json!(percent(raw));
                }
                value["mode"] = json!(if self.retry_restore || self.pending_tuxedo_auto.is_some() {
                    "restoring"
                } else {
                    self.active.iter().find(|active| active.id == channel.id)
                        .map_or("auto", |active| active.kind.name())
                });
                value
            })
            .collect()
    }

    pub fn report(&self, note: Option<&str>) -> Value {
        self.report_cached(note, true)
    }

    fn report_cached(&self, note: Option<&str>, refresh_tuxedo: bool) -> Value {
        let (cpu, gpu) = if let Some(fans) = &self.uw {
            let gpu = if refresh_tuxedo || (self.active.is_empty() && self.pending_tuxedo_auto.is_none()) {
                fans.gpu_temperature()
            } else {
                self.active.iter().find(|a| a.source == Source::Gpu).and_then(|a| a.temp_c)
            };
            (read_cpu_temp(&self.root), gpu)
        } else {
            let temps = chip_temps(&self.root);
            (cpu_temp(&temps), gpu_temp(&temps))
        };
        let active_channels: serde_json::Map<String, Value> = self.active.iter().map(|active| {
            let channel = self
                .channels
                .iter()
                .find(|channel| channel.id == active.id);
            (active.id.clone(), json!({
                "channel": active.id,
                "kind": active.kind.name(),
                "duty": active.applied,
                "source": active.source,
                "points": active.points,
                "temp_c": active.temp_c.or_else(|| channel
                    .and_then(|channel| channel.temp.as_ref())
                    .and_then(|path| number(path))
                    .map(|milli| milli as f64 / 1000.0)),
                "rpm": channel.and_then(|channel| channel.rpm.as_ref()).and_then(|path| number(path)),
            }))
        }).collect();
        let active = self.active.last().and_then(|active| active_channels.get(&active.id));
        let ec = self.ec_active.as_ref().map(|state| {
            json!({
                "channel": format!("ec/0x{:02X}", state.profile.duty),
                "kind": state.kind.name(),
                "duty": state.applied,
                "source": state.source,
                "temp_c": Value::Null,
                "rpm": state.profile.rpm.and_then(|offset| {
                    let bytes = self.ec.as_ref().map(|ec| ec.bytes())?;
                    Some(
                        u16::from(bytes.get(offset as usize).copied().unwrap_or(0))
                            | (u16::from(bytes.get(offset as usize + 1).copied().unwrap_or(0)) << 8),
                    )
                }),
            })
        });
        json!({
            "available": !self.channels.is_empty(),
            "channels": self.live_channels_with(refresh_tuxedo),
            "cpu_temp": cpu,
            "gpu_temp": gpu,
            "active": active,
            "active_channels": &active_channels,
            "restoring": self.retry_restore || self.pending_tuxedo_auto.is_some(),
            "restore_failed": self.retry_restore,
            "ec_ready": self.ec.is_some(),
            "ec": ec,
            "note": note.unwrap_or_default(),
        })
    }

    fn is_tuxedo_channel(&self, id: &str) -> bool {
        self.channels
            .iter()
            .any(|channel| channel.id == id && channel.tuxedo.is_some())
    }

    fn effective_duty_matches(&self, id: &str, a: u8, b: u8) -> bool {
        if self.is_tuxedo_channel(id) {
            tuxedo::raw_from_percent(a) == tuxedo::raw_from_percent(b)
        } else {
            a == b
        }
    }

    fn apply(&mut self, id: &str, duty: u8) -> Result<(), String> {
        let channel = self.channels.iter().find(|channel| channel.id == id)
            .ok_or_else(|| "Unknown fan channel".to_owned())?;
        if let Some(index) = channel.tuxedo {
            if !self.tuxedo_needs_auto {
                self.save_snapshot(&Snapshot::Tuxedo)?;
            }
            let fans = self.uw.as_ref().ok_or_else(|| "tuxedo_io handle closed".to_owned())?;
            self.tuxedo_needs_auto = true;
            self.pending_tuxedo_auto = None;
            fans.set_channel_duty(index, duty)?;
            let eff = tuxedo::percent_from_raw(tuxedo::raw_from_percent(duty));
            let cached = self.cached_tuxedo_duties.get_or_insert_with(|| fans.read_duties());
            if index == 1 {
                cached.0 = eff;
            } else {
                cached.1 = eff;
            }
            return Ok(());
        }

        let handles = self.handles.get(id).ok_or_else(|| "Fan channel is not writable".to_owned())?;
        if handles.original.is_none() {
            let original_duty = number(&channel.pwm).and_then(|raw| u8::try_from(raw).ok())
                .ok_or("Cannot read original fan duty")?;
            let original_mode = channel.enable.as_ref().map(|path| {
                number(path).ok_or("Cannot read original fan mode")
            }).transpose()?;
            let device = pwm_device(channel).map_err(|error| format!("Identify fan device: {error}"))?;
            self.save_snapshot(&Snapshot::Pwm { device, duty: original_duty, mode: original_mode })?;
            self.handles.get_mut(id).unwrap().original = Some((original_duty, original_mode));
        }
        let handles = self.handles.get_mut(id).unwrap();
        if let Some(enable) = handles.enable.as_mut() {
            if handles.original.is_some_and(|(_, mode)| mode != Some(1)) {
                put(enable, b"1").map_err(|error| format!("Failed writing pwm_enable: {error}"))?;
            }
        }
        let raw = raw_duty(duty).to_string();
        put(&mut handles.pwm, raw.as_bytes()).map_err(|error| format!("Failed writing fan PWM: {error}"))
    }

    fn restore(&mut self, id: &str) -> Result<(), String> {
        let Some(handles) = self.handles.get_mut(id) else { return Ok(()) };
        if let Some((duty, mode)) = handles.original {
            restore_pwm(handles, duty, mode)?;
            handles.original = None;
        }
        Ok(())
    }

    fn fail_safe(&mut self, reason: &str) -> Value {
        self.restore_all();
        let status = if self.retry_restore {
            "restore failed, retry pending"
        } else {
            "previous fan settings restored"
        };
        let mut report = self.report_cached(Some(&format!("{reason}: {status}")), false);
        report["error"] = report["note"].clone();
        report
    }

    pub fn restore_all(&mut self) {
        self.retry_restore = false;
        let ids: Vec<String> = self.handles.keys().cloned().collect();
        for id in ids {
            self.retry_restore |= self.restore(&id).is_err();
        }
        self.active.clear();
        self.pending_tuxedo_auto = None;
        if self.tuxedo_needs_auto {
            if let Some(fans) = self.uw.as_ref() {
                if fans.auto().is_ok() {
                    self.tuxedo_needs_auto = false;
                    self.cached_tuxedo_duties = Some(fans.read_duties());
                }
            }
        }
        self.ec_restore();
        self.retry_restore |= self.tuxedo_needs_auto;
        self.finish_restore();
    }

    fn should_defer_tuxedo_auto(&self, previous_duty: Option<u8>) -> bool {
        if self.uw.is_none() || !self.tuxedo_needs_auto {
            return false;
        }
        let Some(duty) = previous_duty else {
            return false;
        };
        let temps = chip_temps(&self.root);
        let max_temp = cpu_temp(&temps)
            .into_iter()
            .chain(self.uw.as_ref().and_then(|fans| fans.gpu_temperature()))
            .fold(0.0_f64, f64::max);
        can_defer_tuxedo_auto(duty, max_temp)
    }

    fn restore_user_auto(&mut self) -> bool {
        let deadline = Instant::now() + TUXEDO_AUTO_GRACE;
        self.tuxedo_needs_auto |= self.uw.is_some();
        let ids: Vec<String> = self.handles.keys().cloned().collect();
        for id in ids {
            self.retry_restore |= self.restore(&id).is_err();
        }
        let prev_duty = self.active.drain(..).map(|active| active.applied).min();
        self.ec_restore();
        if self.should_defer_tuxedo_auto(prev_duty) {
            self.pending_tuxedo_auto = Some(deadline);
            return false;
        }
        self.pending_tuxedo_auto = None;
        if self.tuxedo_needs_auto {
            if let Some(fans) = self.uw.as_ref() {
                if fans.auto().is_ok() {
                    self.tuxedo_needs_auto = false;
                    self.finish_restore();
                    return true;
                }
            }
        }
        self.retry_restore |= self.tuxedo_needs_auto;
        self.finish_restore();
        false
    }

    fn flush_pending_tuxedo_auto(&mut self) -> Option<Value> {
        let deadline = self.pending_tuxedo_auto?;
        if Instant::now() < deadline {
            return None;
        }
        self.pending_tuxedo_auto = None;
        if !self.active.is_empty() || !self.tuxedo_needs_auto {
            return None;
        }
        if let Some(fans) = self.uw.as_ref() {
            if fans.auto().is_ok() {
                self.tuxedo_needs_auto = false;
                let duties = fans.read_duties();
                self.cached_tuxedo_duties = Some(duties);
                self.finish_restore();
                let note = if self.retry_restore { "Fan recovery cleanup failed" } else {
                    "Restored BIOS/kernel automatic fan control"
                };
                return Some(self.report_cached(Some(note), false));
            }
        }
        self.retry_restore = true;
        Some(self.report_cached(Some("Fan restoration failed"), false))
    }

    fn temp_for(&self, source: Source) -> Option<f64> {
        // On hybrid laptops the only GPU in hwmon may be the integrated one.
        // Never silently change sensors when the discrete GPU reading is lost.
        if let (Source::Gpu, Some(fans)) = (source, &self.uw) {
            return fans.gpu_temperature();
        }
        match source {
            Source::Cpu => read_cpu_temp(&self.root),
            Source::Gpu => gpu_temp(&chip_temps(&self.root)),
        }
    }

    fn curve_target(&self, id: String, points: Vec<Point>, source: Source) -> Option<Active> {
        let temp = self.temp_for(source)?;
        Some(Active {
            id,
            applied: curve_duty(&points, temp).max(MIN_FAN_DUTY),
            points,
            source,
            kind: Kind::Curve,
            temp_c: Some(temp),
            last_assert: Instant::now(),
        })
    }

    fn software_auto_target(&self, channel: &Channel) -> Option<Active> {
        let source = match channel.tuxedo? {
            1 => Source::Cpu,
            2 => Source::Gpu,
            _ => return None,
        };
        let mut target = self.curve_target(channel.id.clone(), BALANCED.to_vec(), source)?;
        target.kind = Kind::SoftwareAuto;
        Some(target)
    }

    fn take_over(&mut self, mut target: Active) -> Value {
        // TUXEDO enables one shared table, initially with BOTH duties off.
        // Prepare the other curve before touching hardware, including when a
        // quick takeover cancels a deferred return to firmware control.
        if self.active.is_empty() && self.is_tuxedo_channel(&target.id) {
            let other = self.channels.iter().find(|c| c.id != target.id && c.tuxedo.is_some())
                .expect("TUXEDO exposes a pair");
            let Some(mut peer) = self.software_auto_target(other) else {
                return self.fail_safe("No temperature reading for the other TUXEDO fan");
            };
            if let Err(error) = self.apply(&peer.id, peer.applied) {
                return self.fail_safe(&error);
            }
            peer.last_assert = Instant::now();
            self.active.push(peer);
        }
        let previous = self.active.iter().position(|active| active.id == target.id);
        let last_assert = previous.and_then(|index| {
            let active = &self.active[index];
            (self.effective_duty_matches(&target.id, active.applied, target.applied)
                // Changing only the policy needs no synchronous WMI write.
                // Keep the previous timestamp so the next tick still reasserts it.
                && (active.last_assert.elapsed() < KEEPALIVE
                    || (self.uw.is_some() && active.kind != target.kind)))
                .then_some(active.last_assert)
        });
        target.last_assert = match last_assert {
            Some(when) => when,
            None => {
                if let Err(error) = self.apply(&target.id, target.applied) {
                    return self.fail_safe(&error);
                }
                Instant::now()
            }
        };
        if let Some(index) = previous {
            self.active.remove(index);
        }
        self.active.push(target);
        self.report_cached(None, false)
    }

    fn ec_write(&mut self, profile: &fan_ec::Profile, duty: u8) -> Result<(), String> {
        let ec = self
            .ec
            .as_mut()
            .ok_or_else(|| "EC channel is not open".to_owned())?;
        if let Some(offset) = profile.mode {
            ec.put(offset, profile.manual)?;
        }
        ec.put(profile.duty, profile.raw(duty))
    }

    fn ec_take_over(
        &mut self,
        profile: fan_ec::Profile,
        points: Vec<Point>,
        source: Source,
        duty: Option<u8>,
    ) -> Value {
        if let Err(error) = profile.check() {
            return self.report(Some(&error));
        }
        let points = normalize(points);
        let kind = if points.len() >= 2 {
            Kind::Curve
        } else {
            Kind::Manual
        };
        let target = match kind {
            Kind::Curve | Kind::SoftwareAuto => {
                let Some(temp) = self.temp_for(source) else {
                    return self.fail_safe("No temperature reading available for EC curve");
                };
                curve_duty(&points, temp)
            }
            Kind::Manual => duty.unwrap_or(60).min(100),
        }.max(MIN_FAN_DUTY);
        let (original_duty, original_mode) = if let Some(state) = &self.ec_active {
            if state.profile.duty != profile.duty || state.profile.mode != profile.mode {
                return self.report(Some("Restore EC before changing register offsets"));
            }
            (state.original_duty, state.original_mode)
        } else if let Some(ec) = self.ec.as_mut() {
            if let Err(error) = ec.reload() {
                return self.report(Some(&error));
            }
            (ec.get(profile.duty), profile.mode.map(|offset| ec.get(offset)))
        } else {
            return self.report(Some("EC channel is not open"));
        };
        if self.ec_active.is_none() {
            let snapshot = Snapshot::Ec {
                duty: (profile.duty, original_duty),
                mode: profile.mode.zip(original_mode),
            };
            if let Err(error) = self.save_snapshot(&snapshot) {
                return self.report(Some(&error));
            }
        }
        self.ec_active = Some(EcActive {
            profile: profile.clone(),
            points,
            source,
            kind,
            applied: target,
            original_duty,
            original_mode,
            last_assert: Instant::now(),
        });
        if let Err(error) = self.ec_write(&profile, target) {
            return self.fail_safe(&error);
        }
        self.report(None)
    }

    fn restore_ec_registers(&mut self, duty: (u8, u8), mode: Option<(u8, u8)>) -> Result<(), String> {
        let ec = self.ec.as_mut().ok_or("EC channel is not open")?;
        let duty_result = ec.put(duty.0, duty.1);
        let mode_result = mode.map(|(offset, original)| ec.put(offset, original)).transpose();
        duty_result.and(mode_result.map(|_| ()))
    }

    fn ec_restore(&mut self) {
        let Some(state) = self.ec_active.as_ref() else { return };
        let duty = (state.profile.duty, state.original_duty);
        let mode = state.profile.mode.zip(state.original_mode);
        if self.restore_ec_registers(duty, mode).is_ok() {
            self.ec_active = None;
        } else {
            self.retry_restore = true;
        }
    }

    pub fn handle(&mut self, request: Request) -> Value {
        if self.retry_restore && !matches!(request, Request::FanStop) {
            return self.fail_safe("Retrying fan restoration");
        }
        match request {
            Request::FanStatus => {
                if let Some(fans) = self.uw.as_ref() {
                    self.cached_tuxedo_duties = Some(fans.read_duties());
                }
                self.report_cached(None, false)
            }
            Request::FanRestore | Request::FanCurve { enabled: false, .. } => {
                let refreshed = self.restore_user_auto();
                if self.retry_restore {
                    return self.report_cached(Some("Fan restoration failed"), false);
                }
                if self.pending_tuxedo_auto.is_some() {
                    return self.report_cached(Some("Returning both fans to BIOS control"), false);
                }
                if refreshed {
                    if let Some(fans) = self.uw.as_ref() {
                        self.cached_tuxedo_duties = Some(fans.read_duties());
                    }
                }
                self.report_cached(Some("Restored BIOS/kernel automatic fan control"), false)
            }
            Request::FanCurve {
                channel,
                points,
                source,
                enabled: true,
            } => {
                let points = normalize(points);
                if points.len() < 2 {
                    return self.report_cached(Some("Fan curve needs at least 2 points"), false);
                }
                let Some(target) = self.curve_target(channel, points, source) else {
                    return self.fail_safe("No temperature reading available");
                };
                self.take_over(target)
            }
            Request::FanSoftwareAuto { channel } => {
                let Some(fan) = self.channels.iter().find(|c| c.id == channel && c.tuxedo.is_some()) else {
                    let mut report = self.report_cached(None, false);
                    report["error"] = json!("Software Auto requires a TUXEDO fan channel");
                    return report;
                };
                let Some(target) = self.software_auto_target(fan) else {
                    return self.fail_safe("No temperature reading available for Software Auto");
                };
                self.take_over(target)
            }
            Request::FanManual { channel, duty } => self.take_over(Active {
                id: channel,
                points: Vec::new(),
                source: Source::Cpu,
                kind: Kind::Manual,
                temp_c: None,
                applied: duty.clamp(MIN_FAN_DUTY, 100),
                last_assert: Instant::now(),
            }),
            Request::FanEcDump => match self.ec.as_mut() {
                Some(ec) => fan_ec::dump(ec),
                None => self.report(Some("EC channel is not open")),
            },
            Request::FanEcApply {
                points,
                source,
                duty,
            } => match read_root_ec_profile() {
                Ok(profile) => self.ec_take_over(profile, points, source, duty),
                Err(error) => self.report(Some(&error)),
            },
            Request::FanEcRestore => {
                if self.ec.is_some() {
                    self.ec_restore();
                    self.finish_restore();
                }
                if self.retry_restore {
                    return self.report_cached(Some("Fan restoration failed"), false);
                }
                self.report(Some("Restored EC fan registers"))
            }
            Request::FanStop => {
                self.restore_all();
                self.stop = true;
                if self.retry_restore {
                    return self.report_cached(Some("Fan restoration failed"), false);
                }
                self.report(Some("Fan session stopped and restored"))
            }
        }
    }

    pub fn tick(&mut self) -> Option<Value> {
        self.tick_except(|_| false)
    }

    fn tick_except(&mut self, mut superseded: impl FnMut(&str) -> bool) -> Option<Value> {
        if self.retry_restore {
            self.restore_all();
            return (!self.retry_restore).then(|| self.report_cached(Some("Recovered previous fan settings"), false));
        }
        let mut update = None;

        let mut report_changed = false;
        for (index, active) in self.active.clone().into_iter().enumerate() {
            if superseded(&active.id) {
                continue;
            }
            let next = if matches!(active.kind, Kind::Curve | Kind::SoftwareAuto) {
                let Some(temp) = self.temp_for(active.source) else {
                    return Some(self.fail_safe("Fan curve lost temperature reading"));
                };
                report_changed |= active.temp_c != Some(temp)
                    && active.source == Source::Gpu && self.uw.is_some();
                self.active[index].temp_c = Some(temp);
                let target = curve_duty(&active.points, temp).max(MIN_FAN_DUTY);
                step_towards(active.applied, target)
            } else {
                None
            };
            // A sensor read may itself have blocked while a mode edit arrived.
            if (next.is_some() || active.last_assert.elapsed() >= KEEPALIVE)
                && !superseded(&active.id)
            {
                let duty = next.unwrap_or(active.applied);
                if let Err(error) = self.apply(&active.id, duty) {
                    return Some(self.fail_safe(&error));
                }
                self.active[index].applied = duty;
                self.active[index].last_assert = Instant::now();
                report_changed |= next.is_some();
            }
        }
        if report_changed {
            update = Some(self.report_cached(None, false));
        }

        if let Some(state) = self.ec_active.clone() {
            match state.kind {
                Kind::Curve | Kind::SoftwareAuto => {
                    if let Some(temp) = self.temp_for(state.source) {
                        if let Some(next) =
                            step_towards(state.applied, curve_duty(&state.points, temp).max(MIN_FAN_DUTY))
                        {
                            if let Err(error) = self.ec_write(&state.profile, next) {
                                return Some(self.fail_safe(&error));
                            }
                            if let Some(state) = self.ec_active.as_mut() {
                                state.applied = next;
                                state.last_assert = Instant::now();
                            }
                            update = Some(self.report(None));
                        }
                    } else {
                        return Some(self.fail_safe("Fan curve lost temperature reading"));
                    }
                }
                Kind::Manual => {
                    if state.last_assert.elapsed() >= KEEPALIVE {
                        if let Err(error) = self.ec_write(&state.profile, state.applied) {
                            return Some(self.fail_safe(&error));
                        }
                        if let Some(state) = self.ec_active.as_mut() {
                            state.last_assert = Instant::now();
                        }
                    }
                }
            }
        }

        update
    }

    pub fn run(
        mut self,
        requests: Receiver<Request>,
        reply: impl Fn(Value) -> io::Result<()>,
    ) -> io::Result<()> {
        reply(self.report_cached(Some("Fan session ready"), false))?;
        let mut last_tick = Instant::now();
        let mut pending: Vec<Request> = Vec::new();
        loop {
            if pending.is_empty() {
                let tick_wait = TICK.saturating_sub(last_tick.elapsed());
                let wait = match self.pending_tuxedo_auto {
                    Some(deadline) => tick_wait.min(deadline.saturating_duration_since(Instant::now())),
                    None => tick_wait,
                };
                match requests.recv_timeout(wait) {
                    Ok(req) => pending.push(req),
                    Err(RecvTimeoutError::Timeout) => {}
                    Err(RecvTimeoutError::Disconnected) => break,
                }
            }
            while let Ok(next) = requests.try_recv() {
                pending.push(next);
            }
            let batch = coalesce_requests(std::mem::take(&mut pending));
            let mut batch_iter = batch.into_iter();
            while let Some(request) = batch_iter.next() {
                let keep_reply = matches!(request, Request::FanEcDump);
                let was_idle = self.active.is_empty() && self.ec_active.is_none();
                let data = self.handle(request);
                if was_idle && (!self.active.is_empty() || self.ec_active.is_some()) {
                    last_tick = Instant::now();
                }
                if self.stop {
                    reply(data)?;
                    break;
                }
                while let Ok(next) = requests.try_recv() {
                    pending.push(next);
                }
                // Skip broadcasting a stale state when a newer mode/curve command
                // already queued while EC/WMI hardware I/O was blocking.
                let superseded = !keep_reply && pending.iter().any(is_mode_request);
                if !superseded || data.get("error").is_some() || data["restore_failed"] == true {
                    reply(data)?;
                }
                if !pending.is_empty() {
                    let mut rest: Vec<Request> = batch_iter.collect();
                    rest.append(&mut pending);
                    pending = rest;
                    break;
                }
            }
            if self.stop {
                break;
            }
            if !pending.iter().any(is_mode_request) {
                if let Some(data) = self.flush_pending_tuxedo_auto() {
                    reply(data)?;
                }
            }
            // Recheck between slow WMI operations. Skip stale writes only on
            // the affected channel, unless the request restores the entire pair.
            if last_tick.elapsed() >= TICK {
                let update = self.tick_except(|id| {
                    pending.extend(requests.try_iter());
                    pending.iter().any(|req| {
                        is_mode_request(req) && request_channel(req).is_none_or(|ch| ch == id)
                    })
                });
                if let Some(data) = update {
                    if !pending.iter().any(is_mode_request) || data.get("error").is_some() {
                        reply(data)?;
                    }
                }
                last_tick = Instant::now();
            }
        }
        self.restore_all();
        Ok(())
    }

    pub fn serve(mut self, socket: &Path) -> io::Result<()> {
        if let Some(parent) = socket.parent() {
            fs::create_dir_all(parent)?;
            let _ = fs::set_permissions(parent, fs::Permissions::from_mode(0o755));
        }
        if socket.exists() {
            if UnixStream::connect(socket).is_ok() {
                return Err(io::Error::new(
                    io::ErrorKind::AlreadyExists,
                    "Fan daemon is already running",
                ));
            }
            let _ = fs::remove_file(socket);
        }
        let listener = UnixListener::bind(socket)?;
        let allowed_uid = if unsafe { libc::geteuid() } == 0 {
            std::env::var("PKEXEC_UID")
                .ok()
                .and_then(|v| v.parse::<libc::uid_t>().ok())
                .filter(|&uid| uid != 0)
        } else {
            None
        };
        if let Some(uid) = allowed_uid {
            let gid = unsafe {
                let entry = libc::getpwuid(uid);
                if entry.is_null() {
                    u32::MAX as libc::gid_t
                } else {
                    (*entry).pw_gid
                }
            };
            if let Ok(c_path) = std::ffi::CString::new(socket.to_string_lossy().as_bytes()) {
                let _ = unsafe { libc::chown(c_path.as_ptr(), uid, gid) };
            }
        }
        let _ = fs::set_permissions(socket, fs::Permissions::from_mode(0o600));

        let (sender, requests) = mpsc::channel::<(Request, Sender<Value>)>();
        let expected_uid = allowed_uid.unwrap_or_else(|| unsafe { libc::geteuid() });
        thread::spawn(move || {
            for stream in listener.incoming().flatten() {
                if !peer_authorized(&stream, expected_uid) {
                    continue;
                }
                let _ = stream.set_read_timeout(Some(Duration::from_secs(6)));
                let mut reader = BufReader::new(match stream.try_clone() {
                    Ok(handle) => handle,
                    Err(_) => continue,
                });
                let bytes = match linux::request_line(&mut reader) {
                    Ok(Some(bytes)) => bytes,
                    Ok(None) => continue,
                    Err(error) => {
                        let _ = writeln!(
                            &mut &stream,
                            "{}",
                            json!({ "error": format!("Invalid fan request: {error}") })
                        );
                        continue;
                    }
                };
                let line = String::from_utf8_lossy(&bytes);
                let request = match serde_json::from_str::<Request>(line.trim()) {
                    Ok(request) => request,
                    Err(error) => {
                        let _ = writeln!(
                            &mut &stream,
                            "{}",
                            json!({ "error": format!("Invalid fan request: {error}") })
                        );
                        continue;
                    }
                };
                let (answer, reply) = mpsc::channel();
                if sender.send((request, answer)).is_err() {
                    break;
                }
                let data = reply
                    .recv_timeout(Duration::from_secs(6))
                    .unwrap_or_else(|_| json!({ "error": "Fan daemon timed out" }));
                let _ = writeln!(&mut &stream, "{data}");
            }
        });

        loop {
            let wait = match self.pending_tuxedo_auto {
                Some(deadline) => TICK.min(deadline.saturating_duration_since(Instant::now())),
                None => TICK,
            };
            match requests.recv_timeout(wait) {
                Ok((request, reply)) => {
                    let data = self.handle(request);
                    let _ = reply.send(data);
                    let _ = self.flush_pending_tuxedo_auto();
                    // Busy clients reset recv_timeout; keep the keepalive going.
                    let _ = self.tick();
                }
                Err(RecvTimeoutError::Timeout) => {
                    let _ = self.flush_pending_tuxedo_auto();
                    self.tick();
                }
                Err(RecvTimeoutError::Disconnected) => break,
            }
            if self.stop {
                break;
            }
        }
        self.restore_all();
        let _ = fs::remove_file(socket);
        Ok(())
    }
}

pub fn serve_default() -> io::Result<()> {
    let session = Session::open().map_err(io::Error::other)?;
    session.serve(Path::new(SOCKET))
}

pub fn ask(request: &Value) -> Result<Value, String> {
    ask_at(Path::new(SOCKET), request)
}

pub fn ask_at(socket: &Path, request: &Value) -> Result<Value, String> {
    let mut stream =
        UnixStream::connect(socket).map_err(|error| format!("Fan daemon not running ({error})"))?;
    stream
        .set_read_timeout(Some(Duration::from_secs(8)))
        .map_err(|error| error.to_string())?;
    stream
        .write_all(format!("{request}\n").as_bytes())
        .map_err(|error| error.to_string())?;
    use std::io::{BufRead, Read};
    const MAX_REPLY: u64 = 65_536;
    let mut reader = BufReader::new(stream).take(MAX_REPLY + 1);
    let mut text = String::new();
    let n = reader
        .read_line(&mut text)
        .map_err(|error| error.to_string())?;
    if n == 0 {
        return Err("Fan daemon closed connection without reply".to_owned());
    }
    if text.len() as u64 > MAX_REPLY || !text.ends_with('\n') {
        return Err("Fan daemon reply exceeded size limit".to_owned());
    }
    serde_json::from_str(&text).map_err(|error| format!("Failed parsing fan reply: {error}"))
}

pub fn profile_path() -> Option<PathBuf> {
    let preferred = linux::config_dir().join("fan-ec");
    if preferred.exists() {
        return Some(preferred);
    }
    let legacy = linux::legacy_config_dir().join("fan-ec");
    if legacy.exists() {
        return Some(legacy);
    }
    Some(preferred)
}

pub fn read_profile_text() -> Option<String> {
    let text = fs::read_to_string(profile_path()?).ok()?;
    let text = text.trim().to_owned();
    (!text.is_empty()).then_some(text)
}

pub fn write_profile_text(text: &str) -> Result<(), String> {
    let path = linux::config_dir().join("fan-ec");
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).map_err(|error| error.to_string())?;
    }
    fs::write(&path, format!("{}\n", text.trim())).map_err(|error| error.to_string())
}

pub fn parse_profile(text: &str) -> Result<fan_ec::Profile, String> {
    let parts: Vec<&str> = text.split(',').map(str::trim).collect();
    let byte = |index: usize, label: &str| -> Result<Option<u8>, String> {
        match parts.get(index).copied().unwrap_or_default() {
            "" => Ok(None),
            raw => u8::from_str_radix(raw.trim_start_matches("0x").trim_start_matches("0X"), 16)
                .map(Some)
                .map_err(|_| format!("{label} is not a hex byte: {raw}")),
        }
    };
    let duty = byte(0, "Duty offset")?.ok_or("Missing duty register offset")?;
    let max = match parts.get(5).copied().unwrap_or_default() {
        "" => 255,
        raw => u16::from_str_radix(raw.trim_start_matches("0x"), 16)
            .map_err(|_| format!("Max is not hex: {raw}"))?
            .clamp(1, 255),
    };
    let profile = fan_ec::Profile {
        duty,
        mode: byte(1, "Mode offset")?,
        manual: byte(2, "Manual value")?.unwrap_or(1),
        auto: byte(3, "Auto value")?.unwrap_or(2),
        rpm: byte(4, "RPM offset")?,
        max,
    };
    profile.check()?;
    Ok(profile)
}

#[allow(dead_code)]
fn profile_or_hint() -> Result<fan_ec::Profile, String> {
    let text = read_profile_text()
        .ok_or("No EC offsets configured; calibrate EC registers first (e.g. 2C,,1,0,2E,FF)")?;
    parse_profile(&text)
}

fn helper() -> Result<PathBuf, String> {
    std::env::current_exe().map_err(|error| format!("Cannot locate helper executable: {error}"))
}

pub fn parse_points(spec: &str) -> Result<Vec<Point>, String> {
    let mut points = Vec::new();
    for item in spec.split(',').filter(|item| !item.trim().is_empty()) {
        let (c, duty) = item
            .split_once(':')
            .ok_or_else(|| format!("Expected temp:duty pair, got {item}"))?;
        points.push(Point {
            c: c.trim()
                .parse::<i32>()
                .map_err(|_| format!("Invalid temp: {c}"))?,
            duty: duty
                .trim()
                .parse::<i32>()
                .map_err(|_| format!("Invalid duty: {duty}"))?,
        });
    }
    if points.len() < 2 {
        return Err("Curve needs at least 2 points".to_owned());
    }
    Ok(normalize(points))
}

fn first_channel(status: &Value) -> Option<String> {
    status["channels"]
        .as_array()
        .and_then(|channels| channels.first())
        .and_then(|channel| channel["id"].as_str())
        .map(str::to_owned)
}

fn peer_authorized(stream: &UnixStream, expected_uid: libc::uid_t) -> bool {
    let mut cred: libc::ucred = unsafe { std::mem::zeroed() };
    let mut len = std::mem::size_of::<libc::ucred>() as libc::socklen_t;
    let rc = unsafe {
        libc::getsockopt(
            stream.as_raw_fd(),
            libc::SOL_SOCKET,
            libc::SO_PEERCRED,
            &mut cred as *mut _ as *mut libc::c_void,
            &mut len,
        )
    };
    rc == 0 && (cred.uid == 0 || cred.uid == expected_uid)
}

fn read_root_ec_profile() -> Result<fan_ec::Profile, String> {
    use std::io::Read;
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW)
        .open(ROOT_EC_PROFILE)
        .map_err(|_| {
            format!(
                "EC profile must be configured in root-owned {ROOT_EC_PROFILE} (e.g. 2C,,1,0,2E,FF)"
            )
        })?;
    let meta = file.metadata().map_err(|e| e.to_string())?;
    if !meta.is_file() || meta.uid() != 0 || (meta.mode() & 0o022) != 0 {
        return Err(format!(
            "{ROOT_EC_PROFILE} must be a regular root-owned file not writable by group/others"
        ));
    }
    let mut buf = String::new();
    file.take(4096)
        .read_to_string(&mut buf)
        .map_err(|e| format!("Failed reading {ROOT_EC_PROFILE}: {e}"))?;
    let text = buf.trim();
    if text.is_empty() {
        return Err(format!("{ROOT_EC_PROFILE} is empty"));
    }
    parse_profile(text)
}

pub fn cli_set(percent: u8) -> Result<Value, String> {
    let duty = percent.min(100);
    let status = status();
    let request = match first_channel(&status) {
        Some(channel) => json!({"action": "fan_manual", "channel": channel, "duty": duty}),
        None => json!({
            "action": "fan_ec_apply",
            "duty": duty,
        }),
    };
    ensure_daemon(&helper()?)?;
    ask(&request)
}

pub fn cli_curve(spec: &str, source: &str) -> Result<Value, String> {
    let points = parse_points(spec)?;
    let source = if source.eq_ignore_ascii_case("gpu") {
        Source::Gpu
    } else {
        Source::Cpu
    };
    let status = status();
    let request = match first_channel(&status) {
        Some(channel) => json!({
            "action": "fan_curve",
            "channel": channel,
            "points": points,
            "source": source,
            "enabled": true,
        }),
        None => json!({
            "action": "fan_ec_apply",
            "points": points,
            "source": source,
        }),
    };
    ensure_daemon(&helper()?)?;
    ask(&request)
}

pub fn cli_auto() -> Result<Value, String> {
    let request = if first_channel(&status()).is_some() {
        json!({"action": "fan_restore"})
    } else {
        json!({"action": "fan_ec_restore"})
    };
    if UnixStream::connect(SOCKET).is_err() {
        if !privileged_recovery_pending() {
            return Ok(json!({"ok": true, "note": "Fan daemon not running; firmware controls fans"}));
        }
        ensure_daemon(&helper()?)?;
    }
    let restored = ask(&request)?;
    let _ = ask(&json!({"action": "fan_stop"}));
    Ok(restored)
}

pub fn ensure_daemon(helper: &Path) -> Result<(), String> {
    if UnixStream::connect(SOCKET).is_ok() {
        return Ok(());
    }
    let pkexec = linux::find_bin("pkexec", &["/usr/bin", "/bin", "/usr/local/bin"], true)
        .ok_or_else(|| "pkexec not found; install 'pkexec' or 'policykit-1'".to_owned())?;
    let mut child = std::process::Command::new(pkexec)
        .args(["--disable-internal-agent"])
        .arg(helper)
        .arg("--fan-daemon")
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null())
        .spawn()
        .map_err(|error| format!("Cannot launch fan daemon: {error}"))?;
    for _ in 0..40 {
        thread::sleep(Duration::from_millis(250));
        if UnixStream::connect(SOCKET).is_ok() {
            return Ok(());
        }
        if let Ok(Some(status)) = child.try_wait() {
            return Err(match status.code() {
                Some(126) => "System authorization cancelled".to_owned(),
                Some(77) => "Insufficient permissions for fan control".to_owned(),
                code => format!("Fan daemon failed (exit {code:?})"),
            });
        }
    }
    Err("Fan daemon did not become ready within 10s".to_owned())
}

fn can_defer_tuxedo_auto(previous_duty: u8, max_temp_c: f64) -> bool {
    !(max_temp_c >= AUTO_GRACE_MAX_TEMP_C && previous_duty < AUTO_GRACE_MIN_DUTY)
}

fn is_mode_request(req: &Request) -> bool {
    matches!(
        req,
        Request::FanCurve { .. }
            | Request::FanSoftwareAuto { .. }
            | Request::FanManual { .. }
            | Request::FanRestore
            | Request::FanStop
    )
}

fn req_group(req: &Request) -> Option<u8> {
    match req {
        Request::FanSoftwareAuto { .. } | Request::FanCurve { .. }
        | Request::FanManual { .. } | Request::FanRestore => Some(1),
        Request::FanEcApply { .. } | Request::FanEcRestore => Some(2),
        Request::FanEcDump => Some(3),
        Request::FanStatus => Some(4),
        Request::FanStop => None,
    }
}

fn request_channel(request: &Request) -> Option<&str> {
    match request {
        Request::FanSoftwareAuto { channel }
        | Request::FanCurve { channel, enabled: true, .. }
        | Request::FanManual { channel, .. } => Some(channel),
        _ => None,
    }
}

/// Collapse superseded queued requests so slow EC/WMI writes never pile up behind
/// rapid curve edits and stall switching back to Manual or Auto (BIOS).
fn coalesce_requests(batch: Vec<Request>) -> Vec<Request> {
    let mut kept: Vec<Request> = Vec::with_capacity(batch.len());
    for req in batch {
        if matches!(req, Request::FanStop) {
            return vec![Request::FanStop];
        }
        if matches!(req, Request::FanRestore | Request::FanCurve { enabled: false, .. }) {
            kept.retain(|prev| !matches!(req_group(prev), Some(1 | 2 | 4)));
        } else if let Some(channel) = request_channel(&req) {
            kept.retain(|prev| request_channel(prev) != Some(channel));
        } else if let Some(group) = req_group(&req) {
            kept.retain(|prev| req_group(prev) != Some(group));
        }
        kept.push(req);
    }
    if kept.iter().any(|r| matches!(req_group(r), Some(1 | 2))) {
        kept.retain(|r| !matches!(r, Request::FanStatus));
    }
    kept
}

impl Drop for Session {
    fn drop(&mut self) {
        self.restore_all();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn keepalive_beats_the_firmware_curve() {
        // The EC curve regains control within ~2s, so manual duty must be
        // re-written at least every 1.5s. A tick that lands just short of the
        // deadline is followed by one a full TICK later, so the worst-case
        // physical gap is KEEPALIVE + TICK.
        assert!(KEEPALIVE <= Duration::from_millis(1_500));
        assert!(KEEPALIVE <= TICK);
        assert!(KEEPALIVE + TICK <= Duration::from_millis(1_500));
    }

    #[test]
    fn curve_step_respects_deadband_and_step() {
        assert_eq!(step_towards(40, 41), None);
        assert_eq!(step_towards(40, 60), Some(48));
        assert_eq!(step_towards(60, 40), Some(52));
        assert_eq!(step_towards(97, 100), Some(100));
    }

    #[test]
    fn hwmon_percent_raw_round_trip() {
        assert_eq!(raw_duty(0), 0);
        assert_eq!(raw_duty(100), 255);
        assert_eq!(percent(255), 100);
        assert_eq!(percent(128), 50);
    }

    #[test]
    fn fan_ec_apply_does_not_accept_wire_profile() {
        let req: Request = serde_json::from_str(
            r#"{"action":"fan_ec_apply","profile":{"duty":44},"duty":50}"#,
        )
        .unwrap();
        assert!(matches!(req, Request::FanEcApply { duty: Some(50), .. }));
    }

    #[test]
    fn coalesce_requests_collapses_curve_burst_and_keeps_latest_mode() {
        let curve = |d: i32| Request::FanCurve {
            channel: "tuxedo/fan1".into(),
            points: vec![Point { c: 30, duty: d }, Point { c: 80, duty: 100 }],
            source: Source::Cpu,
            enabled: true,
        };

        // Burst of curves followed by FanRestore collapses directly to FanRestore.
        let mut burst: Vec<Request> = (0..50).map(curve).collect();
        burst.push(Request::FanStatus);
        burst.push(Request::FanRestore);
        let res = coalesce_requests(burst);
        assert_eq!(res.len(), 1);
        assert!(matches!(res[0], Request::FanRestore));

        // Burst of curves followed by Manual collapses to the latest Manual.
        let res = coalesce_requests(vec![
            curve(30),
            curve(40),
            Request::FanManual { channel: "tuxedo/fan1".into(), duty: 35 },
            Request::FanManual { channel: "tuxedo/fan1".into(), duty: 60 },
        ]);
        assert_eq!(res.len(), 1);
        assert!(matches!(res[0], Request::FanManual { duty: 60, .. }));

        // FanEcDump is preserved alongside a fan restore, while redundant FanStatus drops.
        let res = coalesce_requests(vec![
            Request::FanEcDump,
            curve(45),
            Request::FanStatus,
            Request::FanRestore,
        ]);
        assert_eq!(res.len(), 2);
        assert!(matches!(res[0], Request::FanEcDump));
        assert!(matches!(res[1], Request::FanRestore));

        // Multiple FanStatus collapse to one; FanStop supersedes everything.
        let res = coalesce_requests(vec![Request::FanStatus, Request::FanStatus]);
        assert_eq!(res.len(), 1);
        assert!(matches!(res[0], Request::FanStatus));

        let res = coalesce_requests(vec![curve(50), Request::FanStop, Request::FanRestore]);
        assert_eq!(res.len(), 1);
        assert!(matches!(res[0], Request::FanStop));
    }

    #[test]
    fn session_run_coalesces_burst_to_final_restore() {
        let dir = std::env::temp_dir().join(format!("revo-fan-test-{}", std::process::id()));
        let hwmon = dir.join("hwmon0");
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&hwmon).unwrap();
        fs::write(hwmon.join("name"), "k10temp\n").unwrap();
        fs::write(hwmon.join("pwm1"), "128\n").unwrap();
        fs::write(hwmon.join("pwm1_enable"), "2\n").unwrap();
        fs::write(hwmon.join("temp1_input"), "60000\n").unwrap();

        let session = Session::open_pwm_at(&dir).unwrap();
        let (tx, rx) = mpsc::channel();
        for d in 20..70 {
            tx.send(Request::FanCurve {
                channel: "hwmon0/pwm1".into(),
                points: vec![Point { c: 30, duty: d }, Point { c: 80, duty: 100 }],
                source: Source::Cpu,
                enabled: true,
            })
            .unwrap();
        }
        tx.send(Request::FanRestore).unwrap();
        tx.send(Request::FanStop).unwrap();
        drop(tx);

        let replies = std::sync::Mutex::new(Vec::<Value>::new());
        session
            .run(rx, |v| {
                replies.lock().unwrap().push(v);
                Ok(())
            })
            .unwrap();

        let replies = replies.into_inner().unwrap();
        // Ready + single coalesced FanStop (never replayed 50 intermediate curves).
        assert_eq!(replies.len(), 2);
        assert!(replies.last().unwrap()["active"].is_null());
        assert_eq!(fs::read_to_string(hwmon.join("pwm1_enable")).unwrap().trim(), "2");
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn defer_tuxedo_auto_respects_thermal_guard() {
        assert!(can_defer_tuxedo_auto(45, 55.0));
        assert!(can_defer_tuxedo_auto(70, 82.0));
        assert!(!can_defer_tuxedo_auto(30, 75.0));
        assert!(!can_defer_tuxedo_auto(59, 85.0));
    }

    #[test]
    fn manual_curve_same_duty_switch_updates_kind_without_rewrite() {
        let dir = std::env::temp_dir().join(format!("revo-fan-fastswitch-{}", std::process::id()));
        let hwmon = dir.join("hwmon0");
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&hwmon).unwrap();
        fs::write(hwmon.join("name"), "k10temp\n").unwrap();
        fs::write(hwmon.join("pwm1"), "128\n").unwrap();
        fs::write(hwmon.join("pwm1_enable"), "2\n").unwrap();
        fs::write(hwmon.join("temp1_input"), "60000\n").unwrap();

        let mut session = Session::open_pwm_at(&dir).unwrap();
        let rep = session.handle(Request::FanManual {
            channel: "hwmon0/pwm1".into(),
            duty: 60,
        });
        assert_eq!(rep["active"]["kind"], "manual");
        assert_eq!(rep["active"]["duty"], 60);

        // Overwrite pwm1 to a sentinel to prove the same-duty Manual -> Curve switch skips I/O.
        fs::write(hwmon.join("pwm1"), "111\n").unwrap();
        let rep = session.handle(Request::FanCurve {
            channel: "hwmon0/pwm1".into(),
            points: vec![Point { c: 30, duty: 60 }, Point { c: 80, duty: 60 }],
            source: Source::Cpu,
            enabled: true,
        });
        assert_eq!(rep["active"]["kind"], "curve");
        assert_eq!(rep["active"]["duty"], 60);
        assert_eq!(fs::read_to_string(hwmon.join("pwm1")).unwrap().trim(), "111");

        // Once KEEPALIVE elapses in Curve mode at constant temp, tick() re-asserts pwm1.
        session.active.last_mut().unwrap().last_assert = Instant::now() - KEEPALIVE - Duration::from_millis(10);
        assert!(session.tick().is_none());
        assert_eq!(fs::read_to_string(hwmon.join("pwm1")).unwrap().trim(), raw_duty(60).to_string());

        session.restore_all();
        let _ = fs::remove_dir_all(&dir);
    }

    pub(super) fn mock_session(name: &str) -> (Session, PathBuf) {
        let dir = std::env::temp_dir().join(format!("revo-{name}-{}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        let hw = dir.join("hwmon0");
        fs::create_dir(&hw).unwrap();
        for (file, value) in [
            ("name", "k10temp"), ("pwm1", "128"),
            ("pwm1_enable", "2"), ("temp1_input", "60000"),
        ] {
            fs::write(hw.join(file), value).unwrap();
        }
        (Session::open_pwm_at(&dir).unwrap(), hw)
    }

    #[test]
    fn new_session_recovers_pwm_after_original_session_is_lost() {
        let (mut first, hw) = mock_session("reopen");
        let journal_path = first.root.join("recovery");
        first.journal = Some(Journal::open(&journal_path).unwrap().0);
        let channel = "hwmon0/pwm1";
        first.handle(Request::FanManual { channel: channel.into(), duty: 0 });
        assert_eq!(fs::read_to_string(hw.join("pwm1_enable")).unwrap(), "1");
        assert_eq!(fs::read_to_string(hw.join("pwm1")).unwrap(), raw_duty(MIN_FAN_DUTY).to_string());

        // Discard the first session's volatile state without running its hardware cleanup.
        drop(first.journal.take());
        first.handles.clear();
        drop(first);
        OpenOptions::new().append(true).open(&journal_path).unwrap().write_all(b"{").unwrap();
        let mut reopened = Session::open_pwm_at(hw.parent().unwrap()).unwrap();
        let (journal, entries) = Journal::open(&journal_path).unwrap();
        reopened.recover(journal, entries).unwrap();
        assert_eq!(fs::read_to_string(hw.join("pwm1_enable")).unwrap(), "2");
        assert_eq!(fs::read_to_string(hw.join("pwm1")).unwrap(), "128");
        assert_eq!(fs::metadata(&journal_path).unwrap().len(), 0);
        drop(reopened);
        fs::remove_dir_all(hw.parent().unwrap()).unwrap();
    }

    #[test]
    fn new_session_recovers_original_ec_registers() {
        let (mut first, hw) = mock_session("ec-reopen");
        let journal_path = first.root.join("recovery");
        first.journal = Some(Journal::open(&journal_path).unwrap().0);
        let path = hw.join("ec");
        let mut original = [0u8; 256];
        original[1] = 2;
        original[2] = 77;
        fs::write(&path, original).unwrap();
        let open_ec = || fan_ec::Ec::mock(OpenOptions::new().read(true).write(true).open(&path).unwrap());
        first.ec = Some(open_ec());
        let profile: fan_ec::Profile = serde_json::from_str(r#"{"mode":1,"duty":2}"#).unwrap();
        first.ec_take_over(profile.clone(), vec![], Source::Cpu, Some(0));
        assert_eq!(fs::read(&path).unwrap()[2], profile.raw(MIN_FAN_DUTY));
        first.ec_take_over(profile, vec![], Source::Cpu, Some(60));
        assert_ne!(fs::read(&path).unwrap(), original);
        drop(first.journal.take());
        first.ec_active = None;
        drop(first);
        let (journal, entries) = Journal::open(&journal_path).unwrap();
        let mut reopened = Session::new(hw.parent().unwrap(), Vec::new());
        reopened.ec = Some(open_ec());
        reopened.recover(journal, entries).unwrap();
        assert_eq!(fs::read(&path).unwrap(), original);
        drop(reopened);
        fs::remove_dir_all(hw.parent().unwrap()).unwrap();
    }

    #[test]
    fn queued_fan_updates_keep_both_channels_independent() {
        let (session, hw) = mock_session("both");
        drop(session);
        fs::write(hw.join("pwm2"), "140").unwrap();
        fs::write(hw.join("pwm2_enable"), "2").unwrap();
        let mut session = Session::open_pwm_at(hw.parent().unwrap()).unwrap();
        for req in coalesce_requests(vec![
            Request::FanManual { channel: "hwmon0/pwm1".into(), duty: 35 },
            Request::FanManual { channel: "hwmon0/pwm2".into(), duty: 55 },
        ]) {
            session.handle(req);
        }
        let status = session.report(None);
        assert_eq!(status["active_channels"]["hwmon0/pwm1"]["duty"], 35);
        assert_eq!(status["active_channels"]["hwmon0/pwm2"]["duty"], 55);
        session.handle(Request::FanManual { channel: "hwmon0/pwm1".into(), duty: 65 });
        assert_eq!(fs::read_to_string(hw.join("pwm2")).unwrap(), raw_duty(55).to_string());
        session.restore_all();
        assert_eq!(fs::read_to_string(hw.join("pwm2")).unwrap(), "140");
        drop(session);
        fs::remove_dir_all(hw.parent().unwrap()).unwrap();
    }

    #[test]
    fn sensor_loss_restores_pwm_even_with_unrelated_sensor() {
        let (mut session, hw) = mock_session("lost");
        session.handle(Request::FanCurve {
            channel: "hwmon0/pwm1".into(),
            points: vec![Point { c: 30, duty: 30 }, Point { c: 80, duty: 80 }],
            source: Source::Cpu,
            enabled: true,
        });
        assert!(!session.active.is_empty());
        fs::remove_file(hw.join("temp1_input")).unwrap();
        let disk = session.root.join("hwmon1");
        fs::create_dir(&disk).unwrap();
        fs::write(disk.join("name"), "nvme").unwrap();
        fs::write(disk.join("temp1_input"), "40000").unwrap();
        assert!(session.tick().is_some());
        assert!(session.active.is_empty());
        assert_eq!(fs::read_to_string(hw.join("pwm1_enable")).unwrap(), "2");
        assert_eq!(fs::read_to_string(hw.join("pwm1")).unwrap(), "128");
        fs::remove_dir_all(&session.root).unwrap();
    }

    #[test]
    fn partial_pwm_write_restores_mode_immediately() {
        let (mut session, hw) = mock_session("partial");
        let id = "hwmon0/pwm1";
        session.handles.get_mut(id).unwrap().pwm = File::open(hw.join("pwm1")).unwrap();
        session.handle(Request::FanManual { channel: id.into(), duty: 40 });
        assert_eq!(fs::read_to_string(hw.join("pwm1_enable")).unwrap(), "2");
        assert!(session.handles[id].original.is_none());
        assert!(session.active.is_empty());
        fs::remove_dir_all(&session.root).unwrap();
    }

    #[test]
    fn failed_mode_restore_retries_on_tick() {
        let (mut session, hw) = mock_session("retry");
        let id = "hwmon0/pwm1";
        session.handle(Request::FanManual { channel: id.into(), duty: 40 });
        let mode = hw.join("pwm1_enable");
        let writable = session.handles.get_mut(id).unwrap().enable.replace(File::open(&mode).unwrap());
        session.restore_all();
        assert!(session.retry_restore);
        session.handles.get_mut(id).unwrap().enable = writable;
        session.tick();
        assert!(!session.retry_restore);
        assert_eq!(fs::read_to_string(mode).unwrap(), "2");
        fs::remove_dir_all(&session.root).unwrap();
    }

    #[test]
    fn repeated_ec_changes_and_sensor_loss_restore_first_snapshot() {
        let (mut session, hw) = mock_session("ec");
        let path = hw.join("ec");
        let mut bytes = [0u8; 256];
        bytes[1] = 2;
        bytes[2] = 77;
        fs::write(&path, bytes).unwrap();
        let file = OpenOptions::new().read(true).write(true).open(&path).unwrap();
        session.ec = Some(fan_ec::Ec::mock(file));
        let profile: fan_ec::Profile = serde_json::from_str(r#"{"mode":1,"duty":2}"#).unwrap();
        for duty in [40, 60] {
            session.ec_take_over(profile.clone(), vec![], Source::Cpu, Some(duty));
            assert_eq!(fs::read(&path).unwrap()[2], profile.raw(duty));
        }
        session.ec_take_over(profile, vec![Point { c: 30, duty: 30 }, Point { c: 80, duty: 80 }],
                             Source::Cpu, None);
        fs::remove_file(hw.join("temp1_input")).unwrap();
        assert!(session.tick().is_some());
        assert!(session.ec_active.is_none());
        assert_eq!(fs::read(&path).unwrap(), bytes);
        fs::remove_dir_all(&session.root).unwrap();
    }
}
