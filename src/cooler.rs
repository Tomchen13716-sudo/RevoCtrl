//! External BlueZ liquid cooler (LCT21001 / LCT22002) over Nordic UART Service.
//! Supports daemon-resident fan curve control so curves remain active when UI closes.

use crate::{
    catalog::{COOLER_LIGHTS, PUMPS},
    fan::{chip_temps, cpu_temp, curve_duty, gpu_temp, normalize, Point, Source},
    linux::{emit, request_line, rgb},
};
use dbus::{
    arg::{AppendAll, PropMap, ReadAll, Variant},
    blocking::{
        stdintf::org_freedesktop_dbus::{ObjectManager, PropertiesPropertiesChanged},
        Connection,
    },
    channel::Token,
    message::MatchRule,
    Path,
};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::{
    collections::{BTreeMap, HashMap},
    io,
    sync::mpsc::{self, Receiver, Sender, TryRecvError},
    thread,
    time::{Duration, Instant},
};

const BLUEZ: &str = "org.bluez";
const ADAPTER: &str = "org.bluez.Adapter1";
const DEVICE: &str = "org.bluez.Device1";
const SERVICE: &str = "org.bluez.GattService1";
const CHARACTERISTIC: &str = "org.bluez.GattCharacteristic1";
const PROPERTIES: &str = "org.freedesktop.DBus.Properties";
const NUS: &str = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
const TX: &str = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
const RX: &str = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";
const FLOW_CHANGED: u8 = 0x31;
const FLOW_QUERY: u8 = 0x32;
const SET_PUMP: u8 = 0x1c;
const SET_FAN: u8 = 0x1b;
const TANK_LED: u8 = 0x1e;
const RADIATOR_LED: u8 = 0x33;
const CALL_TIMEOUT: Duration = Duration::from_secs(4);
const WRITE_TIMEOUT: Duration = Duration::from_secs(3);
const POLL_INTERVAL: Duration = Duration::from_secs(3);
const FLOW_EXPIRY: Duration = Duration::from_secs(25);
const MIN_WRITE_GAP: Duration = Duration::from_millis(45);
const MAX_QUERY_FAILURES: u8 = 3;
const CURVE_INTERVAL: Duration = Duration::from_secs(2);
type Objects = HashMap<Path<'static>, HashMap<String, PropMap>>;
type Packet = [u8; 8];

#[derive(Serialize)]
struct Device {
    name: String,
    connected: bool,
    nearby: bool,
    known_model: bool,
}

#[derive(Clone, Serialize, Deserialize)]
pub struct CoolerCurve {
    pub enabled: bool,
    pub source: Source,
    pub points: Vec<Point>,
}

#[derive(Default)]
struct Link {
    path: String,
    name: String,
    firmware: String,
    fan: Option<u8>,
    pump: Option<String>,
    pump_duty: Option<u8>,
    owns_device: bool,
    tx: Option<String>,
    rx: Option<String>,
    watches: Vec<Token>,
    meter: Option<(u8, Instant)>,
    next_query: Option<Instant>,
    last_write: Option<Instant>,
    query_failures: u8,
    radiator: bool,
    curve: Option<CoolerCurve>,
    next_curve: Option<Instant>,
    last_curve_write: Option<Instant>,
}

enum Notice {
    Data(Vec<u8>),
    Disconnected,
}

pub struct Cooler {
    connection: Connection,
    devices: BTreeMap<String, Device>,
    link: Link,
    notify_tx: Sender<Notice>,
    notify_rx: Receiver<Notice>,
}

#[derive(Clone, Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum Request {
    List,
    Scan,
    Connect {
        path: String,
    },
    Disconnect,
    Pump {
        mode: String,
        duty: Option<u8>,
    },
    Fan {
        duty: u8,
    },
    FanCurve {
        enabled: bool,
        #[serde(default)]
        source: Source,
        #[serde(default)]
        points: Vec<Point>,
    },
    Lighting {
        mode: String,
        color: String,
        zone: Option<String>,
    },
}

fn packet(command: u8, params: &[u8]) -> Packet {
    let mut frame = [0; 8];
    frame[0] = 0xfe;
    frame[1] = command;
    frame[2..2 + params.len()].copy_from_slice(params);
    frame[7] = 0xef;
    frame
}

