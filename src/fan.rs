//! Built-in laptop fan controller:
//! 1. Uniwill / MECHREVO `/dev/tuxedo_io` (unprivileged when udev group permits)
//! 2. Standard kernel `hwmon` PWM nodes
//! 3. Fallback `ec_sys` debugfs EC RAM registers

use crate::{fan_ec, linux, tuxedo};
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
/// Poll interval of the fan session loop.
const TICK: Duration = Duration::from_millis(1_000);
/// Manual duty must be re-written this often so the EC firmware curve does not
/// reclaim the fans (it starts decaying within ~2s of a single write).
/// Half of `TICK` so no tick can skip the write: a tick whose phase just
/// missed the deadline still fires on the next one, keeping the worst-case
/// physical interval at `KEEPALIVE + TICK` = 1.5s.
const KEEPALIVE: Duration = Duration::from_millis(500);
const STEP: i32 = 8;
const DEADBAND: i32 = 2;
pub const TEMP_MIN: i32 = 20;
pub const TEMP_MAX: i32 = 105;

pub const SOCKET: &str = "/run/revo-ctrl/fan.sock";
pub const PID_FILE: &str = "/run/revo-ctrl/fan.pid";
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

/// Channel mode reported to clients: derived from this fan session's takeover
/// state, never from `R_UW_MODE_ENABLE` (it stays 0x81 in BIOS auto too).
fn takeover_mode(active: Option<(&str, Kind)>, id: &str) -> &'static str {
    match active.filter(|(channel, _)| *channel == id).map(|(_, kind)| kind) {
        Some(Kind::Manual) => "manual",
        Some(Kind::Curve) => "curve",
        None => "auto",
    }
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

