//! System settings backend:
//! - UPower / legacy hadess PowerProfiles (GNOME, KDE, Ubuntu 22.04+, Fedora/Arch)
//! - Display refresh rate & multi-monitor via GNOME Mutter, KDE KScreen, or X11 xrandr
//! - Screen brightness via /sys/class/backlight + logind SetBrightness (fallback: sysfs / KScreen)
//! - Touchpad via KDE KWin, GNOME/Cinnamon/MATE GSettings, or X11 xinput
//! - On-demand NVIDIA GPU telemetry via nvidia-smi

use crate::linux::{entries, name, run_timeout_output, text};
use dbus::{
    arg::{PropMap, RefArg, Variant},
    blocking::{stdintf::org_freedesktop_dbus::Properties, Connection},
    Message,
};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    collections::HashMap,
    fs,
    path::Path,
    thread,
    time::Duration,
};

const POWER_BACKENDS: &[(&str, &str)] = &[
    ("org.freedesktop.UPower.PowerProfiles", "/org/freedesktop/UPower/PowerProfiles"),
    ("net.hadess.PowerProfiles", "/net/hadess/PowerProfiles"),
];
const MUTTER_DEST: &str = "org.gnome.Mutter.DisplayConfig";
const MUTTER_PATH: &str = "/org/gnome/Mutter/DisplayConfig";
const LOGIN1_DEST: &str = "org.freedesktop.login1";
const LOGIN1_SESSION_PATH: &str = "/org/freedesktop/login1/session/auto";
const LOGIN1_SESSION_IFACE: &str = "org.freedesktop.login1.Session";
const KWIN: &str = "org.kde.KWin";
const INPUT: &str = "org.kde.KWin.InputDevice";
const DBUS_TIMEOUT: Duration = Duration::from_secs(3);

#[derive(Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum Request {
    Read,
    Gpu,
    Power {
        value: String,
    },
    Brightness {
        value: u8,
    },
    RefreshRate {
        value: String,
        output: Option<String>,
    },
    Touchpad {
        enabled: bool,
    },
}

#[derive(Serialize)]
struct PowerOption {
    name: String,
    platform_driver: Option<String>,
}

#[derive(Serialize)]
struct PowerStatus {
    active: String,
    options: Vec<PowerOption>,
}

fn power_endpoint(connection: &Connection) -> Result<(&'static str, &'static str, String, Vec<PropMap>), String> {
    let mut last_err = "PowerProfiles service unavailable".to_owned();
    for &(iface, path) in POWER_BACKENDS {
        let proxy = connection.with_proxy(iface, path, DBUS_TIMEOUT);
        match (proxy.get::<String>(iface, "ActiveProfile"), proxy.get::<Vec<PropMap>>(iface, "Profiles")) {
            (Ok(active), Ok(profiles)) => return Ok((iface, path, active, profiles)),
            (Err(e), _) | (_, Err(e)) => last_err = e.to_string(),
        }
    }
    Err(last_err)
}

fn power_profiles(connection: &Connection) -> Result<PowerStatus, String> {
    let (_iface, _path, active, profiles) = power_endpoint(connection)?;
    let options = profiles
        .iter()
        .filter_map(|profile| {
            let name = profile.get("Profile")?.0.as_str()?.to_owned();
            let platform_driver = profile
                .get("PlatformDriver")
                .and_then(|value| value.0.as_str())
                .map(str::to_owned);
            Some(PowerOption {
                name,
                platform_driver,
            })
        })
        .collect();
    Ok(PowerStatus { active, options })
}

fn power_status() -> Result<PowerStatus, String> {
    let connection = Connection::new_system().map_err(|error| error.to_string())?;
    power_profiles(&connection)
}

fn set_power(value: String) -> Result<(), String> {
    let connection = Connection::new_system().map_err(|error| error.to_string())?;
    let (iface, path, _active, profiles) = power_endpoint(&connection)?;
    if !profiles
        .iter()
        .any(|profile| profile.get("Profile").and_then(|v| v.0.as_str()) == Some(value.as_str()))
    {
        return Err("Selected power profile is not available".into());
    }
    let proxy = connection.with_proxy(iface, path, DBUS_TIMEOUT);
    proxy
        .set(iface, "ActiveProfile", value.as_str())
        .map_err(|error| error.to_string())?;
    let active: String = proxy
        .get(iface, "ActiveProfile")
        .map_err(|error| error.to_string())?;
    if active != value {
        return Err("System did not confirm selected power profile".into());
    }
    Ok(())
}