fn flow(payload: &[u8]) -> Option<u8> {
    if matches!(payload.len(), 5 | 8)
        && payload[0] == 0xfe
        && payload.last() == Some(&0xef)
        && matches!(payload[1], FLOW_CHANGED | FLOW_QUERY)
    {
        Some(payload[3])
    } else {
        None
    }
}

fn pump_packet(mode: &str, duty: Option<u8>) -> Result<(Packet, u8), String> {
    let pump = PUMPS
        .iter()
        .find(|pump| pump.id == mode)
        .ok_or("Unsupported pump mode")?;
    let duty = duty.unwrap_or(pump.duty);
    let params = match pump.voltage {
        Some(code) if (1..=100).contains(&duty) => [1, duty, code],
        None if duty == 0 => [0; 3],
        _ => return Err("Invalid pump duty cycle".into()),
    };
    Ok((packet(SET_PUMP, &params), duty))
}

fn flow_allows_fan(flow: Option<u8>) -> bool {
    flow != Some(0)
}

fn property<'a>(props: &'a PropMap, key: &str) -> Option<&'a str> {
    props.get(key)?.0.as_str()
}

fn has_flag(props: &PropMap, flag: &str) -> bool {
    props
        .get("Flags")
        .and_then(|value| value.0.as_iter())
        .is_some_and(|mut flags| flags.any(|value| value.as_str() == Some(flag)))
}

fn boolean(props: &PropMap, key: &str) -> bool {
    props.get(key).and_then(|value| value.0.as_i64()) == Some(1)
}

impl Cooler {
    pub fn new() -> Result<Self, String> {
        let connection =
            Connection::new_system().map_err(|error| format!("BlueZ unavailable: {error}"))?;
        let (notify_tx, notify_rx) = mpsc::channel();
        Ok(Self {
            connection,
            devices: BTreeMap::new(),
            link: Link::default(),
            notify_tx,
            notify_rx,
        })
    }

    fn call<R: ReadAll, A: AppendAll>(
        &self,
        path: &str,
        interface: &str,
        method: &str,
        args: A,
        wait: Duration,
    ) -> Result<R, String> {
        self.connection
            .with_proxy(BLUEZ, path, wait)
            .method_call(interface, method, args)
            .map_err(|error| error.to_string())
    }

    fn objects(&self) -> Result<Objects, String> {
        self.connection
            .with_proxy(BLUEZ, "/", CALL_TIMEOUT)
            .get_managed_objects()
            .map_err(|error| error.to_string())
    }

    fn list(&mut self, scan: bool) -> Result<Value, String> {
        let mut objects = self.objects()?;
        if scan {
            let adapter = objects
                .iter()
                .filter(|(_, data)| {
                    data.get(ADAPTER)
                        .is_some_and(|props| boolean(props, "Powered"))
                })
                .map(|(path, _)| path.to_string())
                .min()
                .ok_or("No powered Bluetooth adapter found")?;
            self.call::<(), _>(&adapter, ADAPTER, "StartDiscovery", (), CALL_TIMEOUT)?;
            thread::sleep(Duration::from_secs(5));
            let result = self.objects();
            let stopped = self.call::<(), _>(&adapter, ADAPTER, "StopDiscovery", (), CALL_TIMEOUT);
            objects = result?;
            stopped?;
        }
        self.devices = objects
            .into_iter()
            .filter_map(|(path, interfaces)| {
                let device = interfaces.get(DEVICE)?;
                let name = property(device, "Name")?;
                let upper = name.to_ascii_uppercase();
                if !["COOLING", "LCT", "CS_"]
                    .iter()
                    .any(|prefix| upper.starts_with(prefix))
                {
                    return None;
                }
                Some((
                    path.to_string(),
                    Device {
                        name: name.into(),
                        connected: boolean(device, "Connected"),
                        nearby: scan && device.contains_key("RSSI"),
                        known_model: upper.contains("LCT21001") || upper.contains("LCT22002"),
                    },
                ))
            })
            .collect();
        Ok(json!({"event": "devices", "devices": self.devices}))
    }

