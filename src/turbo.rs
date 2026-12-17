//! Battery CPU Turbo/Boost policy limiter.
//! Supports both Intel (`intel_pstate/no_turbo`, inverted) and AMD/generic (`cpufreq/boost`).

use crate::linux::{drop_pkexec_privileges, emit, entries, request_line, text};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    fs::{File, OpenOptions},
    io::{self, Read, Seek, SeekFrom, Write},
    path::Path,
    sync::mpsc,
    thread,
    time::Duration,
};

const INTEL_NO_TURBO: &str = "devices/system/cpu/intel_pstate/no_turbo";
const CPUFREQ_BOOST: &str = "devices/system/cpu/cpufreq/boost";
const SUPPLIES: &str = "/sys/class/power_supply";

#[derive(Clone, Copy)]
enum Backend {
    IntelNoTurbo,
    CpufreqBoost,
}

impl Backend {
    fn rel_path(self) -> &'static str {
        match self {
            Self::IntelNoTurbo => INTEL_NO_TURBO,
            Self::CpufreqBoost => CPUFREQ_BOOST,
        }
    }

    fn restricted_from_byte(self, byte: u8) -> io::Result<bool> {
        match (self, byte) {
            (Self::IntelNoTurbo, b'0') => Ok(false),
            (Self::IntelNoTurbo, b'1') => Ok(true),
            (Self::CpufreqBoost, b'0') => Ok(true),
            (Self::CpufreqBoost, b'1') => Ok(false),
            _ => Err(io::Error::other("Unknown kernel turbo/boost state")),
        }
    }

    fn bytes_for_restricted(self, restricted: bool) -> &'static [u8] {
        match (self, restricted) {
            (Self::IntelNoTurbo, true) => b"1\n",
            (Self::IntelNoTurbo, false) => b"0\n",
            (Self::CpufreqBoost, true) => b"0\n",
            (Self::CpufreqBoost, false) => b"1\n",
        }
    }
}

fn detect(sysfs: &Path) -> Option<Backend> {
    if sysfs.join(INTEL_NO_TURBO).is_file() {
        Some(Backend::IntelNoTurbo)
    } else if sysfs.join(CPUFREQ_BOOST).is_file() {
        Some(Backend::CpufreqBoost)
    } else {
        None
    }
}

fn read_backend(sysfs: &Path, backend: Backend) -> io::Result<bool> {
    let raw = std::fs::read_to_string(sysfs.join(backend.rel_path()))?;
    let byte = raw
        .trim()
        .as_bytes()
        .first()
        .copied()
        .ok_or_else(|| io::Error::other("Empty kernel turbo file"))?;
    backend.restricted_from_byte(byte)
}

/// Whether CPU turbo/boost is currently allowed, using whichever backend the
/// kernel exposes (Intel `no_turbo` is inverted; cpufreq `boost` is direct).
pub(crate) fn global_boost(sysfs: &Path) -> Option<bool> {
    let backend = detect(sysfs)?;
    read_backend(sysfs, backend).ok().map(|restricted| !restricted)
}

/// Change the system-wide turbo/boost switch for any CPU vendor. Used by the
/// tuning path so Intel `intel_pstate/no_turbo` and AMD/generic
/// `cpufreq/boost` are both handled without vendor-specific callers.
pub(crate) fn set_boost(sysfs: &Path, enabled: bool) -> io::Result<()> {
    let backend = detect(sysfs)
        .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "No CPU turbo/boost sysfs node"))?;
    let restricted = !enabled;
    if read_backend(sysfs, backend)? == restricted {
        return Ok(());
    }
    let mut file = OpenOptions::new().write(true).open(sysfs.join(backend.rel_path()))?;
    file.write_all(backend.bytes_for_restricted(restricted))?;
    if read_backend(sysfs, backend)? != restricted {
        return Err(io::Error::other("Kernel did not accept turbo/boost state"));
    }
    Ok(())
}

pub fn restricted(sysfs: &Path) -> Option<bool> {
    let backend = detect(sysfs)?;
    let val = text(sysfs.join(backend.rel_path()))?;
    match (backend, val.as_str()) {
        (Backend::IntelNoTurbo, "0") => Some(false),
        (Backend::IntelNoTurbo, "1") => Some(true),
        (Backend::CpufreqBoost, "0") => Some(true),
        (Backend::CpufreqBoost, "1") => Some(false),
        _ => None,
    }
}

#[derive(Clone, Copy, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum PowerSource {
    Battery,
    External,
    Unknown,
}