fn command(program: &str, arguments: &[&str]) -> Result<String, String> {
    let output = run_timeout_output(program, arguments, "4s")?;
    if !output.status.success() {
        let message = String::from_utf8_lossy(&output.stderr);
        let message = message.trim();
        return Err(if message.is_empty() {
            format!("{program} failed")
        } else {
            message.into()
        });
    }
    String::from_utf8(output.stdout).map_err(|error| error.to_string())
}

// ---------------- Backlight (sysfs + logind) ----------------

struct BacklightNode {
    name: String,
    current: u32,
    max: u32,
}

fn find_backlight() -> Option<BacklightNode> {
    let mut nodes: Vec<_> = entries("/sys/class/backlight")
        .into_iter()
        .filter_map(|dir| {
            let max: u32 = text(dir.join("max_brightness"))?.parse().ok()?;
            let current: u32 = text(dir.join("brightness"))?.parse().ok()?;
            if max == 0 {
                return None;
            }
            Some(BacklightNode {
                name: name(&dir).to_owned(),
                current,
                max,
            })
        })
        .collect();
    // Prefer vendor/iGPU backlight if multiple exist, else first valid node.
    nodes.sort_by_key(|node| {
        if node.name.contains("amdgpu") || node.name.contains("intel") {
            0
        } else if node.name.contains("nvidia") {
            1
        } else {
            2
        }
    });
    nodes.into_iter().next()
}

fn backlight_percent() -> Option<u8> {
    let node = find_backlight()?;
    Some(((f64::from(node.current) / f64::from(node.max)) * 100.0).round().clamp(0.0, 100.0) as u8)
}

fn set_backlight_percent(percent: u8) -> Result<(), String> {
    let node = find_backlight().ok_or_else(|| "No sysfs backlight device found".to_owned())?;
    let clamped = percent.clamp(1, 100);
    let raw = ((f64::from(clamped) / 100.0) * f64::from(node.max))
        .round()
        .clamp(1.0, f64::from(node.max)) as u32;
    if let Ok(connection) = Connection::new_system() {
        if connection
            .with_proxy(LOGIN1_DEST, LOGIN1_SESSION_PATH, DBUS_TIMEOUT)
            .method_call::<(), _, _, _>(
                LOGIN1_SESSION_IFACE,
                "SetBrightness",
                ("backlight", node.name.as_str(), raw),
            )
            .is_ok()
        {
            return Ok(());
        }
    }
    let sysfs_node = Path::new("/sys/class/backlight").join(&node.name).join("brightness");
    fs::write(sysfs_node, raw.to_string())
        .map_err(|error| format!("Backlight write failed (logind & sysfs): {error}"))
}

// ---------------- Display (GNOME Mutter & KDE KScreen) ----------------

#[derive(Clone, Deserialize, Serialize)]
#[serde(rename_all = "camelCase")]
struct Mode {
    id: String,
    name: String,
    refresh_rate: f64,
    size: Dimensions,
}

#[derive(Clone, PartialEq, Eq, Deserialize, Serialize)]
struct Dimensions {
    width: u32,
    height: u32,
}

#[derive(Clone, Serialize)]
struct Display {
    name: String,
    label: String,
    builtin: bool,
    primary: bool,
    current_mode: Mode,
    modes: Vec<Mode>,
    brightness: Option<u8>,
    hdr: bool,
    backend: &'static str,
}

type MutterMonitorSpec = (String, String, String, String);
type MutterMode = (String, i32, i32, f64, f64, Vec<f64>, PropMap);
type MutterMonitor = (MutterMonitorSpec, Vec<MutterMode>, PropMap);
type MutterLogicalMonitor = (i32, i32, f64, u32, bool, Vec<MutterMonitorSpec>, PropMap);

fn mutter_state(
    connection: &Connection,
) -> Result<(u32, Vec<MutterMonitor>, Vec<MutterLogicalMonitor>), String> {
    let proxy = connection.with_proxy(MUTTER_DEST, MUTTER_PATH, DBUS_TIMEOUT);
    let (serial, monitors, logical, _props): (
        u32,
        Vec<MutterMonitor>,
        Vec<MutterLogicalMonitor>,
        PropMap,
    ) = proxy
        .method_call(MUTTER_DEST, "GetCurrentState", ())
        .map_err(|error| error.to_string())?;
    Ok((serial, monitors, logical))
}

fn prop_bool(props: &PropMap, key: &str) -> bool {
    props
        .get(key)
        .and_then(|v| v.0.as_u64().or_else(|| v.0.as_i64().map(|n| n as u64)))
        == Some(1)
}

fn prop_str(props: &PropMap, key: &str) -> Option<String> {
    props.get(key)?.0.as_str().map(str::to_owned)
}

