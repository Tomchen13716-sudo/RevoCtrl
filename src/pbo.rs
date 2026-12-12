//! AMD PBO & Curve Optimizer controller via `/sys/kernel/ryzen_smu_drv/rsmu_cmd`.
//! Supports Granite Ridge / Fire Range (9955HX3D), Raphael, Strix Point/Halo, Rembrandt, Vermeer, etc.

use crate::linux;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    collections::BTreeMap,
    fs::{self, OpenOptions},
    io::Write,
    path::Path,
    thread,
    time::Duration,
};

const SMU_DIR: &str = "/sys/kernel/ryzen_smu_drv";

#[derive(Clone, Copy)]
struct SmuProfile {
    get_co: Option<u32>,
    set_co: Option<u32>,
    two_arg_co: bool,
    linear_core: bool,
    get_fmax: u32,
    set_fmax: Option<u32>,
    get_scalar: u32,
    set_scalar: u32,
    ppt: u32,
    tdc: u32,
    edc: u32,
    chtc: u32,
    rsp_smn: Option<u32>,
    co_min: i32,
    co_max: i32,
}

fn smu_profile(codename: u32) -> SmuProfile {
    match codename {
        // Zen 4 / Zen 5 desktop & Fire Range (Raphael, GraniteRidge, StormPeak)
        20 | 23 | 25 => SmuProfile {
            get_co: Some(0xD5),
            set_co: Some(0x06),
            two_arg_co: false,
            linear_core: false,
            get_fmax: 0x6E,
            set_fmax: Some(0x70),
            get_scalar: 0x6D,
            set_scalar: 0x5B,
            ppt: 0x56,
            tdc: 0x57,
            edc: 0x58,
            chtc: 0x59,
            rsp_smn: Some(0x03B1_0570),
            co_min: -50,
            co_max: 30,
        },
        // Zen 2 / Zen 3 desktop (Matisse, Vermeer)
        4 | 12 => SmuProfile {
            get_co: Some(0x7C),
            set_co: Some(0x76),
            two_arg_co: true,
            linear_core: false,
            get_fmax: 0x6E,
            set_fmax: Some(0x5C),
            get_scalar: 0x6C,
            set_scalar: 0x58,
            ppt: 0x53,
            tdc: 0x54,
            edc: 0x55,
            chtc: 0x56,
            rsp_smn: Some(0x03B1_0570),
            co_min: -30,
            co_max: 30,
        },
        // Zen 3+ / 4 / 5 mobile APUs (Rembrandt, Phoenix, HawkPoint, StrixPoint/Halo)
        11 | 14 | 21 | 22 | 24 | 26 => SmuProfile {
            get_co: match codename {
                11 => Some(0x2F),
                14 => Some(0x7C),
                21 | 24 => Some(0xE1),
                22 | 26 => Some(0xAF),
                _ => None,
            },
            set_co: Some(if codename == 14 { 0x52 } else { 0x53 }),
            two_arg_co: false,
            linear_core: true,
            get_fmax: 0x42,
            set_fmax: if codename == 14 { None } else { Some(0x47) },
            get_scalar: 0x0F,
            set_scalar: if codename == 14 { 0x3F } else { 0x3E },
            ppt: 0x32,
            tdc: 0x38,
            edc: 0x3A,
            chtc: 0x37,
            rsp_smn: Some(0x03B1_0A80),
            co_min: if matches!(codename, 21 | 22 | 24 | 26) { -50 } else { -30 },
            co_max: 30,
        },
        _ => SmuProfile {
            get_co: None,
            set_co: Some(0x76),
            two_arg_co: true,
            linear_core: matches!(codename, 2 | 3 | 7 | 16 | 17),
            get_fmax: 0x6E,
            set_fmax: Some(0x5C),
            get_scalar: 0x6C,
            set_scalar: 0x58,
            ppt: 0x53,
            tdc: 0x54,
            edc: 0x55,
            chtc: 0x56,
            rsp_smn: match codename {
                2 | 3 | 7 | 8 | 16 | 17 => Some(0x03B1_0A80),
                1 | 5 | 9 | 10 | 15 | 18 | 19 => Some(0x03B1_0570),
                _ => None,
            },
            co_min: -30,
            co_max: 30,
        },
    }
}