    fn watch(&mut self, path: &str, characteristic: bool) -> Result<(), String> {
        let path = Path::new(path.to_owned()).map_err(|error| error.to_string())?;
        let rule = MatchRule::new_signal(PROPERTIES, "PropertiesChanged")
            .with_sender(BLUEZ)
            .with_path(path);
        let notices = self.notify_tx.clone();
        let token = self
            .connection
            .add_match(rule, move |signal: PropertiesPropertiesChanged, _, _| {
                if characteristic && signal.interface_name == CHARACTERISTIC {
                    if let Some(value) = signal.changed_properties.get("Value") {
                        if let Some(payload) = value.0.as_iter() {
                            let bytes: Option<Vec<_>> = payload
                                .map(|byte| u8::try_from(byte.as_u64()?).ok())
                                .collect();
                            if let Some(bytes) = bytes {
                                let _ = notices.send(Notice::Data(bytes));
                            }
                        }
                    }
                } else if !characteristic
                    && signal.interface_name == DEVICE
                    && signal.changed_properties.contains_key("Connected")
                    && !boolean(&signal.changed_properties, "Connected")
                {
                    let _ = notices.send(Notice::Disconnected);
                }
                true
            })
            .map_err(|error| error.to_string())?;
        self.link.watches.push(token);
        Ok(())
    }

    fn connect_channels(&mut self, path: &str) -> Result<(), String> {
        let address = Path::new(path.to_owned()).map_err(|error| error.to_string())?;
        let mut objects = self.objects()?;
        let device = objects
            .get(&address)
            .and_then(|data| data.get(DEVICE))
            .ok_or("Cooler offline; please scan again")?;
        if !boolean(device, "Connected") {
            self.call::<(), _>(path, DEVICE, "Connect", (), Duration::from_secs(9))?;
            self.link.owns_device = true;
        }
        for _ in 0..16 {
            objects = self.objects()?;
            if objects
                .get(&address)
                .and_then(|data| data.get(DEVICE))
                .is_some_and(|device| boolean(device, "ServicesResolved"))
            {
                break;
            }
            thread::sleep(Duration::from_millis(250));
        }
        let uart = objects
            .iter()
            .find(|(_, data)| {
                data.get(SERVICE).is_some_and(|props| {
                    property(props, "UUID") == Some(NUS) && property(props, "Device") == Some(path)
                })
            })
            .map(|(path, _)| path.to_string())
            .ok_or("Device has no Nordic UART cooler service")?;
        let characteristic = |uuid, flag| {
            objects
                .iter()
                .find(|(_, data)| {
                    data.get(CHARACTERISTIC).is_some_and(|props| {
                        property(props, "Service") == Some(uart.as_str())
                            && property(props, "UUID") == Some(uuid)
                            && has_flag(props, flag)
                    })
                })
                .map(|(path, _)| path.to_string())
                .ok_or("Device missing cooler TX/RX characteristics")
        };
        let tx = characteristic(TX, "write-without-response")?;
        let rx = characteristic(RX, "notify")?;
        self.watch(&rx, true)?;
        self.watch(path, false)?;
        self.call::<(), _>(&rx, CHARACTERISTIC, "StartNotify", (), CALL_TIMEOUT)?;
        self.link.tx = Some(tx);
        self.link.rx = Some(rx);
        self.write(b"sw")?;
        thread::sleep(Duration::from_millis(350));
        self.query_flow()?;
        Ok(())
    }

    fn connect(&mut self, path: &str) -> Result<Value, String> {
        let name = self
            .devices
            .get(path)
            .ok_or("Scan and select a cooler first")?
            .name
            .clone();
        self.disconnect();
        self.link.path = path.into();
        self.link.name = name.clone();
        self.link.radiator = name.to_ascii_uppercase().contains("LCT22002");
        if let Err(error) = self.connect_channels(path) {
            self.disconnect();
            return Err(error);
        }
        Ok(json!({"event": "connected", "name": name, "path": path, "radiator": self.link.radiator}))
    }

    pub fn disconnect(&mut self) {
        let old = std::mem::take(&mut self.link);
        for token in old.watches {
            let _ = self.connection.remove_match(token);
        }
        if let Some(rx) = old.rx {
            let _ = self.call::<(), _>(&rx, CHARACTERISTIC, "StopNotify", (), WRITE_TIMEOUT);
        }
        if old.owns_device {
            let _ = self.call::<(), _>(&old.path, DEVICE, "Disconnect", (), WRITE_TIMEOUT);
        }
        while self.notify_rx.try_recv().is_ok() {}
    }