fn mutter_displays() -> Result<Vec<Display>, String> {
    let connection = Connection::new_session().map_err(|error| error.to_string())?;
    let (_serial, monitors, logical) = mutter_state(&connection)?;

    let mut primary_connectors = HashMap::<String, bool>::new();
    for (_x, _y, _scale, _tf, is_primary, conns, _lprops) in &logical {
        for (conn, _, _, _) in conns {
            primary_connectors.insert(conn.clone(), *is_primary);
        }
    }

    let brightness = backlight_percent();
    let mut displays = Vec::new();
    for ((connector, vendor, product, _serial_no), modes_raw, mprops) in monitors {
        if !primary_connectors.contains_key(&connector) {
            continue;
        }
        let builtin = prop_bool(&mprops, "is-builtin")
            || ["eDP-", "LVDS-", "DSI-"]
                .iter()
                .any(|p| connector.starts_with(p));
        let mut current_mode: Option<Mode> = None;
        let mut all_modes = Vec::new();
        for (id, w, h, rate, _pref_scale, _scales, md_props) in modes_raw {
            // Skip VRR duplicate entries unless it's currently active so mode chips stay clean
            let is_cur = prop_bool(&md_props, "is-current");
            let is_vrr = prop_str(&md_props, "refresh-rate-mode").as_deref() == Some("variable");
            let mode = Mode {
                id: id.clone(),
                name: format!("{w}x{h}@{rate:.2}"),
                refresh_rate: rate,
                size: Dimensions {
                    width: w.max(0) as u32,
                    height: h.max(0) as u32,
                },
            };
            if is_cur {
                current_mode = Some(mode.clone());
            }
            if !is_vrr || is_cur {
                all_modes.push(mode);
            }
        }
        let Some(current_mode) = current_mode else {
            continue;
        };
        let mut same_res: Vec<Mode> = all_modes
            .into_iter()
            .filter(|m| m.size == current_mode.size)
            .collect();
        same_res.sort_by(|a, b| a.refresh_rate.total_cmp(&b.refresh_rate));
        let display_name = prop_str(&mprops, "display-name").unwrap_or_else(|| {
            if product.is_empty() {
                connector.clone()
            } else {
                format!("{vendor} {product}").trim().to_owned()
            }
        });
        let color_mode = mprops.get("color-mode").and_then(|v| v.0.as_u64()).unwrap_or(0);
        displays.push(Display {
            label: format!("{display_name} ({connector})"),
            name: connector.clone(),
            builtin,
            primary: *primary_connectors.get(&connector).unwrap_or(&false),
            current_mode,
            modes: same_res,
            brightness,
            hdr: color_mode != 0,
            backend: "gnome-mutter",
        });
    }
    if displays.is_empty() {
        return Err("Mutter reported no active monitors".into());
    }
    displays.sort_by_key(|d| (!d.builtin, !d.primary, d.name.clone()));
    Ok(displays)
}

fn mutter_set_rate(target_output: Option<&str>, mode_id: &str) -> Result<(), String> {
    let connection = Connection::new_session().map_err(|error| error.to_string())?;
    let (serial, monitors, logical) = mutter_state(&connection)?;

    let mut current_modes: HashMap<String, String> = HashMap::new();
    let mut target_conn: Option<String> = None;
    for ((conn, _, _, _), modes_raw, _) in &monitors {
        for (id, _, _, _, _, _, md_props) in modes_raw {
            if prop_bool(md_props, "is-current") {
                current_modes.insert(conn.clone(), id.clone());
            }
            if id == mode_id && target_output.map_or(true, |wanted| wanted == conn) {
                target_conn = Some(conn.clone());
            }
        }
    }
    let Some(target_conn) = target_conn else {
        return Err("Requested refresh mode not found on active monitor".into());
    };

    type LogicalCfg = (
        i32,
        i32,
        f64,
        u32,
        bool,
        Vec<(String, String, HashMap<String, Variant<Box<dyn RefArg>>>)>,
    );
    let mut out_logical: Vec<LogicalCfg> = Vec::with_capacity(logical.len());
    for (x, y, scale, tf, primary, conns, _) in logical {
        let mut out_conns = Vec::with_capacity(conns.len());
        for (conn, _, _, _) in conns {
            let mid = if conn == target_conn {
                mode_id.to_owned()
            } else {
                current_modes
                    .get(&conn)
                    .cloned()
                    .ok_or_else(|| format!("Missing current mode for {conn}"))?
            };
            out_conns.push((conn, mid, HashMap::new()));
        }
        out_logical.push((x, y, scale, tf, primary, out_conns));
    }

    // Method 2 = persistent configuration (mirrors mutter-scale)
    let props: HashMap<String, Variant<Box<dyn RefArg>>> = HashMap::new();
    let msg = Message::new_method_call(MUTTER_DEST, MUTTER_PATH, MUTTER_DEST, "ApplyMonitorsConfig")
        .map_err(|e| e.to_string())?
        .append3(serial, 2u32, out_logical)
        .append1(props);
    connection
        .channel()
        .send_with_reply_and_block(msg, DBUS_TIMEOUT)
        .map_err(|error| format!("ApplyMonitorsConfig failed: {error}"))?;
    Ok(())
}