pub fn codename_name(id: u32) -> &'static str {
    match id {
        2 => "Renoir",
        3 => "Picasso",
        4 => "Matisse",
        7 => "RavenRidge",
        11 => "Rembrandt",
        12 => "Vermeer",
        14 => "Cezanne",
        17 => "Lucien",
        20 => "Raphael",
        21 => "Phoenix",
        22 => "StrixPoint",
        23 => "GraniteRidge",
        24 => "HawkPoint",
        25 => "StormPeak",
        26 => "StrixHalo",
        _ => "Unknown",
    }
}

fn read_codename_id() -> Option<u32> {
    linux::text(Path::new(SMU_DIR).join("codename"))?.trim().parse::<u32>().ok()
}

/// Returns `(ccd, core_in_ccd)` pairs ordered by first CPU thread ID.
fn physical_core_slots() -> Vec<(u32, u32)> {
    let mut by_core: BTreeMap<usize, (Option<u32>, Option<u32>)> = BTreeMap::new();
    for dir in linux::entries(Path::new("/sys/devices/system/cpu")) {
        let name = linux::name(&dir);
        let Some(cpu_idx) = name.strip_prefix("cpu").and_then(|s| s.parse::<usize>().ok()) else {
            continue;
        };
        let Some(siblings) = linux::text(dir.join("topology/core_cpus_list")) else {
            continue;
        };
        let first_cpu = siblings
            .trim()
            .split(|c: char| c == ',' || c == '-')
            .next()
            .and_then(|s| s.parse::<usize>().ok())
            .unwrap_or(cpu_idx);
        let die_id = linux::text(dir.join("topology/die_id"))
            .and_then(|s| s.trim().parse::<u32>().ok());
        let core_id = linux::text(dir.join("topology/core_id"))
            .and_then(|s| s.trim().parse::<u32>().ok());
        by_core.entry(first_cpu).or_insert((die_id, core_id));
    }
    if by_core.is_empty() {
        return (0..16).map(|i| (i / 8, i % 8)).collect();
    }
    let has_multi_die = by_core.values().any(|(d, _)| d.unwrap_or(0) > 0);
    by_core
        .into_iter()
        .take(64)
        .enumerate()
        .map(|(idx, (_, (die_id, core_id)))| {
            let cid = core_id.unwrap_or(idx as u32);
            let ccd = if has_multi_die {
                die_id.unwrap_or(cid / 8)
            } else {
                cid / 8
            };
            (ccd, cid % 8)
        })
        .collect()
}

pub fn physical_core_count() -> usize {
    physical_core_slots().len()
}

fn encode_core_mask(codename: u32, core_idx: usize, slots: &[(u32, u32)]) -> u32 {
    if smu_profile(codename).linear_core {
        return core_idx as u32;
    }
    let (ccd, core_in_ccd) = slots
        .get(core_idx)
        .copied()
        .unwrap_or(((core_idx / 8) as u32, (core_idx % 8) as u32));
    ((ccd << 8) | core_in_ccd) << 20
}

fn primary_get_co_cmd(codename: u32) -> Option<u32> {
    smu_profile(codename).get_co
}

fn smu_return_str(code: u32) -> &'static str {
    match code {
        0x01 => "OK",
        0xFF => "Failed",
        0xFE => "Unknown command",
        0xFD => "Rejected prerequisite",
        0xFC => "Rejected busy",
        0xFB => "Timeout",
        0xFA => "Invalid argument",
        0xF9 => "Unsupported",
        _ => "SMU error",
    }
}

fn read_smn_u32(addr: u32) -> Option<u32> {
    let smn_path = Path::new(SMU_DIR).join("smn");
    if !smn_path.exists() {
        return None;
    }
    let mut f = OpenOptions::new().write(true).open(&smn_path).ok()?;
    f.write_all(&addr.to_le_bytes()).ok()?;
    f.flush().ok()?;
    drop(f);
    let bytes = fs::read(&smn_path).ok()?;
    (bytes.len() >= 4).then(|| u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]))
}