    fn write(&mut self, bytes: &[u8]) -> Result<(), String> {
        let tx = self.link.tx.as_deref().ok_or("Cooler not connected")?.to_owned();
        if let Some(prev) = self.link.last_write {
            if let Some(rem) = MIN_WRITE_GAP.checked_sub(prev.elapsed()) {
                thread::sleep(rem);
            }
        }
        let mut options = PropMap::new();
        options.insert("type".into(), Variant(Box::new("command".to_owned())));
        let res = self.call(
            &tx,
            CHARACTERISTIC,
            "WriteValue",
            (bytes.to_vec(), options),
            WRITE_TIMEOUT,
        );
        self.link.last_write = Some(Instant::now());
        if res.is_ok() {
            self.link.query_failures = 0;
        }
        res
    }

    fn query_flow(&mut self) -> Result<(), String> {
        self.write(&packet(FLOW_QUERY, &[]))?;
        self.link.next_query = Some(Instant::now() + POLL_INTERVAL);
        Ok(())
    }

    fn latest_flow(&self) -> Option<u8> {
        self.link
            .meter
            .filter(|(_, timestamp)| timestamp.elapsed() <= FLOW_EXPIRY)
            .map(|(meter, _)| meter)
    }

    fn set_lighting(&mut self, mode: &str, zone: &str, color: &str) -> Result<(), String> {
        let channels: &[u8] = match (zone, self.link.radiator) {
            ("all", true) => &[TANK_LED, RADIATOR_LED],
            ("all" | "tank", _) => &[TANK_LED],
            ("radiator", true) => &[RADIATOR_LED],
            _ => return Err("Lighting zone unavailable on this cooler".into()),
        };
        let mode = COOLER_LIGHTS
            .iter()
            .find(|effect| effect.id == mode)
            .ok_or("Invalid cooler lighting mode")?;
        let [red, green, blue] = rgb(color)?;
        let params = match mode.code {
            Some(code) if red != 0 || green != 0 || blue != 0 => [1, red, green, blue, code],
            None => [0; 5],
            _ => return Err("Choose a non-black color or select Off".into()),
        };
        for channel in channels.iter().copied() {
            self.write(&packet(channel, &params))?;
        }
        Ok(())
    }

    fn apply_fan_duty(&mut self, duty: u8) -> Result<(), String> {
        if duty > 100 {
            return Err("Fan duty must be 0–100".into());
        }
        if !flow_allows_fan(self.latest_flow()) {
            return Err("Cooler fan is only adjustable while coolant is flowing".into());
        }
        self.write(&packet(SET_FAN, &[u8::from(duty > 0), duty]))?;
        self.link.fan = Some(duty);
        if self.latest_flow().is_none() {
            self.link.next_query = Some(Instant::now());
        }
        Ok(())
    }

    pub fn apply(&mut self, request: Request) -> Result<Value, String> {
        match request {
            Request::List => self.list(false),
            Request::Scan => self.list(true),
            Request::Connect { path } => self.connect(&path),
            Request::Disconnect => {
                self.disconnect();
                Ok(json!({"event": "disconnected", "reason": "Monitoring stopped"}))
            }
            Request::Pump { mode, duty } => {
                let (frame, duty) = pump_packet(&mode, duty)?;
                self.write(&frame)?;
                self.link.pump = Some(mode.clone());
                self.link.pump_duty = Some(duty);
                if self.latest_flow().is_none() {
                    self.link.next_query = Some(Instant::now());
                }
                Ok(json!({"event": "sent", "component": "pump", "value": mode, "duty": duty}))
            }
            Request::Fan { duty } => {
                self.apply_fan_duty(duty)?;
                if let Some(curve) = self.link.curve.as_mut() {
                    curve.enabled = false;
                }
                self.link.next_curve = None;
                Ok(json!({"event": "sent", "component": "fan", "value": duty}))
            }
            Request::FanCurve {
                enabled,
                source,
                points,
            } => {
                let pts = normalize(points);
                if enabled && pts.len() < 2 {
                    return Err("Cooler fan curve needs at least 2 points".into());
                }
                self.link.curve = Some(CoolerCurve {
                    enabled,
                    source,
                    points: pts,
                });
                self.link.next_curve = enabled.then(Instant::now);
                self.tick_curve();
                Ok(json!({"event": "sent", "component": "fan_curve", "enabled": enabled}))
            }
            Request::Lighting { mode, color, zone } => {
                let zone = zone.as_deref().unwrap_or("all");
                self.set_lighting(&mode, zone, &color)?;
                Ok(json!({"event": "sent", "component": "lighting", "value": mode, "zone": zone}))
            }
        }
    }