// ---------------- KDE KScreen fallback ----------------

#[derive(Deserialize)]
struct KScreen {
    outputs: Vec<KScreenOutput>,
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct KScreenOutput {
    name: String,
    enabled: bool,
    connected: bool,
    current_mode_id: String,
    modes: Vec<Mode>,
    brightness: Option<f64>,
    #[serde(default)]
    hdr: bool,
}

fn is_kde_session() -> bool {
    if std::env::var("XDG_CURRENT_DESKTOP")
        .unwrap_or_default()
        .to_ascii_uppercase()
        .contains("KDE")
    {
        return true;
    }
    if let Ok(conn) = Connection::new_session() {
        let proxy = conn.with_proxy(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            Duration::from_millis(300),
        );
        let has: Result<(bool,), _> = proxy.method_call(
            "org.freedesktop.DBus",
            "NameHasOwner",
            (KWIN,),
        );
        return has.map(|r| r.0).unwrap_or(false);
    }
    false
}

fn kscreen_displays() -> Result<Vec<Display>, String> {
    let screen: KScreen = serde_json::from_str(&command("kscreen-doctor", &["-j"])?)
        .map_err(|error| error.to_string())?;
    let mut displays = Vec::new();
    for output in screen.outputs.into_iter().filter(|o| o.connected && o.enabled) {
        let Some(current_mode) = output
            .modes
            .iter()
            .find(|mode| mode.id == output.current_mode_id)
            .cloned()
        else {
            continue;
        };
        let mut modes: Vec<_> = output
            .modes
            .into_iter()
            .filter(|mode| mode.size == current_mode.size)
            .collect();
        modes.sort_by(|left, right| left.refresh_rate.total_cmp(&right.refresh_rate));
        let brightness = output
            .brightness
            .filter(|value| (0.0..=1.0).contains(value))
            .map(|value| (value * 100.0).round() as u8);
        let builtin = ["eDP-", "LVDS-", "DSI-"]
            .iter()
            .any(|prefix| output.name.starts_with(prefix));
        displays.push(Display {
            label: output.name.clone(),
            name: output.name,
            builtin,
            primary: builtin,
            current_mode,
            modes,
            brightness,
            hdr: output.hdr,
            backend: "kde-kscreen",
        });
    }
    if displays.is_empty() {
        return Err("KScreen reported no active displays".into());
    }
    displays.sort_by_key(|d| (!d.builtin, d.name.clone()));
    Ok(displays)
}

fn parse_xrandr_query(output: &str, brightness: Option<u8>) -> Vec<Display> {
    let mut displays = Vec::new();
    let mut cur_name: Option<String> = None;
    let mut cur_primary = false;
    let mut cur_size: Option<Dimensions> = None;
    let mut modes: Vec<Mode> = Vec::new();
    let mut current_mode: Option<Mode> = None;

    let flush = |displays: &mut Vec<Display>,
                 cur_name: &mut Option<String>,
                 cur_primary: &mut bool,
                 cur_size: &mut Option<Dimensions>,
                 modes: &mut Vec<Mode>,
                 current_mode: &mut Option<Mode>| {
        if let (Some(out_name), Some(cm)) = (cur_name.take(), current_mode.take()) {
            let mut same_res: Vec<Mode> = modes.drain(..).filter(|m| m.size == cm.size).collect();
            same_res.sort_by(|a, b| a.refresh_rate.total_cmp(&b.refresh_rate));
            let builtin = ["eDP", "LVDS", "DSI"].iter().any(|p| out_name.starts_with(p));
            displays.push(Display {
                label: out_name.clone(),
                name: out_name,
                builtin,
                primary: *cur_primary || builtin,
                current_mode: cm,
                modes: same_res,
                brightness,
                hdr: false,
                backend: "xrandr",
            });
        } else {
            cur_name.take();
            modes.clear();
            current_mode.take();
        }
        *cur_primary = false;
        *cur_size = None;
    };

    for line in output.lines() {
        if !line.starts_with(' ') && !line.starts_with('\t') {
            flush(&mut displays, &mut cur_name, &mut cur_primary, &mut cur_size, &mut modes, &mut current_mode);
            let mut tokens = line.split_whitespace();
            let Some(out_name) = tokens.next() else { continue };
            if tokens.next() != Some("connected") {
                continue;
            }
            let rest: Vec<&str> = tokens.collect();
            let active_geom = rest.iter().find_map(|tok| {
                let dims = tok.split('+').next()?;
                let (w, h) = dims.split_once('x')?;
                Some(Dimensions { width: w.parse().ok()?, height: h.parse().ok()? })
            });
            if let Some(size) = active_geom {
                cur_name = Some(out_name.to_owned());
                cur_primary = rest.contains(&"primary");
                cur_size = Some(size);
            }
        } else if cur_name.is_some() {
            let mut tokens = line.split_whitespace();
            let Some(res) = tokens.next() else { continue };
            let Some((w, h)) = res.split_once('x').and_then(|(w, h)| Some((w.parse::<u32>().ok()?, h.parse::<u32>().ok()?))) else {
                continue;
            };
            let size = Dimensions { width: w, height: h };
            for tok in tokens {
                let is_cur = tok.contains('*');
                let clean = tok.trim_end_matches(|c| c == '*' || c == '+' || c == 'i');
                let Ok(rate) = clean.parse::<f64>() else { continue };
                let mode = Mode {
                    id: format!("{w}x{h}@{rate:.2}"),
                    name: format!("{w}x{h}@{rate:.2}"),
                    refresh_rate: rate,
                    size: size.clone(),
                };
                if is_cur && cur_size.as_ref() == Some(&size) {
                    current_mode = Some(mode.clone());
                }
                modes.push(mode);
            }
        }
    }
    flush(&mut displays, &mut cur_name, &mut cur_primary, &mut cur_size, &mut modes, &mut current_mode);
    displays.sort_by_key(|d| (!d.builtin, !d.primary, d.name.clone()));
    displays
}

fn xrandr_displays() -> Result<Vec<Display>, String> {
    if std::env::var_os("DISPLAY").is_none() {
        return Err("DISPLAY unavailable".into());
    }
    let displays = parse_xrandr_query(&command("xrandr", &["--query"])?, backlight_percent());
    if displays.is_empty() {
        return Err("xrandr reported no active displays".into());
    }
    Ok(displays)
}

fn xrandr_set_rate(mode_id: &str, output: Option<&str>) -> Result<(), String> {
    let displays = xrandr_displays()?;
    let target = output
        .and_then(|name| displays.iter().find(|d| d.name == name))
        .or_else(|| displays.first())
        .ok_or("No active display")?;
    let mode = target
        .modes
        .iter()
        .find(|m| m.id == mode_id)
        .ok_or("Requested refresh mode not found on active monitor")?;
    let size = format!("{}x{}", mode.size.width, mode.size.height);
    let rate = format!("{:.2}", mode.refresh_rate);
    command("xrandr", &["--output", &target.name, "--mode", &size, "--rate", &rate])?;
    Ok(())
}

fn all_displays() -> Result<Vec<Display>, String> {
    if let Ok(displays) = mutter_displays() {
        return Ok(displays);
    }
    if is_kde_session() {
        return kscreen_displays();
    }
    if let Ok(displays) = xrandr_displays() {
        return Ok(displays);
    }
    Err("No supported display server API found (GNOME Mutter / KDE KScreen / xrandr)".into())
}

fn set_brightness(value: u8) -> Result<(), String> {
    if !(1..=100).contains(&value) {
        return Err("Brightness must be between 1 and 100".into());
    }
    if find_backlight().is_some() {
        match set_backlight_percent(value) {
            Ok(()) => return Ok(()),
            Err(err) if !is_kde_session() => return Err(err),
            Err(_) => {}
        }
    }
    if is_kde_session() {
        let displays = kscreen_displays()?;
        let target = displays.first().ok_or("No active display")?;
        let opt = format!("output.{}.brightness.{value}", target.name);
        command("kscreen-doctor", &[&opt])?;
        return Ok(());
    }
    Err("Backlight control is unavailable".into())
}

fn set_refresh_rate(mode_id: &str, output: Option<&str>) -> Result<(), String> {
    if mutter_displays().is_ok() {
        return mutter_set_rate(output, mode_id);
    }
    if is_kde_session() {
        let displays = kscreen_displays()?;
        let target = output
            .and_then(|name| displays.iter().find(|d| d.name == name))
            .or_else(|| displays.first())
            .ok_or("No active display")?;
        let opt = format!("output.{}.mode.{mode_id}", target.name);
        command("kscreen-doctor", &[&opt])?;
        for _ in 0..3 {
            if let Ok(check) = kscreen_displays() {
                if check
                    .iter()
                    .any(|d| d.name == target.name && d.current_mode.id == mode_id)
                {
                    return Ok(());
                }
            }
            thread::sleep(Duration::from_millis(150));
        }
        return Ok(());
    }
    if std::env::var_os("DISPLAY").is_some() {
        return xrandr_set_rate(mode_id, output);
    }
    Err("Refresh rate switching is unavailable on this desktop".into())
}

// ---------------- Touchpad (KDE KWin, GNOME/Cinnamon/MATE GSettings, X11 xinput) ----------------

#[derive(Serialize)]
struct Touchpad {
    path: String,
    enabled: bool,
    backend: &'static str,
}

struct GSettingsTouchpad {
    desktop_hint: &'static str,
    schema: &'static str,
    key: &'static str,
    on_val: &'static str,
    off_val: &'static str,
    backend: &'static str,
}

const GSETTINGS_TOUCHPAD: &[GSettingsTouchpad] = &[
    GSettingsTouchpad {
        desktop_hint: "cinnamon",
        schema: "org.cinnamon.desktop.peripherals.touchpad",
        key: "send-events",
        on_val: "enabled",
        off_val: "disabled",
        backend: "cinnamon-gsettings",
    },
    GSettingsTouchpad {
        desktop_hint: "mate",
        schema: "org.mate.peripherals-touchpad",
        key: "touchpad-enabled",
        on_val: "true",
        off_val: "false",
        backend: "mate-gsettings",
    },
    GSettingsTouchpad {
        desktop_hint: "gnome",
        schema: "org.gnome.desktop.peripherals.touchpad",
        key: "send-events",
        on_val: "enabled",
        off_val: "disabled",
        backend: "gnome-gsettings",
    },
];

fn desktop_gsettings_touchpad() -> Option<&'static GSettingsTouchpad> {
    let de = std::env::var("XDG_CURRENT_DESKTOP").unwrap_or_default().to_ascii_lowercase();
    if de.contains("cinnamon") {
        Some(&GSETTINGS_TOUCHPAD[0])
    } else if de.contains("mate") {
        Some(&GSETTINGS_TOUCHPAD[1])
    } else if de.is_empty() || ["gnome", "ubuntu", "unity", "pop", "budgie"].iter().any(|k| de.contains(k)) {
        Some(&GSETTINGS_TOUCHPAD[2])
    } else {
        None
    }
}