fn tuxedo_channels(fans: &tuxedo::Fans) -> Vec<Channel> {
    let readout = fans.read();
    [(1u8, readout.duty_percent(1), readout.temp1), (2u8, readout.duty_percent(2), readout.temp2)]
        .into_iter()
        .map(|(index, duty, _temp)| Channel {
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
    let mut temps = Vec::new();
    for dir in linux::entries(root) {
        if !dir.is_dir() {
            continue;
        }
        let chip = linux::text(dir.join("name")).unwrap_or_else(|| linux::name(&dir).to_owned());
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

pub fn cpu_temp(temps: &[(String, f64)]) -> Option<f64> {
    pick(
        temps,
        &["k10temp", "zenpower", "coretemp", "cpu_thermal", "soc_thermal"],
    )
    .or_else(|| {
        pick(
            temps,
            &[
                "acpitz", "thermal", "thinkpad", "asus", "nct6775", "it87", "dell_smm", "hp",
            ],
        )
    })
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
        Some(fans) => tuxedo_channels(fans),
        None => scan_at(root),
    };
    let temps = chip_temps(root);
    let ec_present = Path::new(fan_ec::EC_IO).exists();
    json!({
        "available": !channels.is_empty(),
        "channels": channels.iter().map(channel_json).collect::<Vec<_>>(),
        "cpu_temp": cpu_temp(&temps),
        "gpu_temp": gpu_temp(&temps),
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
    original_pwm: String,
    original_enable: Option<String>,
    touched: bool,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Kind {
    Curve,
    Manual,
}

#[derive(Clone)]
struct Active {
    id: String,
    points: Vec<Point>,
    source: Source,
    kind: Kind,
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

pub struct Session {
    root: PathBuf,
    channels: Vec<Channel>,
    handles: BTreeMap<String, Handles>,
    active: Option<Active>,
    ec: Option<fan_ec::Ec>,
    ec_active: Option<EcActive>,
    uw: Option<tuxedo::Fans>,
    stop: bool,
}

impl Session {
    pub fn open() -> Result<Session, String> {
        Session::open_at(&sysfs())
    }

    pub fn open_unprivileged_only() -> Result<Session, String> {
        let root = sysfs();
        if let Ok(fans) = tuxedo::open() {
            return Ok(Session::with_tuxedo(&root, fans));
        }
        let channels = scan_at(&root);
        let mut handles = BTreeMap::new();
        for channel in &channels {
            let Ok(pwm) = OpenOptions::new().read(true).write(true).open(&channel.pwm) else {
                continue;
            };
            let enable = channel
                .enable
                .as_ref()
                .and_then(|path| OpenOptions::new().read(true).write(true).open(path).ok());
            handles.insert(
                channel.id.clone(),
                Handles {
                    pwm,
                    enable,
                    original_pwm: linux::text(&channel.pwm).unwrap_or_default(),
                    original_enable: channel.enable.as_ref().and_then(|path| linux::text(path)),
                    touched: false,
                },
            );
        }
        if handles.is_empty() {
            return Err("No unprivileged fan control channel".to_owned());
        }
        Ok(Session {
            root,
            channels,
            handles,
            active: None,
            ec: None,
            ec_active: None,
            uw: None,
            stop: false,
        })
    }

    fn open_at(root: &Path) -> Result<Session, String> {
        if let Ok(fans) = tuxedo::open() {
            return Ok(Session::with_tuxedo(root, fans));
        }
        Session::open_pwm_at(root)
    }

    fn with_tuxedo(root: &Path, fans: tuxedo::Fans) -> Session {
        let channels = tuxedo_channels(&fans);
        Session {
            root: root.to_owned(),
            channels,
            handles: BTreeMap::new(),
            active: None,
            ec: None,
            ec_active: None,
            uw: Some(fans),
            stop: false,
        }
    }

    fn open_pwm_at(root: &Path) -> Result<Session, String> {
        let channels = scan_at(root);
        let mut handles = BTreeMap::new();
        for channel in &channels {
            let Ok(pwm) = OpenOptions::new().read(true).write(true).open(&channel.pwm) else {
                continue;
            };
            let enable = channel
                .enable
                .as_ref()
                .and_then(|path| OpenOptions::new().read(true).write(true).open(path).ok());
            handles.insert(
                channel.id.clone(),
                Handles {
                    pwm,
                    enable,
                    original_pwm: linux::text(&channel.pwm).unwrap_or_default(),
                    original_enable: channel.enable.as_ref().and_then(|path| linux::text(path)),
                    touched: false,
                },
            );
        }
        let uw = None;
        let ec = if handles.is_empty() {
            match fan_ec::Ec::open() {
                Ok(ec) => Some(ec),
                Err(error) => return Err(format!("{NO_PWM_HINT} EC failed: {error}")),
            }
        } else {
            None
        };
        Ok(Session {
            root: root.to_owned(),
            channels,
            handles,
            active: None,
            ec,
            ec_active: None,
            uw,
            stop: false,
        })
    }

    pub fn live_channels(&self) -> Vec<Value> {
        let readout = self.uw.as_ref().map(|fans| fans.read());
        let active = self.active.as_ref().map(|active| (active.id.as_str(), active.kind));
        self.channels
            .iter()
            .map(|channel| {
                let mut value = channel_json(channel);
                if let (Some(index), Some(readout)) = (channel.tuxedo, readout.as_ref()) {
                    value["duty"] = json!(readout.duty_percent(index));
                } else if let Some(raw) = number(&channel.pwm) {
                    value["duty"] = json!(percent(raw));
                }
                value["mode"] = json!(takeover_mode(active, &channel.id));
                value
            })
            .collect()
    }

    pub fn report(&self, note: Option<&str>) -> Value {
        let temps = chip_temps(&self.root);
        let active = self.active.as_ref().map(|active| {
            let channel = self
                .channels
                .iter()
                .find(|channel| channel.id == active.id);
            json!({
                "channel": active.id,
                "kind": if active.kind == Kind::Curve { "curve" } else { "manual" },
                "duty": active.applied,
                "source": active.source,
                "points": active.points,
                "temp_c": channel
                    .and_then(|channel| channel.temp.as_ref())
                    .and_then(|path| number(path))
                    .map(|milli| milli as f64 / 1000.0)
                    .or_else(|| match active.source {
                        Source::Cpu => cpu_temp(&temps),
                        Source::Gpu => gpu_temp(&temps),
                    }),
                "rpm": channel.and_then(|channel| channel.rpm.as_ref()).and_then(|path| number(path)),
            })
        });
        let ec = self.ec_active.as_ref().map(|state| {
            json!({
                "channel": format!("ec/0x{:02X}", state.profile.duty),
                "kind": if state.kind == Kind::Curve { "curve" } else { "manual" },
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
            "channels": self.live_channels(),
            "cpu_temp": cpu_temp(&temps),
            "gpu_temp": gpu_temp(&temps),
            "active": active,
            "ec_ready": self.ec.is_some(),
            "ec": ec,
            "note": note.unwrap_or_default(),
        })
    }

    fn apply(&mut self, id: &str, duty: u8) -> Result<(), String> {
        if self
            .channels
            .iter()
            .any(|channel| channel.id == id && channel.tuxedo.is_some())
        {
            let fans = self
                .uw
                .as_ref()
                .ok_or_else(|| "tuxedo_io handle closed".to_owned())?;
            return fans.set_duty(duty);
        }
        let mode = self
            .channels
            .iter()
            .find(|channel| channel.id == id)
            .map(|channel| channel.mode.clone())
            .ok_or_else(|| "Unknown fan channel".to_owned())?;
        let handles = self
            .handles
            .get_mut(id)
            .ok_or_else(|| "Fan channel is not writable".to_owned())?;
        if let Some(enable) = handles.enable.as_mut() {
            if mode != "manual" {
                put(enable, b"1").map_err(|error| format!("Failed writing pwm_enable: {error}"))?;
            }
        }
        let raw = raw_duty(duty).to_string();
        put(&mut handles.pwm, raw.as_bytes())
            .map_err(|error| format!("Failed writing fan PWM: {error}"))?;
        handles.touched = true;
        Ok(())
    }

    fn restore(&mut self, id: &str) -> Result<(), String> {
        if self
            .channels
            .iter()
            .any(|channel| channel.id == id && channel.tuxedo.is_some())
        {
            if let Some(fans) = self.uw.as_ref() {
                fans.auto()?;
            }
            return Ok(());
        }
        let Some(handles) = self.handles.get_mut(id) else {
            return Ok(());
        };
        if !handles.touched {
            return Ok(());
        }
        if let (Some(enable), Some(original)) =
            (handles.enable.as_mut(), handles.original_enable.as_deref())
        {
            let _ = put(enable, original.as_bytes());
        }
        if !handles.original_pwm.is_empty() {
            let _ = put(&mut handles.pwm, handles.original_pwm.as_bytes());
        }
        handles.touched = false;
        Ok(())
    }

    pub fn restore_all(&mut self) {
        let ids: Vec<String> = self.handles.keys().cloned().collect();
        for id in ids {
            let _ = self.restore(&id);
        }
        self.active = None;
        if let Some(fans) = self.uw.as_ref() {
            let _ = fans.auto();
        }
        self.ec_restore();
    }

    fn temp_for(&self, source: Source, id: &str) -> Option<f64> {
        let temps = chip_temps(&self.root);
        let picked = match source {
            Source::Cpu => cpu_temp(&temps),
            Source::Gpu => gpu_temp(&temps),
        };
        picked
            .or_else(|| {
                self.channels
                    .iter()
                    .find(|channel| channel.id == id)
                    .and_then(|channel| channel.temp.as_ref())
                    .and_then(|path| number(path))
                    .map(|milli| milli as f64 / 1000.0)
            })
            .or_else(|| {
                temps
                    .iter()
                    .map(|(_, celsius)| *celsius)
                    .fold(None, |last, celsius| {
                        Some(last.map_or(celsius, |value: f64| value.max(celsius)))
                    })
            })
    }

    fn take_over(
        &mut self,
        id: &str,
        kind: Kind,
        points: Vec<Point>,
        source: Source,
        duty: u8,
    ) -> Value {
        match self.apply(id, duty) {
            Ok(()) => {
                self.active = Some(Active {
                    id: id.to_owned(),
                    points,
                    source,
                    kind,
                    applied: duty,
                    last_assert: Instant::now(),
                });
                self.report(None)
            }
            Err(error) => self.report(Some(&error)),
        }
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
            Kind::Curve => {
                let Some(temp) = self.temp_for(source, "") else {
                    return self.report(Some("No temperature reading available for EC curve"));
                };
                curve_duty(&points, temp)
            }
            Kind::Manual => duty.unwrap_or(60).min(100),
        };
        let (original_duty, original_mode) = match self.ec.as_ref() {
            Some(ec) => (
                ec.get(profile.duty),
                profile.mode.map(|offset| ec.get(offset)),
            ),
            None => return self.report(Some("EC channel is not open")),
        };
        if let Err(error) = self.ec_write(&profile, target) {
            return self.report(Some(&error));
        }
        self.ec_active = Some(EcActive {
            profile,
            points,
            source,
            kind,
            applied: target,
            original_duty,
            original_mode,
            last_assert: Instant::now(),
        });
        self.report(None)
    }

    fn ec_restore(&mut self) {
        let Some(state) = self.ec_active.take() else {
            return;
        };
        let Some(ec) = self.ec.as_mut() else {
            return;
        };
        if let Some(offset) = state.profile.mode {
            let _ = ec.put(offset, state.original_mode.unwrap_or(state.profile.auto));
        }
        let _ = ec.put(state.profile.duty, state.original_duty);
    }

    pub fn handle(&mut self, request: Request) -> Value {
        match request {
            Request::FanStatus => self.report(None),
            Request::FanRestore => {
                self.restore_all();
                self.report(Some("Restored BIOS/kernel automatic fan control"))
            }
            Request::FanCurve {
                channel,
                points,
                source,
                enabled,
            } => {
                if !enabled {
                    let _ = self.restore(&channel);
                    if self.active.as_ref().is_some_and(|active| active.id == channel) {
                        self.active = None;
                    }
                    return self.report(Some("Restored automatic fan control"));
                }
                let points = normalize(points);
                if points.len() < 2 {
                    return self.report(Some("Fan curve needs at least 2 points"));
                }
                let Some(temp) = self.temp_for(source, &channel) else {
                    return self.report(Some("No temperature reading available"));
                };
                let duty = curve_duty(&points, temp);
                self.take_over(&channel, Kind::Curve, points, source, duty)
            }
            Request::FanManual { channel, duty } => {
                let duty = duty.min(100);
                self.take_over(&channel, Kind::Manual, Vec::new(), Source::Cpu, duty)
            }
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
                self.ec_restore();
                self.report(Some("Restored EC fan registers"))
            }
            Request::FanStop => {
                self.restore_all();
                self.stop = true;
                self.report(Some("Fan session stopped and restored"))
            }
        }
    }

    pub fn tick(&mut self) -> Option<Value> {
        let mut update = None;

        if let Some(active) = self.active.clone() {
            match active.kind {
                Kind::Curve => {
                    if let Some(temp) = self.temp_for(active.source, &active.id) {
                        if let Some(next) =
                            step_towards(active.applied, curve_duty(&active.points, temp))
                        {
                            if let Err(error) = self.apply(&active.id, next) {
                                return Some(self.report(Some(&error)));
                            }
                            if let Some(active) = self.active.as_mut() {
                                active.applied = next;
                                active.last_assert = Instant::now();
                            }
                            update = Some(self.report(None));
                        }
                    }
                }
                Kind::Manual => {
                    // Re-assert the manual duty: the EC firmware curve takes
                    // the fans back within a couple of seconds of a single write.
                    if active.last_assert.elapsed() >= KEEPALIVE {
                        if let Err(error) = self.apply(&active.id, active.applied) {
                            return Some(self.report(Some(&error)));
                        }
                        if let Some(active) = self.active.as_mut() {
                            active.last_assert = Instant::now();
                        }
                    }
                }
            }
        }

        if let Some(state) = self.ec_active.clone() {
            match state.kind {
                Kind::Curve => {
                    if let Some(temp) = self.temp_for(state.source, "") {
                        if let Some(next) =
                            step_towards(state.applied, curve_duty(&state.points, temp))
                        {
                            if let Err(error) = self.ec_write(&state.profile, next) {
                                return Some(self.report(Some(&error)));
                            }
                            if let Some(state) = self.ec_active.as_mut() {
                                state.applied = next;
                                state.last_assert = Instant::now();
                            }
                            update = Some(self.report(None));
                        }
                    }
                }
                Kind::Manual => {
                    if state.last_assert.elapsed() >= KEEPALIVE {
                        if let Err(error) = self.ec_write(&state.profile, state.applied) {
                            return Some(self.report(Some(&error)));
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
        reply(self.report(Some("Fan session ready")))?;
        loop {
            match requests.recv_timeout(TICK) {
                Ok(request) => {
                    let data = self.handle(request);
                    reply(data)?;
                    // Requests keep resetting recv_timeout; tick again so a
                    // busy client cannot starve the manual keepalive write.
                    let _ = self.tick();
                }
                Err(RecvTimeoutError::Timeout) => {
                    if let Some(data) = self.tick() {
                        reply(data)?;
                    }
                }
                Err(RecvTimeoutError::Disconnected) => break,
            }
            if self.stop {
                break;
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
        let stale_pid = Path::new(PID_FILE).exists();
        if stale_pid {
            // Previous fan daemon exited without cleanup; restore firmware control before serving.
            self.restore_all();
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
        let _ = fs::write(PID_FILE, std::process::id().to_string());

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
            match requests.recv_timeout(TICK) {
                Ok((request, reply)) => {
                    let data = self.handle(request);
                    let _ = reply.send(data);
                    // Busy clients reset recv_timeout; keep the keepalive going.
                    let _ = self.tick();
                }
                Err(RecvTimeoutError::Timeout) => {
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
        let _ = fs::remove_file(PID_FILE);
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
        return Ok(json!({"ok": true, "note": "Fan daemon not running; firmware controls fans"}));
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
    fn channel_mode_follows_session_takeover() {
        let fan1 = "tuxedo/fan1";
        let fan2 = "tuxedo/fan2";
        // Untouched channels are auto (BIOS/firmware control).
        assert_eq!(takeover_mode(None, fan1), "auto");
        // Manual takeover marks only that channel; siblings stay auto.
        assert_eq!(takeover_mode(Some((fan1, Kind::Manual)), fan1), "manual");
        assert_eq!(takeover_mode(Some((fan1, Kind::Manual)), fan2), "auto");
        // Curve takeover reports curve.
        assert_eq!(takeover_mode(Some((fan1, Kind::Curve)), fan1), "curve");
        assert_eq!(takeover_mode(Some((fan1, Kind::Curve)), fan2), "auto");
        // fan_restore clears `active`, so everything falls back to auto.
        assert_eq!(takeover_mode(None, fan2), "auto");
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
}
