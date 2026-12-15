//! Uniwill / MECHREVO built-in fan interface via `tuxedo_io` (/dev/tuxedo_io).
//! Works without root when udev grants rw permissions (e.g. group ownership on /dev/tuxedo_io).

use libc::{c_int, c_ulong};
use std::{
    fs::OpenOptions,
    io,
    os::unix::io::AsRawFd,
    path::Path,
};

pub const DEVICE: &str = "/dev/tuxedo_io";

/// Driver raw fan scale: 0..200 (`NB02_FAN_SPEED_MAX = 0xc8`).
pub const RAW_MAX: i32 = 200;
/// EC/driver lowest non-zero raw duty (`NB02_FAN_SPEED_MIN = 50`, i.e. 25%).
const RAW_MIN: i32 = 50;

/// 0..100% -> driver raw 0..200 value (rounded).
///
/// Keep manual and curve writes at or above the lowest running duty.
pub fn raw_from_percent(percent: u8) -> i32 {
    let raw = (i32::from(percent.min(100)) * RAW_MAX + 50) / 100;
    raw.max(RAW_MIN)
}

/// Driver raw 0..200 value -> 0..100% (rounded, clamped).
pub fn percent_from_raw(raw: i32) -> u8 {
    ((raw.clamp(0, RAW_MAX) * 100 + RAW_MAX / 2) / RAW_MAX) as u8
}

const R_HWCHECK_UW: c_ulong = 0x8008_EC06;
const R_UW_MODEL_ID: c_ulong = 0x8008_EF01;
const R_UW_FANSPEED: c_ulong = 0x8008_EF10;
const R_UW_FANSPEED2: c_ulong = 0x8008_EF11;
const R_UW_FAN_TEMP: c_ulong = 0x8008_EF12;
const R_UW_FAN_TEMP2: c_ulong = 0x8008_EF13;
const R_UW_MODE: c_ulong = 0x8008_EF14;
const R_UW_MODE_ENABLE: c_ulong = 0x8008_EF15;
const R_UW_FANS_MIN_SPEED: c_ulong = 0x8008_EF17;
const W_UW_FANSPEED: c_ulong = 0x4008_F010;
const W_UW_FANSPEED2: c_ulong = 0x4008_F011;
const W_UW_FANAUTO: c_ulong = 0x0000_F014;

#[derive(Debug, Clone, Copy, Default)]
pub struct Readout {
    pub fan1: i32,
    pub fan2: i32,
    pub temp1: i32,
    pub temp2: i32,
    pub mode: i32,
    pub mode_enabled: i32,
    pub min_speed: i32,
    pub model: i32,
}

impl Readout {
    /// Duty of channel 1/2 (any other value means channel 1) as 0..100%.
    pub fn duty_percent(&self, channel: u8) -> u8 {
        percent_from_raw(if channel == 2 { self.fan2 } else { self.fan1 })
    }
}

pub struct Fans {
    file: std::fs::File,
}

fn call(fd: c_int, request: c_ulong, value: &mut i32) -> io::Result<()> {
    // ioctl numbers encode size=8 (0x8008_*/0x4008_*); use an 8-byte buffer to match.
    let mut buf: u64 = (*value as u32) as u64;
    let result = unsafe { libc::ioctl(fd, request, &mut buf as *mut u64) };
    if result < 0 {
        return Err(io::Error::last_os_error());
    }
    *value = (buf & 0xFFFF_FFFF) as i32;
    Ok(())
}

pub fn available() -> bool {
    Path::new(DEVICE).exists() && open().is_ok()
}

pub fn open() -> Result<Fans, String> {
    let file = OpenOptions::new()
        .read(true)
        .write(true)
        .open(DEVICE)
        .map_err(|error| format!("{DEVICE}: {error}"))?;
    let fans = Fans { file };
    let fd = fans.file.as_raw_fd();
    let mut supported: i32 = 0;
    call(fd, R_HWCHECK_UW, &mut supported)
        .map_err(|error| format!("tuxedo_io Uniwill probe failed: {error}"))?;
    if supported != 1 {
        return Err("tuxedo_io did not report Uniwill support".to_owned());
    }
    Ok(fans)
}