fn parse_xinput_touchpad_id(list_output: &str) -> Option<String> {
    list_output.lines().find_map(|line| {
        let lower = line.to_ascii_lowercase();
        if !(lower.contains("touchpad") || lower.contains("trackpad")) {
            return None;
        }
        let after = line.split("id=").nth(1)?;
        let id: String = after.chars().take_while(|c| c.is_ascii_digit()).collect();
        (!id.is_empty()).then_some(id)
    })
}

fn parse_xinput_device_enabled(props_output: &str) -> Option<bool> {
    props_output.lines().find_map(|line| {
        if !line.trim_start().starts_with("Device Enabled") {
            return None;
        }
        let val = line.rsplit(':').next()?.trim();
        match val {
            "1" => Some(true),
            "0" => Some(false),
            _ => None,
        }
    })
}

fn xinput_touchpad_get() -> Result<Touchpad, String> {
    if std::env::var_os("DISPLAY").is_none() {
        return Err("DISPLAY unavailable".into());
    }
    let list = command("xinput", &["list", "--short"])?;
    let id = parse_xinput_touchpad_id(&list).ok_or_else(|| "No xinput touchpad found".to_owned())?;
    let props = command("xinput", &["list-props", &id])?;
    let enabled = parse_xinput_device_enabled(&props)
        .ok_or_else(|| "Touchpad Device Enabled property unavailable".to_owned())?;
    Ok(Touchpad {
        path: format!("xinput:{id}"),
        enabled,
        backend: "xinput",
    })
}

