//! Fallback EC RAM access via ec_sys debugfs (/sys/kernel/debug/ec/ec0/io).

use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    fs::{File, OpenOptions},
    io::{Read, Seek, SeekFrom, Write},
    path::Path,
    process::{Command, Stdio},
};

pub const EC_IO: &str = "/sys/kernel/debug/ec/ec0/io";
pub const EC_SIZE: usize = 256;

pub const EC_HINT: &str = "No hwmon PWM or tuxedo_io fan control found, and EC debugfs (/sys/kernel/debug/ec/ec0/io) is unavailable.";

fn one() -> u8 {
    1
}
fn two() -> u8 {
    2
}
fn full() -> u16 {
    255
}

#[derive(Debug, Clone, Deserialize, Serialize)]
pub struct Profile {
    pub duty: u8,
    #[serde(default)]
    pub mode: Option<u8>,
    #[serde(default = "one")]
    pub manual: u8,
    #[serde(default = "two")]
    pub auto: u8,
    #[serde(default)]
    pub rpm: Option<u8>,
    #[serde(default = "full")]
    pub max: u16,
}

impl Profile {
    pub fn raw(&self, duty: u8) -> u8 {
        let duty = u32::from(duty.min(100));
        let max = u32::from(self.max.clamp(1, 255));
        ((duty * max + 50) / 100).max(1) as u8
    }

    pub fn check(&self) -> Result<(), String> {
        if self.duty == 0xFF {
            return Err("Duty offset cannot be 0xFF".to_owned());
        }
        if self.mode == Some(self.duty) {
            return Err("Mode offset cannot equal duty offset".to_owned());
        }
        if self.rpm == Some(self.duty) {
            return Err("RPM offset cannot equal duty offset".to_owned());
        }
        Ok(())
    }
}

pub struct Ec {
    file: File,
    bytes: Vec<u8>,
}

impl Ec {
    #[cfg(test)]
    pub(crate) fn mock(file: File) -> Self {
        Self { file, bytes: vec![0; EC_SIZE] }
    }

    pub fn open() -> Result<Ec, String> {
        ensure()?;
        let mut file = OpenOptions::new()
            .read(true)
            .write(true)
            .open(EC_IO)
            .map_err(|error| format!("Failed to open {EC_IO}: {error}"))?;
        let mut bytes = vec![0u8; EC_SIZE];
        file.read_exact(&mut bytes)
            .map_err(|error| format!("Failed to read EC RAM: {error}"))?;
        Ok(Ec { file, bytes })
    }

    pub fn bytes(&self) -> &[u8] {
        &self.bytes
    }

    pub fn reload(&mut self) -> Result<(), String> {
        self.file
            .seek(SeekFrom::Start(0))
            .map_err(|error| format!("EC seek failed: {error}"))?;
        self.file
            .read_exact(&mut self.bytes)
            .map_err(|error| format!("EC read failed: {error}"))?;
        Ok(())
    }

    pub fn get(&self, offset: u8) -> u8 {
        self.bytes.get(offset as usize).copied().unwrap_or(0)
    }

    pub fn put(&mut self, offset: u8, value: u8) -> Result<(), String> {
        self.file
            .seek(SeekFrom::Start(u64::from(offset)))
            .map_err(|error| format!("EC seek 0x{offset:02X} failed: {error}"))?;
        self.file
            .write_all(&[value])
            .and_then(|_| self.file.flush())
            .map_err(|error| format!("EC write 0x{offset:02X} failed: {error}"))?;
        self.bytes[offset as usize] = value;
        Ok(())
    }
}

fn ensure() -> Result<(), String> {
    if Path::new(EC_IO).exists() {
        return Ok(());
    }
    if !Path::new("/sys/kernel/debug/ec").exists() {
        if let Some(mount) = crate::linux::find_bin("mount", &["/usr/bin", "/bin"], false) {
            let _ = Command::new(mount)
                .args(["-t", "debugfs", "none", "/sys/kernel/debug"])
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .status();
        }
    }
    if let Some(modprobe) = crate::linux::find_bin(
        "modprobe",
        &["/usr/sbin", "/sbin", "/usr/bin", "/bin"],
        false,
    ) {
        let _ = Command::new(modprobe)
            .args(["ec_sys", "write_support=1"])
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
    }
    if Path::new(EC_IO).exists() {
        Ok(())
    } else if crate::linux::text("/sys/kernel/security/lockdown")
        .is_some_and(|mode| !mode.contains("[none]"))
    {
        Err("EC debugfs unavailable: Secure Boot / kernel lockdown blocks ec_sys write_support=1.".to_owned())
    } else {
        Err(EC_HINT.to_owned())
    }
}

fn hex(bytes: &[u8]) -> String {
    let mut text = String::with_capacity(bytes.len() * 4);
    for (row, chunk) in bytes.chunks(16).enumerate() {
        text.push_str(&format!("{:02X}:", row * 16));
        for (index, byte) in chunk.iter().enumerate() {
            if index % 4 == 0 {
                text.push(' ');
            }
            text.push_str(&format!("{byte:02X} "));
        }
        text.push('\n');
    }
    text
}

pub fn dump(ec: &mut Ec) -> Value {
    let _ = ec.reload();
    let bytes = ec.bytes().to_vec();
    let mut rpm = Vec::new();
    let mut temps = Vec::new();
    for index in 0..bytes.len().saturating_sub(1) {
        let pair = u16::from(bytes[index]) | (u16::from(bytes[index + 1]) << 8);
        if (600..=7000).contains(&pair) {
            rpm.push(json!({"lo": index, "hi": index + 1, "value": pair}));
        }
    }
    for (index, byte) in bytes.iter().enumerate() {
        if (20..=100).contains(byte) {
            temps.push(json!({"offset": index, "value": byte}));
        }
    }
    let blank = bytes.iter().all(|byte| *byte == 0 || *byte == 0xFF);
    json!({
        "size": bytes.len(),
        "blank": blank,
        "hex": hex(&bytes),
        "rpm_candidates": rpm,
        "temp_candidates": temps,
        "note": if blank { "EC RAM is all 0x00/0xFF (write_support may be off or EC is not exposed via debugfs)." } else { "" },
    })
}