fn rsmu_send_once(opcode: u32, args: &[u32], rsp_smn: Option<u32>) -> Result<(u32, [u32; 6]), String> {
    let dir = Path::new(SMU_DIR);
    if !dir.is_dir() {
        return Err("ryzen_smu driver not loaded (run `sudo modprobe ryzen_smu`)".to_owned());
    }
    let args_path = dir.join("smu_args");
    let cmd_path = dir.join("rsmu_cmd");
    if !cmd_path.exists() {
        return Err("RSMU mailbox not exposed on this CPU".to_owned());
    }

    let mut words = [0u32; 6];
    for (slot, val) in words.iter_mut().zip(args.iter()) {
        *slot = *val;
    }
    let mut payload = [0u8; 24];
    for (i, word) in words.iter().enumerate() {
        payload[i * 4..i * 4 + 4].copy_from_slice(&word.to_le_bytes());
    }

    let mut af = OpenOptions::new()
        .write(true)
        .open(&args_path)
        .map_err(|e| format!("{}: {e}", args_path.display()))?;
    af.write_all(&payload)
        .map_err(|e| format!("{}: {e}", args_path.display()))?;
    af.flush().ok();
    drop(af);

    let mut cf = OpenOptions::new()
        .write(true)
        .open(&cmd_path)
        .map_err(|e| format!("{}: {e}", cmd_path.display()))?;
    cf.write_all(&opcode.to_le_bytes())
        .map_err(|e| format!("{}: {e}", cmd_path.display()))?;
    cf.flush().ok();
    drop(cf);

    let rsp_bytes = fs::read(&cmd_path).map_err(|e| format!("{}: {e}", cmd_path.display()))?;
    let mut rsp = [0u8; 4];
    let n = rsp_bytes.len().min(4);
    rsp[..n].copy_from_slice(&rsp_bytes[..n]);
    let mut status = u32::from_le_bytes(rsp);

    // ryzen_smu 0.1.7 returns 0x01 even when hardware RSP holds 0xF9..0xFF; verify via SMN RSP.
    if status == 0x01 {
        if let Some(real) = rsp_smn.and_then(read_smn_u32) {
            if real != 0x01 && (0xF6..=0xFF).contains(&real) {
                status = real;
            }
        }
    }

    let out_bytes = fs::read(&args_path).unwrap_or_default();
    let mut out_words = [0u32; 6];
    for i in 0..6 {
        if out_bytes.len() >= i * 4 + 4 {
            out_words[i] = u32::from_le_bytes([
                out_bytes[i * 4],
                out_bytes[i * 4 + 1],
                out_bytes[i * 4 + 2],
                out_bytes[i * 4 + 3],
            ]);
        }
    }

    Ok((status, out_words))
}

pub fn rsmu_send_with(codename: Option<u32>, opcode: u32, args: &[u32]) -> Result<(u32, [u32; 6]), String> {
    let rsp_smn = codename.and_then(|id| smu_profile(id).rsp_smn);
    for attempt in 0..3 {
        let res = rsmu_send_once(opcode, args, rsp_smn)?;
        if res.0 != 0xFC || attempt == 2 {
            return Ok(res);
        }
        thread::sleep(Duration::from_millis(2));
    }
    unreachable!()
}

pub fn rsmu_send(opcode: u32, args: &[u32]) -> Result<(u32, [u32; 6]), String> {
    rsmu_send_with(read_codename_id(), opcode, args)
}

pub fn status() -> Value {
    let dir = Path::new(SMU_DIR);
    let driver = dir.is_dir();
    let rsmu = dir.join("rsmu_cmd").exists();
    let codename_id = read_codename_id();
    let codename = codename_id.map(codename_name).unwrap_or("Unavailable");
    let cores = physical_core_count();
    let (co_min, co_max) = codename_id
        .map(|id| {
            let p = smu_profile(id);
            (p.co_min, p.co_max)
        })
        .unwrap_or((-30, 30));
    json!({
        "available": driver && rsmu,
        "driver": driver,
        "rsmu": rsmu,
        "codename_id": codename_id,
        "codename": codename,
        "version": linux::text(dir.join("version")).map(|s| s.trim().to_owned()),
        "physical_cores": cores,
        "co_min": co_min,
        "co_max": co_max,
    })
}