fn xinput_touchpad_set(enabled: bool) -> Result<(), String> {
    let dev = xinput_touchpad_get()?;
    let id = dev.path.strip_prefix("xinput:").ok_or("Invalid xinput id")?;
    command("xinput", &[if enabled { "enable" } else { "disable" }, id])?;
    Ok(())
}

fn kde_touchpad(connection: &Connection) -> Result<Touchpad, String> {
    for node in entries("/sys/class/input") {
        let event = name(&node);
        if !event.starts_with("event") {
            continue;
        }
        let path = format!("/org/kde/KWin/InputDevice/{event}");
        let proxy = connection.with_proxy(KWIN, path.as_str(), DBUS_TIMEOUT);
        let Ok(is_touchpad) = proxy.get::<bool>(INPUT, "touchpad") else {
            continue;
        };
        let Ok(can_disable) = proxy.get::<bool>(INPUT, "supportsDisableEvents") else {
            continue;
        };
        if is_touchpad && can_disable {
            let enabled: bool = proxy
                .get(INPUT, "enabled")
                .map_err(|error| error.to_string())?;
            return Ok(Touchpad {
                path,
                enabled,
                backend: "kde-kwin",
            });
        }
    }
    Err("No toggleable KWin touchpad found".into())
}

fn touchpad_status() -> Result<Touchpad, String> {
    if is_kde_session() {
        let connection = Connection::new_session().map_err(|error| error.to_string())?;
        return kde_touchpad(&connection);
    }
    if let Some(cfg) = desktop_gsettings_touchpad() {
        if let Ok(out) = command("gsettings", &["get", cfg.schema, cfg.key]) {
            let trimmed = out.trim().trim_matches('\'');
            let _ = cfg.desktop_hint;
            return Ok(Touchpad {
                path: format!("{}/{}", cfg.schema, cfg.key),
                enabled: trimmed != cfg.off_val,
                backend: cfg.backend,
            });
        }
    }
    xinput_touchpad_get()
}