fn power_source(supplies: &Path) -> PowerSource {
    let mut discharging = false;
    let mut checked = false;
    let mut unknown = false;
    for device in entries(supplies) {
        match text(device.join("type")).as_deref() {
            Some("Battery")
                if text(device.join("present")).as_deref() != Some("0")
                    && text(device.join("scope")).as_deref() != Some("Device") =>
            {
                match text(device.join("status")).as_deref() {
                    Some("Charging") => return PowerSource::External,
                    Some("Discharging") => discharging = true,
                    _ => {}
                }
            }
            Some(kind)
                if (kind == "Mains" || kind == "Wireless" || kind.starts_with("USB"))
                    && text(device.join("scope")).as_deref() != Some("Device") =>
            {
                match text(device.join("online")).and_then(|value| value.parse::<u8>().ok()) {
                    Some(0) => checked = true,
                    Some(_) => return PowerSource::External,
                    None => unknown = true,
                }
            }
            _ => {}
        }
    }
    if checked && !unknown && discharging {
        PowerSource::Battery
    } else {
        PowerSource::Unknown
    }
}

pub(crate) struct Session {
    backend: Backend,
    file: File,
    restore_pending: bool,
}

impl Session {
    pub(crate) fn open() -> io::Result<Self> {
        let sysfs = Path::new("/sys");
        let backend = detect(sysfs)
            .ok_or_else(|| io::Error::new(io::ErrorKind::NotFound, "No CPU turbo/boost sysfs node"))?;
        let file = OpenOptions::new()
            .read(true)
            .write(true)
            .open(sysfs.join(backend.rel_path()))?;
        Ok(Self {
            backend,
            file,
            restore_pending: false,
        })
    }

    pub(crate) fn run(
        mut self,
        requests: mpsc::Receiver<bool>,
        report: impl Fn(&Value) -> io::Result<()>,
    ) -> io::Result<()> {
        let result = monitor(&mut self, requests, Path::new(SUPPLIES), report);
        self.restore()
            .map_err(|error| io::Error::other(format!("Failed to restore turbo state: {error}")))?;
        result
    }

    fn read(&mut self) -> io::Result<bool> {
        self.file.seek(SeekFrom::Start(0))?;
        let mut byte = [0];
        self.file.read_exact(&mut byte)?;
        self.backend.restricted_from_byte(byte[0])
    }

    fn write(&mut self, restricted: bool) -> io::Result<()> {
        self.file.seek(SeekFrom::Start(0))?;
        self.file
            .write_all(self.backend.bytes_for_restricted(restricted))?;
        if self.read()? != restricted {
            return Err(io::Error::other("Kernel did not read back expected turbo state"));
        }
        Ok(())
    }

    fn restrict(&mut self) -> io::Result<()> {
        if !self.read()? {
            self.restore_pending = true;
            self.write(true)?;
        }
        Ok(())
    }

    fn restore(&mut self) -> io::Result<()> {
        if self.restore_pending {
            if self.read()? {
                self.write(false)?;
            }
            self.restore_pending = false;
        }
        Ok(())
    }
}

#[derive(Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub(crate) enum Request {
    TurboPolicy { enabled: bool },
}

#[derive(PartialEq, Serialize)]
struct Status {
    enabled: bool,
    restricted: bool,
    power_source: PowerSource,
}

fn monitor(
    session: &mut Session,
    requests: mpsc::Receiver<bool>,
    supplies: &Path,
    report: impl Fn(&Value) -> io::Result<()>,
) -> io::Result<()> {
    let Ok(mut enabled) = requests.recv() else {
        return Ok(());
    };
    let mut previous = None;
    let mut on_battery = false;
    loop {
        let source = if enabled {
            power_source(supplies)
        } else {
            PowerSource::Unknown
        };
        let should_limit = source == PowerSource::Battery;
        if should_limit && !on_battery {
            session.restrict()?;
        } else if !should_limit {
            session.restore()?;
        }
        on_battery = should_limit;
        let current = Status {
            enabled,
            restricted: session.read()?,
            power_source: source,
        };
        if previous.as_ref() != Some(&current) {
            report(&json!({"turbo": current}))?;
            previous = Some(current);
        }
        let result = if enabled {
            requests.recv_timeout(Duration::from_secs(2))
        } else {
            requests
                .recv()
                .map_err(|_| mpsc::RecvTimeoutError::Disconnected)
        };
        match result {
            Ok(value) => enabled = value,
            Err(mpsc::RecvTimeoutError::Timeout) => {}
            Err(mpsc::RecvTimeoutError::Disconnected) => return Ok(()),
        }
    }
}

pub fn run() -> io::Result<()> {
    // Must open sysfs fd while still root before dropping pkexec privileges.
    let mut session = Session::open()?;
    drop_pkexec_privileges()?;
    session.read()?;
    emit(&json!({"ready": true}))?;
    let (send, requests) = mpsc::channel();
    thread::spawn(move || {
        let mut input = io::stdin().lock();
        while let Ok(Some(line)) = request_line(&mut input) {
            let Ok(Request::TurboPolicy { enabled }) = serde_json::from_slice(&line) else {
                break;
            };
            if send.send(enabled).is_err() {
                break;
            }
        }
    });
    session.run(requests, emit)
}