    fn tick_curve(&mut self) -> Option<Value> {
        let curve = self.link.curve.clone()?;
        if !curve.enabled || !flow_allows_fan(self.latest_flow()) {
            return None;
        }
        let temps = chip_temps(std::path::Path::new("/sys/class/hwmon"));
        let temp = match curve.source {
            Source::Cpu => cpu_temp(&temps),
            Source::Gpu => gpu_temp(&temps),
        }?;
        let target = curve_duty(&curve.points, temp);
        let cur = self.link.fan;
        let changed_enough = cur.is_none_or(|v| (target as i32 - v as i32).abs() >= 3);
        let expired = self
            .link
            .last_curve_write
            .is_none_or(|t| t.elapsed() >= Duration::from_secs(8));
        if cur == Some(target) || (!changed_enough && !expired) {
            return None;
        }
        if self.apply_fan_duty(target).is_ok() {
            self.link.last_curve_write = Some(Instant::now());
            return Some(json!({"event": "sent", "component": "fan", "value": target}));
        }
        None
    }

    pub fn pump_step_process(&mut self, max_wait: Duration) -> Vec<Value> {
        let mut events = Vec::new();
        let _ = self.connection.process(max_wait);
        while let Ok(notice) = self.notify_rx.try_recv() {
            match notice {
                Notice::Disconnected => {
                    self.disconnect();
                    events.push(json!({"event": "disconnected", "reason": "Bluetooth disconnected"}));
                }
                Notice::Data(payload) => {
                    self.link.query_failures = 0;
                    if let Some(meter) = flow(&payload) {
                        self.link.meter = Some((meter, Instant::now()));
                        events.push(json!({"event": "water_flow", "meter": meter}));
                    } else if let Some(version) = payload.strip_prefix(b"MCU F/W Version: ") {
                        let ver = String::from_utf8_lossy(version).trim().to_owned();
                        self.link.firmware = ver.clone();
                        events.push(json!({"event": "firmware", "version": ver}));
                    }
                }
            }
        }
        if self.link.meter.is_some() && self.latest_flow().is_none() {
            self.link.meter = None;
            events.push(json!({"event": "water_flow", "meter": null}));
        }
        if self
            .link
            .next_query
            .is_some_and(|due| due <= Instant::now())
        {
            if let Err(error) = self.query_flow() {
                self.link.query_failures = self.link.query_failures.saturating_add(1);
                if self.link.query_failures >= MAX_QUERY_FAILURES {
                    self.disconnect();
                    events.push(json!({"event": "disconnected", "reason": error}));
                } else {
                    self.link.next_query = Some(Instant::now() + POLL_INTERVAL);
                }
            }
        }
        if self
            .link
            .next_curve
            .is_some_and(|due| due <= Instant::now())
        {
            self.link.next_curve = Some(Instant::now() + CURVE_INTERVAL);
            if let Some(ev) = self.tick_curve() {
                events.push(ev);
            }
        }
        events
    }

    pub fn state(&self) -> Value {
        json!({
            "connected": self.link.rx.is_some(),
            "name": self.link.name,
            "path": self.link.path,
            "firmware": self.link.firmware,
            "radiator": self.link.radiator,
            "meter": self.latest_flow(),
            "fan": self.link.fan,
            "pump": self.link.pump,
            "pump_duty": self.link.pump_duty,
            "curve": self.link.curve,
            "devices": self.devices,
        })
    }

    pub fn is_connected(&self) -> bool {
        self.link.rx.is_some()
    }

    pub fn auto_connect_if_idle(&mut self) -> Option<Value> {
        if self.link.rx.is_some() {
            return None;
        }
        let _ = self.list(false);
        let mut candidates: Vec<(String, bool)> = self
            .devices
            .iter()
            .filter(|(_, d)| d.known_model)
            .map(|(p, d)| (p.clone(), d.connected))
            .collect();
        candidates.sort_by_key(|(_, connected)| !*connected);
        if let Some((path, true)) = candidates.first() {
            if let Ok(ev) = self.connect(&path.clone()) {
                return Some(ev);
            }
        }
        None
    }