impl Fans {
    fn get(&self, request: c_ulong) -> Result<i32, String> {
        let mut value: i32 = 0;
        call(self.file.as_raw_fd(), request, &mut value)
            .map_err(|error| format!("tuxedo_io read 0x{request:08X} failed: {error}"))?;
        Ok(value)
    }

    fn set(&self, request: c_ulong, value: i32) -> Result<(), String> {
        let mut value = value;
        call(self.file.as_raw_fd(), request, &mut value)
            .map_err(|error| format!("tuxedo_io write 0x{request:08X} failed: {error}"))?;
        Ok(())
    }

    /// Read only the two fan duties (2 WMI ioctls instead of 8 in `read()`).
    pub fn read_duties(&self) -> (u8, u8) {
        (
            percent_from_raw(self.get(R_UW_FANSPEED).unwrap_or(-1)),
            percent_from_raw(self.get(R_UW_FANSPEED2).unwrap_or(-1)),
        )
    }

    /// The EC exposes the discrete GPU sensor even when hwmon has only the iGPU.
    pub fn gpu_temperature(&self) -> Option<f64> {
        self.get(R_UW_FAN_TEMP2).ok().filter(|v| (1..=125).contains(v)).map(f64::from)
    }

    pub fn read(&self) -> Readout {
        let mut out = Readout::default();
        out.fan1 = self.get(R_UW_FANSPEED).unwrap_or(-1);
        out.fan2 = self.get(R_UW_FANSPEED2).unwrap_or(-1);
        out.temp1 = self.get(R_UW_FAN_TEMP).unwrap_or(-1);
        out.temp2 = self.get(R_UW_FAN_TEMP2).unwrap_or(-1);
        out.mode = self.get(R_UW_MODE).unwrap_or(-1);
        out.mode_enabled = self.get(R_UW_MODE_ENABLE).unwrap_or(-1);
        out.min_speed = self.get(R_UW_FANS_MIN_SPEED).unwrap_or(-1);
        out.model = self.get(R_UW_MODEL_ID).unwrap_or(-1);
        out
    }

    pub fn set_duty(&self, duty: u8) -> Result<(), String> {
        let raw = raw_from_percent(duty);
        self.set(W_UW_FANSPEED, raw)?;
        self.set(W_UW_FANSPEED2, raw)?;
        Ok(())
    }

    pub fn set_channel_duty(&self, channel: u8, duty: u8) -> Result<(), String> {
        let raw = raw_from_percent(duty);
        match channel {
            1 => self.set(W_UW_FANSPEED, raw),
            2 => self.set(W_UW_FANSPEED2, raw),
            _ => Err(format!("Unknown TUXEDO fan channel {channel}")),
        }
    }

    pub fn auto(&self) -> Result<(), String> {
        let mut value: i32 = 0;
        call(self.file.as_raw_fd(), W_UW_FANAUTO, &mut value)
            .map_err(|error| format!("Failed to restore BIOS auto fan mode: {error}"))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn raw_percent_scale_is_0_to_200() {
        // Percent -> raw doubles, with the driver's stop/lowest-speed floors.
        assert_eq!(raw_from_percent(0), RAW_MIN);
        assert_eq!(raw_from_percent(12), RAW_MIN);
        assert_eq!(raw_from_percent(13), RAW_MIN); // raised to the 25% floor
        assert_eq!(raw_from_percent(24), RAW_MIN);
        assert_eq!(raw_from_percent(25), 50);
        assert_eq!(raw_from_percent(40), 80);
        assert_eq!(raw_from_percent(60), 120);
        assert_eq!(raw_from_percent(100), RAW_MAX);
        assert_eq!(raw_from_percent(200), RAW_MAX); // clamp
        // Raw -> percent halves, clamped to 0..100.
        assert_eq!(percent_from_raw(0), 0);
        assert_eq!(percent_from_raw(50), 25);
        assert_eq!(percent_from_raw(80), 40);
        assert_eq!(percent_from_raw(115), 58);
        assert_eq!(percent_from_raw(200), 100);
        assert_eq!(percent_from_raw(260), 100); // firmware overshoot
        assert_eq!(percent_from_raw(-1), 0); // read error sentinel
        // Round trip inside the usable range.
        for percent in 25..=100 {
            assert_eq!(percent_from_raw(raw_from_percent(percent)), percent);
        }
    }
}