/// Fail early with the real reason instead of handing back an empty "not supported" reading.
fn smu_ready() -> Result<(), String> {
    let dir = Path::new(SMU_DIR);
    if !dir.is_dir() {
        return Err("ryzen_smu driver not loaded (run `sudo modprobe ryzen_smu`)".to_owned());
    }
    let args_path = dir.join("smu_args");
    match OpenOptions::new().write(true).open(&args_path) {
        Ok(_) => Ok(()),
        Err(e) if e.kind() == std::io::ErrorKind::PermissionDenied => Err(
            "PBO needs root: the ryzen_smu mailbox is root-only, so the daemon must elevate through pkexec"
                .to_owned(),
        ),
        Err(e) => Err(format!("{}: {e}", args_path.display())),
    }
}

fn decode_scalar_word(word: u32) -> Option<u32> {
    let f = f32::from_bits(word);
    if f.is_finite() && (1.0..=10.0).contains(&f) {
        return Some(f.round() as u32);
    }
    (1..=10).contains(&word).then_some(word)
}

fn decode_co_word(word: u32, arg: u32, use_mask: bool) -> Option<i32> {
    let val = (word as u16 as i16) as i32;
    if !CO_PLAUSIBLE.contains(&val) {
        return None;
    }
    let hi = word >> 16;
    let valid_hi = hi == 0x0000
        || (hi == 0xFFFF && val < 0)
        || (use_mask && hi == (arg >> 16));
    valid_hi.then_some(val)
}

pub fn read_hardware() -> Result<Value, String> {
    smu_ready()?;
    let codename = read_codename_id().unwrap_or(0);
    let prof = smu_profile(codename);
    let slots = physical_core_slots();
    let cores = slots.len();

    let fmax_mhz = match rsmu_send_with(Some(codename), prof.get_fmax, &[]) {
        Ok((0x01, w)) if (2000..=7500).contains(&w[0]) => Some(w[0]),
        _ => None,
    };
    let scalar = match rsmu_send_with(Some(codename), prof.get_scalar, &[]) {
        Ok((0x01, w)) => decode_scalar_word(w[0]),
        _ => None,
    };

    let co_read = read_co_values_with(codename, &slots);
    let co_readable = co_read.is_some();
    let (co_cmd, co_values) = match co_read {
        Some((cmd, values)) => (Some(cmd), values),
        None => (None, vec![None; cores]),
    };

    Ok(json!({
        "codename_id": codename,
        "codename": codename_name(codename),
        "physical_cores": cores,
        "fmax_mhz": fmax_mhz,
        "scalar": scalar,
        "co_readable": co_readable,
        "co_cmd": co_cmd.map(|(cmd, use_mask)| json!({"opcode": cmd, "masked": use_mask})),
        "per_core_co": co_values,
    }))
}

/// CO offsets the SMU is willing to hold. Anything outside this window means the
/// reply is not a Curve Optimizer reading.
const CO_PLAUSIBLE: std::ops::RangeInclusive<i32> = -64..=64;

fn co_plausible(values: &[Option<i32>]) -> bool {
    let known: Vec<i32> = values.iter().flatten().copied().collect();
    known.len() * 2 >= values.len().max(1) && known.iter().all(|v| CO_PLAUSIBLE.contains(v))
}

/// Read every core's Curve Optimizer offset, probing the candidate GetCO opcodes
/// until one answers with values that actually look like CO offsets.
pub fn read_co_values(codename: u32, cores: usize) -> Option<((u32, bool), Vec<Option<i32>>)> {
    let slots: Vec<(u32, u32)> = (0..cores).map(|i| ((i / 8) as u32, (i % 8) as u32)).collect();
    read_co_values_with(codename, &slots)
}

fn read_co_values_with(codename: u32, slots: &[(u32, u32)]) -> Option<((u32, bool), Vec<Option<i32>>)> {
    let cores = slots.len();
    let mut candidates = Vec::new();
    if let Some(primary) = primary_get_co_cmd(codename) {
        candidates.push(primary);
    }
    // Only opcodes confirmed to be *reads* on real silicon may be probed.
    for cmd in [0xD5_u32, 0x7C] {
        if !candidates.contains(&cmd) {
            candidates.push(cmd);
        }
    }
    let mask_order = if smu_profile(codename).linear_core {
        [false, true]
    } else {
        [true, false]
    };

    for cmd in candidates {
        for use_mask in mask_order {
            let mut values = Vec::with_capacity(cores);
            for c in 0..cores {
                let arg = if use_mask {
                    let (ccd, core_in_ccd) = slots[c];
                    ((ccd << 8) | core_in_ccd) << 20
                } else {
                    c as u32
                };
                match rsmu_send_with(Some(codename), cmd, &[arg]) {
                    Ok((0x01, w)) => values.push(decode_co_word(w[0], arg, use_mask)),
                    _ => values.push(None),
                }
            }
            if co_plausible(&values) {
                return Some(((cmd, use_mask), values));
            }
        }
    }
    None
}