    fn process_notices(&mut self) -> io::Result<()> {
        for ev in self.pump_step_process(Duration::from_millis(0)) {
            emit(&ev)?;
        }
        Ok(())
    }

    fn ensure_link(&mut self) -> Result<(), String> {
        if self.link.rx.is_some() {
            return Ok(());
        }
        let _ = self.list(false);
        let mut candidates: Vec<(String, bool)> = self
            .devices
            .iter()
            .filter(|(_, device)| device.known_model)
            .map(|(path, device)| (path.clone(), device.connected))
            .collect();
        candidates.sort_by_key(|(_, connected)| !*connected);
        let path = match candidates.first() {
            Some((path, _)) => path.clone(),
            None => {
                self.list(true)?;
                self.devices
                    .iter()
                    .find(|(_, device)| device.known_model)
                    .map(|(path, _)| path.clone())
                    .ok_or_else(|| "No water cooler discovered".to_owned())?
            }
        };
        self.connect(&path).map(|_| ())
    }

    fn wait_meter(&mut self, millis: u64) {
        let deadline = Instant::now() + Duration::from_millis(millis);
        while Instant::now() < deadline {
            let _ = self.pump_step_process(Duration::from_millis(100));
            if self.latest_flow().is_some() {
                break;
            }
        }
    }

    fn handle_value(&mut self, value: Value) -> Value {
        let request: Request = match serde_json::from_value(value) {
            Ok(request) => request,
            Err(error) => {
                return json!({"event": "error", "message": format!("Invalid request: {error}")})
            }
        };
        let needs_link = matches!(
            request,
            Request::Fan { .. }
                | Request::Pump { .. }
                | Request::Lighting { .. }
                | Request::FanCurve { enabled: true, .. }
        );
        if needs_link {
            if let Err(error) = self.ensure_link() {
                let mut reply = json!({"event": "error", "message": error});
                reply["state"] = self.state();
                return reply;
            }
            if matches!(request, Request::Fan { .. } | Request::Pump { .. }) {
                self.wait_meter(3000);
            }
        }
        let mut reply = match self.apply(request) {
            Ok(reply) => reply,
            Err(error) => json!({"event": "error", "message": error}),
        };
        reply["state"] = self.state();
        reply
    }
}

impl Drop for Cooler {
    fn drop(&mut self) {
        self.disconnect();
    }
}

const SOCKET_NAME: &str = "revo-ctrl-cooler.sock";

pub fn socket_path() -> std::path::PathBuf {
    if let Ok(xdg) = std::env::var("XDG_RUNTIME_DIR") {
        if !xdg.is_empty() {
            return std::path::PathBuf::from(xdg).join(SOCKET_NAME);
        }
    }
    let uid = unsafe { libc::geteuid() };
    let run_user = std::path::PathBuf::from(format!("/run/user/{uid}"));
    if run_user.is_dir() {
        return run_user.join(SOCKET_NAME);
    }
    crate::linux::config_home().join("revo-ctrl").join(SOCKET_NAME)
}

fn serve(mut cooler: Cooler, socket: &std::path::Path) -> Result<(), String> {
    let _ = std::fs::remove_file(socket);
    if let Some(parent) = socket.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    let listener = std::os::unix::net::UnixListener::bind(socket)
        .map_err(|error| format!("Cannot bind {}: {error}", socket.display()))?;
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = std::fs::set_permissions(socket, std::fs::Permissions::from_mode(0o600));
    }
    listener
        .set_nonblocking(true)
        .map_err(|error| error.to_string())?;
    let mut running = true;
    while running {
        match listener.accept() {
            Ok((stream, _)) => {
                use std::io::{BufReader, Write};
                let _ = stream.set_read_timeout(Some(Duration::from_secs(6)));
                let mut reader = BufReader::new(&stream);
                let Ok(Some(bytes)) = crate::linux::request_line(&mut reader) else {
                    continue;
                };
                let line = String::from_utf8_lossy(&bytes);
                let value: Value = serde_json::from_str(line.trim()).unwrap_or_else(|_| json!({}));
                let action = value.get("action").and_then(Value::as_str).unwrap_or("list");
                let reply = if action == "stop" {
                    running = false;
                    json!({"event": "closed", "state": cooler.state()})
                } else {
                    cooler.handle_value(if action == "status" {
                        json!({"action": "list"})
                    } else {
                        value
                    })
                };
                let mut bytes = serde_json::to_vec(&reply).unwrap_or_default();
                bytes.push(b'\n');
                let _ = (&stream).write_all(&bytes);
            }
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => {}
            Err(error) => return Err(error.to_string()),
        }
        cooler.pump_step_process(Duration::from_millis(80));
    }
    cooler.disconnect();
    let _ = std::fs::remove_file(socket);
    Ok(())
}