fn set_touchpad(enabled: bool) -> Result<(), String> {
    if is_kde_session() {
        let connection = Connection::new_session().map_err(|error| error.to_string())?;
        let device = kde_touchpad(&connection)?;
        connection
            .with_proxy(KWIN, device.path.as_str(), DBUS_TIMEOUT)
            .set(INPUT, "enabled", enabled)
            .map_err(|error| error.to_string())?;
        if kde_touchpad(&connection)?.enabled != enabled {
            return Err("KWin did not read back touchpad state".into());
        }
        return Ok(());
    }
    if let Some(cfg) = desktop_gsettings_touchpad() {
        let mode = if enabled { cfg.on_val } else { cfg.off_val };
        if command("gsettings", &["set", cfg.schema, cfg.key, mode]).is_ok() {
            return Ok(());
        }
    }
    xinput_touchpad_set(enabled)
}

// ---------------- NVIDIA on-demand ----------------

const GPU_METRIC_KEYS: &[&str] = &[
    "name",
    "temperature.gpu",
    "utilization.gpu",
    "memory.used",
    "memory.total",
    "power.draw",
    "enforced.power.limit",
    "clocks.current.sm",
    "clocks.current.memory",
];
const GPU_METRIC_KEYS_COMPAT: &[&str] = &[
    "name",
    "temperature.gpu",
    "utilization.gpu",
    "memory.used",
    "memory.total",
    "power.draw",
    "power.limit",
    "clocks.current.sm",
    "clocks.current.memory",
];

fn parse_gpu_metrics_with(output: &str, keys: &[&str]) -> Value {
    let field = |idx: usize| -> &'static str {
        match keys.get(idx).copied().unwrap_or("") {
            "name" => "name",
            "temperature.gpu" => "temperature_c",
            "utilization.gpu" => "utilization",
            "memory.used" => "memory_used_mib",
            "memory.total" => "memory_total_mib",
            "power.draw" => "power_draw_w",
            "enforced.power.limit" | "power.limit" => "enforced_power_limit_w",
            "clocks.current.sm" => "sm_clock_mhz",
            "clocks.current.memory" => "mem_clock_mhz",
            _ => "",
        }
    };
    let gpus: Vec<Value> = output
        .lines()
        .filter_map(|line| {
            let cells: Vec<&str> = line.split(',').map(str::trim).collect();
            if cells.len() != keys.len() {
                return None;
            }
            let mut row = serde_json::Map::new();
            for (idx, key) in keys.iter().enumerate() {
                let name = field(idx);
                match *key {
                    "name" => {
                        row.insert(name.to_owned(), json!(cells[idx].trim_matches('"')));
                    }
                    _ => {
                        let value = cells[idx]
                            .parse::<f64>()
                            .ok()
                            .filter(|v| v.is_finite())
                            .map(Value::from)
                            .unwrap_or(Value::Null);
                        row.insert(name.to_owned(), value);
                    }
                }
            }
            Some(Value::Object(row))
        })
        .collect();
    json!({"gpus": gpus})
}

#[cfg(test)]
fn parse_gpu_metrics(output: &str) -> Value {
    parse_gpu_metrics_with(output, GPU_METRIC_KEYS)
}