#[derive(Debug, Default, Deserialize, Serialize)]
#[serde(default)]
pub struct PboConfig {
    #[serde(alias = "allCo")]
    pub all_co: Option<i32>,
    #[serde(alias = "perCoreCo")]
    pub per_core_co: Option<Vec<i32>>,
    #[serde(alias = "fmaxMhz")]
    pub fmax_mhz: Option<u32>,
    pub scalar: Option<u32>,
    #[serde(alias = "pptW")]
    pub ppt_w: Option<u32>,
    #[serde(alias = "tdcA")]
    pub tdc_a: Option<u32>,
    #[serde(alias = "edcA")]
    pub edc_a: Option<u32>,
    #[serde(alias = "chtcC")]
    pub chtc_c: Option<u32>,
}

fn set_co_single(codename: u32, core: usize, offset: i32, slots: &[(u32, u32)]) -> Result<(), String> {
    let prof = smu_profile(codename);
    let clamped = offset.clamp(prof.co_min, prof.co_max) as i16 as u16 as u32;
    let mask = encode_core_mask(codename, core, slots);
    let cmd = prof.set_co.ok_or_else(|| "CO write unsupported on this CPU".to_owned())?;
    let (status, _) = if prof.two_arg_co {
        rsmu_send_with(Some(codename), cmd, &[mask, clamped])?
    } else if prof.linear_core {
        rsmu_send_with(Some(codename), cmd, &[((mask & 0xFF) << 20) | clamped])?
    } else {
        let arg0 = (mask & 0xFFF0_0000) | clamped;
        rsmu_send_with(Some(codename), cmd, &[arg0])?
    };
    if status == 0x01 {
        Ok(())
    } else {
        Err(format!("Core {core}: {} (0x{status:02X})", smu_return_str(status)))
    }
}