pub fn serve_default() -> Result<(), String> {
    let cooler = Cooler::new()?;
    serve(cooler, &socket_path())
}

pub fn ask(request: &Value) -> Result<Value, String> {
    use std::io::{BufRead, BufReader, Write};
    let socket = socket_path();
    let mut stream = std::os::unix::net::UnixStream::connect(&socket)
        .map_err(|error| format!("Cooler daemon not running ({}): {error}", socket.display()))?;
    stream
        .set_read_timeout(Some(Duration::from_secs(12)))
        .map_err(|error| error.to_string())?;
    let mut line = serde_json::to_vec(request).map_err(|error| error.to_string())?;
    line.push(b'\n');
    stream.write_all(&line).map_err(|error| error.to_string())?;
    let mut reply = String::new();
    BufReader::new(&stream)
        .read_line(&mut reply)
        .map_err(|error| error.to_string())?;
    if reply.trim().is_empty() {
        return Err("Cooler daemon returned empty response".to_owned());
    }
    serde_json::from_str(reply.trim())
        .map_err(|error| format!("Invalid cooler reply: {error}"))
}

pub fn ensure_daemon(helper: &std::path::Path) -> Result<(), String> {
    if std::os::unix::net::UnixStream::connect(socket_path()).is_ok() {
        return Ok(());
    }
    let _ = std::fs::remove_file(socket_path());
    std::process::Command::new(helper)
        .arg("--cooler-daemon")
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null())
        .spawn()
        .map_err(|error| format!("Cannot spawn cooler daemon: {error}"))?;
    for _ in 0..60 {
        if std::os::unix::net::UnixStream::connect(socket_path()).is_ok() {
            return Ok(());
        }
        thread::sleep(Duration::from_millis(250));
    }
    Err("Cooler daemon did not become ready within 15s".to_owned())
}

pub fn cli_request(helper: &std::path::Path, request: Value) -> Result<Value, String> {
    ensure_daemon(helper)?;
    ask(&request)
}

pub fn run(list_only: bool) -> Result<(), String> {
    let mut cooler = Cooler::new()?;
    if list_only {
        return emit(&cooler.list(false)?).map_err(|error| error.to_string());
    }
    let (send, receive) = mpsc::sync_channel(16);
    thread::spawn(move || {
        let mut input = io::stdin().lock();
        loop {
            match request_line(&mut input) {
                Ok(Some(line)) => {
                    let request = serde_json::from_slice(&line).map_err(|error| error.to_string());
                    if send.send(request).is_err() {
                        break;
                    }
                }
                Ok(None) => break,
                Err(error) => {
                    let _ = send.send(Err(error.to_string()));
                    break;
                }
            }
        }
    });
    loop {
        match receive.try_recv() {
            Ok(request) => {
                let reply = request
                    .and_then(|request| cooler.apply(request))
                    .unwrap_or_else(|error| json!({"event": "error", "message": error}));
                emit(&reply).map_err(|error| error.to_string())?;
            }
            Err(TryRecvError::Empty) => {}
            Err(TryRecvError::Disconnected) => return Ok(()),
        }
        cooler.process_notices().map_err(|error| error.to_string())?;
        thread::sleep(Duration::from_millis(60));
    }
}

#[cfg(test)]
mod tests {
    use super::flow_allows_fan;

    #[test]
    fn flow_gate_blocks_only_confirmed_no_flow() {
        assert!(!flow_allows_fan(Some(0)));
        assert!(flow_allows_fan(Some(1)));
        assert!(flow_allows_fan(Some(2)));
        assert!(flow_allows_fan(None));
    }
}