fn gpu_metrics() -> Result<Value, String> {
    let mut last_error = String::from("nvidia-smi GPU query failed");
    for keys in [GPU_METRIC_KEYS, GPU_METRIC_KEYS_COMPAT] {
        let query = format!("--query-gpu={}", keys.join(","));
        match command("nvidia-smi", &[&query, "--format=csv,noheader,nounits"]) {
            Ok(output) => {
                let parsed = parse_gpu_metrics_with(&output, keys);
                if parsed["gpus"].as_array().is_some_and(|gpus| !gpus.is_empty()) {
                    return Ok(parsed);
                }
                last_error = format!("Unexpected nvidia-smi GPU output: {output}");
            }
            Err(error) => last_error = error,
        }
    }
    Err(last_error)
}

fn status<T: Serialize>(result: Result<T, String>) -> Value {
    match result {
        Ok(value) => json!(value),
        Err(error) => json!({"error": error}),
    }
}

pub fn run(request: Request) -> Result<Value, String> {
    match request {
        Request::Read => {}
        Request::Gpu => return gpu_metrics(),
        Request::Power { value } => set_power(value)?,
        Request::Brightness { value } => set_brightness(value)?,
        Request::RefreshRate { value, output } => set_refresh_rate(&value, output.as_deref())?,
        Request::Touchpad { enabled } => set_touchpad(enabled)?,
    }
    let displays = all_displays();
    let primary_display = displays.as_ref().map(|list| list[0].clone()).map_err(|e| e.clone());
    Ok(json!({
        "power": status(power_status()),
        "display": status(primary_display),
        "displays": displays.unwrap_or_default(),
        "brightness": backlight_percent(),
        "touchpad": status(touchpad_status()),
    }))
}

#[cfg(test)]
mod tests {
    use super::{parse_gpu_metrics, parse_xinput_device_enabled, parse_xinput_touchpad_id, parse_xrandr_query};

    #[test]
    fn parses_nvidia_gpu_metrics_as_numbers() {
        let out = parse_gpu_metrics(
            "NVIDIA GeForce RTX 5090 Laptop GPU, 48, 25, 1600, 24463, 31.25, 95.00, 1890, 9001\n",
        );
        let g = &out["gpus"][0];
        assert_eq!(g["name"], "NVIDIA GeForce RTX 5090 Laptop GPU");
        assert_eq!(g["temperature_c"], 48.0);
        assert_eq!(g["utilization"], 25.0);
        assert_eq!(g["power_draw_w"], 31.25);
        assert_eq!(g["enforced_power_limit_w"], 95.0);
        assert_eq!(g["sm_clock_mhz"], 1890.0);
        assert_eq!(g["mem_clock_mhz"], 9001.0);
    }

    #[test]
    fn parses_nvidia_gpu_metrics_without_enforced_limit() {
        use super::parse_gpu_metrics_with;
        let out = parse_gpu_metrics_with(
            "NVIDIA GeForce RTX 3060 Laptop GPU, 44, 12, 700, 6144, 22.5, 80.00, 1500, 7001\n",
            super::GPU_METRIC_KEYS_COMPAT,
        );
        let g = &out["gpus"][0];
        assert_eq!(g["name"], "NVIDIA GeForce RTX 3060 Laptop GPU");
        assert_eq!(g["enforced_power_limit_w"], 80.0);
        assert_eq!(g["mem_clock_mhz"], 7001.0);
    }

    #[test]
    fn parses_xrandr_modes_and_rates() {
        let sample = "\
Screen 0: minimum 8 x 8, current 2560 x 1600, maximum 32767 x 32767
eDP-1 connected primary 2560x1600+0+0 (normal left) 344mm x 215mm
   2560x1600     240.00*+  60.00 +
   1920x1200      60.00
HDMI-1 disconnected (normal left)
";
        let list = parse_xrandr_query(sample, Some(80));
        assert_eq!(list.len(), 1);
        assert_eq!(list[0].name, "eDP-1");
        assert!(list[0].builtin);
        assert_eq!(list[0].current_mode.id, "2560x1600@240.00");
        assert_eq!(list[0].modes.len(), 2);
        assert_eq!(list[0].brightness, Some(80));
    }

    #[test]
    fn parses_xinput_touchpad_and_enabled_state() {
        let list = "\
⎡ Virtual core pointer                    \tid=2\t[master pointer  (3)]
⎜   ↳ ELAN0515:01 04F3:3140 Touchpad       \tid=14\t[slave  pointer  (2)]
";
        assert_eq!(parse_xinput_touchpad_id(list).as_deref(), Some("14"));
        let props = "Device 'ELAN0515':\n\tDevice Enabled (156):\t1\n";
        assert_eq!(parse_xinput_device_enabled(props), Some(true));
    }
}