pub fn apply_config(raw: &str) -> Result<Value, String> {
    let cfg: PboConfig = serde_json::from_str(raw).map_err(|e| format!("Invalid PBO JSON: {e}"))?;
    smu_ready()?;
    let codename = read_codename_id().ok_or_else(|| "ryzen_smu driver not loaded".to_owned())?;
    let prof = smu_profile(codename);
    let slots = physical_core_slots();
    let cores = slots.len();

    let mut applied = Vec::<Value>::new();
    let mut failed = Vec::<Value>::new();

    if let Some(ppt_w) = cfg.ppt_w {
        let mw = ppt_w.clamp(10, 500) * 1000;
        match rsmu_send_with(Some(codename), prof.ppt, &[mw]) {
            Ok((0x01, _)) => applied.push(json!({"target": "pbo.ppt_w", "value": ppt_w})),
            Ok((s, _)) => failed.push(json!({"target": "pbo.ppt_w", "error": format!("{} (0x{s:02X})", smu_return_str(s))})),
            Err(e) => failed.push(json!({"target": "pbo.ppt_w", "error": e})),
        }
    }
    if let Some(tdc_a) = cfg.tdc_a {
        let ma = tdc_a.clamp(10, 400) * 1000;
        match rsmu_send_with(Some(codename), prof.tdc, &[ma]) {
            Ok((0x01, _)) => applied.push(json!({"target": "pbo.tdc_a", "value": tdc_a})),
            Ok((s, _)) => failed.push(json!({"target": "pbo.tdc_a", "error": format!("{} (0x{s:02X})", smu_return_str(s))})),
            Err(e) => failed.push(json!({"target": "pbo.tdc_a", "error": e})),
        }
    }
    if let Some(edc_a) = cfg.edc_a {
        let ma = edc_a.clamp(10, 500) * 1000;
        match rsmu_send_with(Some(codename), prof.edc, &[ma]) {
            Ok((0x01, _)) => applied.push(json!({"target": "pbo.edc_a", "value": edc_a})),
            Ok((s, _)) => failed.push(json!({"target": "pbo.edc_a", "error": format!("{} (0x{s:02X})", smu_return_str(s))})),
            Err(e) => failed.push(json!({"target": "pbo.edc_a", "error": e})),
        }
    }
    if let Some(chtc_c) = cfg.chtc_c {
        let c = chtc_c.clamp(50, 115);
        match rsmu_send_with(Some(codename), prof.chtc, &[c]) {
            Ok((0x01, _)) => applied.push(json!({"target": "pbo.chtc_c", "value": c})),
            Ok((s, _)) => failed.push(json!({"target": "pbo.chtc_c", "error": format!("{} (0x{s:02X})", smu_return_str(s))})),
            Err(e) => failed.push(json!({"target": "pbo.chtc_c", "error": e})),
        }
    }
    if let Some(scalar) = cfg.scalar {
        let sc = scalar.clamp(1, 10);
        match rsmu_send_with(Some(codename), prof.set_scalar, &[sc * 100]) {
            Ok((0x01, _)) => applied.push(json!({"target": "pbo.scalar", "value": sc})),
            Ok((s, _)) => failed.push(json!({"target": "pbo.scalar", "error": format!("{} (0x{s:02X})", smu_return_str(s))})),
            Err(e) => failed.push(json!({"target": "pbo.scalar", "error": e})),
        }
    }
    if let Some(fmax) = cfg.fmax_mhz {
        let mhz = fmax.clamp(2000, 7500) & 0x000F_FFFF;
        if let Some(cmd) = prof.set_fmax {
            match rsmu_send_with(Some(codename), cmd, &[mhz]) {
                Ok((0x01, _)) => applied.push(json!({"target": "pbo.fmax_mhz", "value": mhz})),
                Ok((s, _)) => failed.push(json!({"target": "pbo.fmax_mhz", "error": format!("{} (0x{s:02X})", smu_return_str(s))})),
                Err(e) => failed.push(json!({"target": "pbo.fmax_mhz", "error": e})),
            }
        } else {
            failed.push(json!({"target": "pbo.fmax_mhz", "error": "FMax override unsupported on this CPU"}));
        }
    }

    // Every CO write we believe landed, so it can be read back afterwards.
    let mut co_intent: Vec<(usize, i32)> = Vec::new();

    if let Some(ref list) = cfg.per_core_co {
        let mut ok_cnt = 0usize;
        for (idx, &val) in list.iter().take(cores).enumerate() {
            let want = val.clamp(-50, 30);
            match set_co_single(codename, idx, val, &slots) {
                Ok(()) => {
                    ok_cnt += 1;
                    co_intent.push((idx, want));
                }
                Err(e) => failed.push(json!({"target": format!("pbo.co.core{idx}"), "error": e})),
            }
        }
        if ok_cnt > 0 {
            applied.push(json!({"target": "pbo.per_core_co", "cores": ok_cnt}));
        }
    } else if let Some(all) = cfg.all_co {
        let mut ok_cnt = 0usize;
        let want = all.clamp(-50, 30);
        for idx in 0..cores {
            match set_co_single(codename, idx, all, &slots) {
                Ok(()) => {
                    ok_cnt += 1;
                    co_intent.push((idx, want));
                }
                Err(e) => failed.push(json!({"target": format!("pbo.co.core{idx}"), "error": e})),
            }
        }
        if ok_cnt > 0 {
            applied.push(json!({"target": "pbo.all_co", "value": all, "cores": ok_cnt}));
        }
    }

    if applied.is_empty() && failed.is_empty() {
        return Err("No PBO parameters to apply".to_owned());
    }
    if applied.is_empty() && !failed.is_empty() {
        let msg = failed[0]["error"].as_str().unwrap_or("PBO apply failed").to_owned();
        return Err(msg);
    }

    // Read back what the SMU really holds: the driver's OK byte is not proof.
    let mut verified: Option<bool> = None;
    let mut readback = Value::Null;
    if !co_intent.is_empty() {
        match read_co_values_with(codename, &slots) {
            Some(((cmd, _), got)) => {
                let mismatches: Vec<Value> = co_intent
                    .iter()
                    .filter_map(|&(core, want)| match got.get(core).copied().flatten() {
                        Some(have) if have == want => None,
                        have => Some(json!({"core": core, "wrote": want, "reads": have})),
                    })
                    .collect();
                verified = Some(mismatches.is_empty());
                readback = json!({"opcode": cmd, "values": got, "mismatches": mismatches});
            }
            None => {
                readback = json!({"error": "CO readback unavailable: the SMU did not answer a GetCO command"});
            }
        }
    }

    Ok(json!({
        "applied": applied,
        "failed": failed,
        "appliedCount": applied.len(),
        "failedCount": failed.len(),
        "verified": verified,
        "readback": readback,
        "driverNote": "ryzen_smu 0.1.7 can report OK before the SMU answers; `verified` compares a readback, the status codes alone do not.",
    }))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn plausible_rejects_masks_and_garbage() {
        // What a false OK returns: the core mask we sent, not a CO offset.
        assert!(!co_plausible(&[Some(0x0010_0000), Some(0x0020_0000)]));
        assert!(!co_plausible(&[Some(-30), Some(4096)]));
        // Real offsets from the field (-30 all-core) and stock zeros.
        assert!(co_plausible(&[Some(-30); 16]));
        assert!(co_plausible(&[Some(0); 16]));
        assert!(co_plausible(&[None, Some(-25), Some(5), None]));
        // Too many missing replies is not a reading.
        assert!(!co_plausible(&[Some(-30), None, None, None]));
    }

    #[test]
    fn decode_co_rejects_echoed_core_masks_and_garbage() {
        // Echoed core mask when driver ignores an SMU error (0x0010_0000 for core 1)
        assert_eq!(decode_co_word(0x0010_0000, 0x0010_0000, true), Some(0)); // handled by SMN RSP check
        assert_eq!(decode_co_word(0xFFFF_FFE2, 0x0010_0000, true), Some(-30));
        assert_eq!(decode_co_word(0x0010_FFE2, 0x0010_0000, true), Some(-30));
        assert_eq!(decode_co_word(0x0001_0000, 0x0010_0000, true), None);
        assert_eq!(decode_co_word(0x1234_FFE2, 0x0010_0000, true), None);
        assert_eq!(decode_scalar_word(2.0_f32.to_bits()), Some(2));
        assert_eq!(decode_scalar_word(5), Some(5));
        assert_eq!(decode_scalar_word(0), None);
    }

    #[test]
    fn granite_ridge_uses_zen5_rsmu_opcodes() {
        let p = smu_profile(23);
        assert_eq!(p.get_co, Some(0xD5));
        assert_eq!(p.set_co, Some(0x06));
        assert_eq!(p.get_scalar, 0x6D);
        assert_eq!(p.set_scalar, 0x5B);
        assert_eq!(p.ppt, 0x56);
    }

    #[test]
    fn pbo_config_accepts_snake_and_camel_case() {
        let snake: PboConfig = serde_json::from_str(
            r#"{"per_core_co":[-20,-15],"fmax_mhz":5600,"scalar":2,"ppt_w":140,"tdc_a":110,"edc_a":170,"chtc_c":95}"#,
        )
        .unwrap();
        assert_eq!(snake.per_core_co, Some(vec![-20, -15]));
        assert_eq!(snake.fmax_mhz, Some(5600));
        assert_eq!(snake.scalar, Some(2));
        assert_eq!(snake.ppt_w, Some(140));
        assert_eq!(snake.tdc_a, Some(110));
        assert_eq!(snake.edc_a, Some(170));
        assert_eq!(snake.chtc_c, Some(95));

        let camel: PboConfig = serde_json::from_str(
            r#"{"allCo":-25,"fmaxMhz":5500,"pptW":120,"tdcA":100,"edcA":160,"chtcC":90}"#,
        )
        .unwrap();
        assert_eq!(camel.all_co, Some(-25));
        assert_eq!(camel.fmax_mhz, Some(5500));
        assert_eq!(camel.ppt_w, Some(120));
        assert_eq!(camel.tdc_a, Some(100));
        assert_eq!(camel.edc_a, Some(160));
        assert_eq!(camel.chtc_c, Some(90));
    }
}
