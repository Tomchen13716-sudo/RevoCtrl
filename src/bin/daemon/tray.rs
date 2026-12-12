//! Pure D-Bus StatusNotifierItem + com.canonical.dbusmenu implementation.
//! Zero GTK / AppIndicator dependencies -> keeps daemon RSS ~3-5 MB.

use dbus::{
    arg::{Append, Arg, IterAppend, PropMap, RefArg, Variant},
    blocking::Connection,
    channel::MatchingReceiver,
    message::MatchRule,
    Message, Path,
};
use std::{
    collections::HashMap,
    sync::{
        atomic::{AtomicBool, Ordering},
        Arc,
    },
    time::Duration,
};

const SNI_PATH: &str = "/StatusNotifierItem";
const MENU_PATH: &str = "/MenuBar";
const SNI_IFACE: &str = "org.kde.StatusNotifierItem";
const MENU_IFACE: &str = "com.canonical.dbusmenu";
const PROPS_IFACE: &str = "org.freedesktop.DBus.Properties";
const INTRO_IFACE: &str = "org.freedesktop.DBus.Introspectable";
const WATCHER_DEST: &str = "org.kde.StatusNotifierWatcher";
const WATCHER_PATH: &str = "/StatusNotifierWatcher";

#[derive(Clone)]
pub struct TraySnapshot {
    pub status_line: String,
    pub presets: Vec<(String, String)>,
    pub power_active: String,
    pub power_options: Vec<String>,
    pub zh: bool,
}

pub enum TrayAction {
    OpenUi(Option<&'static str>),
    ApplyPreset(String),
    SetPower(String),
    Quit,
}

fn build_icon_pixmap() -> (i32, i32, Vec<u8>) {
    let size = 24i32;
    let mut bytes = Vec::with_capacity((size * size * 4) as usize);
    let wf = [
        (4, 13), (6, 13), (8, 9), (10, 17), (12, 6), (14, 16), (16, 11), (18, 13), (20, 13),
    ];
    let dist_to_wave = |x: f32, y: f32| -> f32 {
        let mut best = 99.0f32;
        for w in wf.windows(2) {
            let (x1, y1) = (w[0].0 as f32, w[0].1 as f32);
            let (x2, y2) = (w[1].0 as f32, w[1].1 as f32);
            let dx = x2 - x1;
            let dy = y2 - y1;
            let t = (((x - x1) * dx + (y - y1) * dy) / (dx * dx + dy * dy)).clamp(0.0, 1.0);
            let px = x1 + t * dx;
            let py = y1 + t * dy;
            best = best.min(((x - px).powi(2) + (y - py).powi(2)).sqrt());
        }
        best
    };

    for y in 0..size {
        for x in 0..size {
            let fx = x as f32 + 0.5;
            let fy = y as f32 + 0.5;
            let cx = (fx - 12.0).abs() - 6.0;
            let cy = (fy - 12.0).abs() - 6.0;
            let sd = cx.max(0.0).hypot(cy.max(0.0)) + cx.max(cy).min(0.0) - 4.5;
            if sd > 0.8 {
                bytes.extend_from_slice(&[0, 0, 0, 0]);
                continue;
            }
            let alpha = ((0.8 - sd).clamp(0.0, 1.0) * 255.0) as u8;
            let wd = dist_to_wave(fx, fy);
            if wd < 1.25 {
                let mix = ((1.25 - wd) / 1.25).clamp(0.0, 1.0);
                let r = (10.0 + (255.0 - 10.0) * mix) as u8;
                let g = (132.0 + (255.0 - 132.0) * mix) as u8;
                let b = 255u8;
                bytes.extend_from_slice(&[alpha, r, g, b]);
            } else {
                let t = fy / 24.0;
                let r = (18.0 - t * 10.0) as u8;
                let g = (148.0 - t * 32.0) as u8;
                let b = (255.0 - t * 20.0) as u8;
                bytes.extend_from_slice(&[alpha, r, g, b]);
            }
        }
    }
    (size, size, bytes)
}

struct MenuItem {
    id: i32,
    props: PropMap,
    children: Vec<MenuItem>,
}

fn s_var(s: &str) -> Variant<Box<dyn RefArg>> {
    Variant(Box::new(s.to_owned()))
}

fn b_var(b: bool) -> Variant<Box<dyn RefArg>> {
    Variant(Box::new(b))
}

fn pick_label<'a>(zh: bool, en: &'a str, cn: &'a str) -> &'a str {
    if zh { cn } else { en }
}

fn build_menu(snap: &TraySnapshot) -> MenuItem {
    let mut items = Vec::new();
    let zh = snap.zh;

    let mut p_compact = PropMap::new();
    p_compact.insert("label".into(), s_var(pick_label(zh, "Open Compact Panel", "打开精简控制面板")));
    items.push(MenuItem { id: 1, props: p_compact, children: vec![] });

    let mut p_full = PropMap::new();
    p_full.insert("label".into(), s_var(pick_label(zh, "Open Full Control Center", "打开完整控制台")));
    items.push(MenuItem { id: 2, props: p_full, children: vec![] });

    let mut sep1 = PropMap::new();
    sep1.insert("type".into(), s_var("separator"));
    items.push(MenuItem { id: 3, props: sep1, children: vec![] });

    let mut p_stat = PropMap::new();
    p_stat.insert("label".into(), s_var(&snap.status_line));
    p_stat.insert("enabled".into(), b_var(false));
    items.push(MenuItem { id: 4, props: p_stat, children: vec![] });

    let mut sep2 = PropMap::new();
    sep2.insert("type".into(), s_var("separator"));
    items.push(MenuItem { id: 5, props: sep2, children: vec![] });

    if !snap.presets.is_empty() {
        let mut p_presets = PropMap::new();
        p_presets.insert("label".into(), s_var(pick_label(zh, "Apply Preset", "切换预设")));
        p_presets.insert("children-display".into(), s_var("submenu"));
        let children = snap
            .presets
            .iter()
            .enumerate()
            .take(30)
            .map(|(i, (_id, name))| {
                let mut cp = PropMap::new();
                cp.insert("label".into(), s_var(name));
                MenuItem {
                    id: 100 + i as i32,
                    props: cp,
                    children: vec![],
                }
            })
            .collect();
        items.push(MenuItem { id: 6, props: p_presets, children });
    }

    if !snap.power_options.is_empty() {
        let mut p_power = PropMap::new();
        p_power.insert("label".into(), s_var(pick_label(zh, "Power Profile", "电源模式")));
        p_power.insert("children-display".into(), s_var("submenu"));
        let children = snap
            .power_options
            .iter()
            .enumerate()
            .map(|(i, opt)| {
                let text = match opt.as_str() {
                    "power-saver" => pick_label(zh, "Power Saver", "省电"),
                    "balanced" => pick_label(zh, "Balanced", "均衡"),
                    "performance" => pick_label(zh, "Performance", "性能"),
                    other => other,
                };
                let mut cp = PropMap::new();
                cp.insert("label".into(), s_var(text));
                cp.insert("toggle-type".into(), s_var("radio"));
                cp.insert(
                    "toggle-state".into(),
                    Variant(Box::new(if *opt == snap.power_active { 1i32 } else { 0i32 })),
                );
                MenuItem {
                    id: 200 + i as i32,
                    props: cp,
                    children: vec![],
                }
            })
            .collect();
        items.push(MenuItem { id: 7, props: p_power, children });
    }

    let mut sep3 = PropMap::new();
    sep3.insert("type".into(), s_var("separator"));
    items.push(MenuItem { id: 8, props: sep3, children: vec![] });

    let mut p_quit = PropMap::new();
    p_quit.insert("label".into(), s_var(pick_label(zh, "Quit RevoCtrl", "退出 RevoCtrl")));
    items.push(MenuItem { id: 9, props: p_quit, children: vec![] });

    let mut root_props = PropMap::new();
    root_props.insert("children-display".into(), s_var("submenu"));
    MenuItem { id: 0, props: root_props, children: items }
}

fn find_item<'a>(node: &'a MenuItem, id: i32) -> Option<&'a MenuItem> {
    if node.id == id {
        return Some(node);
    }
    for c in &node.children {
        if let Some(found) = find_item(c, id) {
            return Some(found);
        }
    }
    None
}

impl Arg for MenuItem {
    const ARG_TYPE: dbus::arg::ArgType = dbus::arg::ArgType::Struct;
    fn signature() -> dbus::Signature<'static> {
        dbus::Signature::from("(ia{sv}av)")
    }
}

impl Append for MenuItem {
    fn append_by_ref(&self, ia: &mut IterAppend) {
        ia.append_struct(|s| {
            s.append(self.id);
            s.append(&self.props);
            s.append_array(&dbus::Signature::from("v"), |arr| {
                for child in &self.children {
                    arr.append_variant(&dbus::Signature::from("(ia{sv}av)"), |v| {
                        child.append_by_ref(v);
                    });
                }
            });
        });
    }
}

fn introspect_sni() -> &'static str {
    r#"<!DOCTYPE node PUBLIC "-//freedesktop//DTD D-BUS Object Introspection 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd">
<node>
  <interface name="org.freedesktop.DBus.Introspectable"><method name="Introspect"><arg name="data" type="s" direction="out"/></method></interface>
  <interface name="org.freedesktop.DBus.Properties">
    <method name="Get"><arg name="interface" type="s" direction="in"/><arg name="prop" type="s" direction="in"/><arg name="value" type="v" direction="out"/></method>
    <method name="GetAll"><arg name="interface" type="s" direction="in"/><arg name="props" type="a{sv}" direction="out"/></method>
  </interface>
  <interface name="org.kde.StatusNotifierItem">
    <method name="Activate"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="SecondaryActivate"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="ContextMenu"><arg name="x" type="i" direction="in"/><arg name="y" type="i" direction="in"/></method>
    <method name="Scroll"><arg name="delta" type="i" direction="in"/><arg name="orientation" type="s" direction="in"/></method>
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconPixmap" type="a(iiay)" access="read"/>
    <property name="Menu" type="o" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
  </interface>
</node>"#
}

fn introspect_menu() -> &'static str {
    r#"<!DOCTYPE node PUBLIC "-//freedesktop//DTD D-BUS Object Introspection 1.0//EN" "http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd">
<node>
  <interface name="org.freedesktop.DBus.Introspectable"><method name="Introspect"><arg name="data" type="s" direction="out"/></method></interface>
  <interface name="org.freedesktop.DBus.Properties">
    <method name="Get"><arg name="interface" type="s" direction="in"/><arg name="prop" type="s" direction="in"/><arg name="value" type="v" direction="out"/></method>
    <method name="GetAll"><arg name="interface" type="s" direction="in"/><arg name="props" type="a{sv}" direction="out"/></method>
  </interface>
  <interface name="com.canonical.dbusmenu">
    <method name="GetLayout"><arg name="parentId" type="i" direction="in"/><arg name="recursionDepth" type="i" direction="in"/><arg name="propertyNames" type="as" direction="in"/><arg name="revision" type="u" direction="out"/><arg name="layout" type="(ia{sv}av)" direction="out"/></method>
    <method name="GetGroupProperties"><arg name="ids" type="ai" direction="in"/><arg name="propertyNames" type="as" direction="in"/><arg name="properties" type="a(ia{sv})" direction="out"/></method>
    <method name="GetProperty"><arg name="id" type="i" direction="in"/><arg name="name" type="s" direction="in"/><arg name="value" type="v" direction="out"/></method>
    <method name="Event"><arg name="id" type="i" direction="in"/><arg name="eventId" type="s" direction="in"/><arg name="data" type="v" direction="in"/><arg name="timestamp" type="u" direction="in"/></method>
    <method name="EventGroup"><arg name="events" type="a(isvu)" direction="in"/><arg name="idErrors" type="ai" direction="out"/></method>
    <method name="AboutToShow"><arg name="id" type="i" direction="in"/><arg name="needUpdate" type="b" direction="out"/></method>
    <signal name="LayoutUpdated"><arg name="revision" type="u"/><arg name="parent" type="i"/></signal>
    <property name="Version" type="u" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
  </interface>
</node>"#
}

fn sni_props(icon: &(i32, i32, Vec<u8>), status_line: &str) -> PropMap {
    let mut map: PropMap = HashMap::new();
    map.insert("Category".into(), s_var("Hardware"));
    map.insert("Id".into(), s_var("revo-ctrl"));
    map.insert("Title".into(), s_var("RevoCtrl"));
    map.insert("Status".into(), s_var("Active"));
    map.insert("IconName".into(), s_var(""));
    map.insert("IconPixmap".into(), Variant(Box::new(vec![icon.clone()])));
    map.insert("Menu".into(), Variant(Box::new(Path::new(MENU_PATH).unwrap())));
    map.insert("ItemIsMenu".into(), b_var(false));
    let tooltip: (String, Vec<(i32, i32, Vec<u8>)>, String, String) = (
        String::new(),
        vec![],
        "RevoCtrl".to_owned(),
        status_line.to_owned(),
    );
    map.insert("ToolTip".into(), Variant(Box::new(tooltip)));
    map
}

fn menu_props() -> PropMap {
    let mut map: PropMap = HashMap::new();
    map.insert("Version".into(), Variant(Box::new(3u32)));
    map.insert("TextDirection".into(), s_var("ltr"));
    map.insert("Status".into(), s_var("normal"));
    map.insert("IconThemePath".into(), Variant(Box::new(Vec::<String>::new())));
    map
}

fn register_with_watcher(conn: &Connection, bus_name: &str) {
    let _ = conn
        .with_proxy(WATCHER_DEST, WATCHER_PATH, Duration::from_secs(2))
        .method_call::<(), _, _, _>(WATCHER_DEST, "RegisterStatusNotifierItem", (bus_name,));
}

pub fn run_tray(
    stop: Arc<AtomicBool>,
    get_snapshot: impl Fn() -> TraySnapshot + Send + 'static,
    on_action: impl Fn(TrayAction) + Send + 'static,
) {
    let Ok(conn) = Connection::new_session() else {
        eprintln!("[tray] session D-Bus unavailable");
        return;
    };
    let pid = std::process::id();
    let bus_name = format!("org.kde.StatusNotifierItem-{pid}-1");
    let _ = conn.request_name(&bus_name, false, true, false);
    register_with_watcher(&conn, &bus_name);

    let _ = conn.add_match_no_cb(
        "type='signal',interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='org.kde.StatusNotifierWatcher'",
    );

    let icon = build_icon_pixmap();
    let mut revision: u32 = 1;
    let mut current_snap = get_snapshot();
    let mut current_menu = build_menu(&current_snap);

    let mut rule = MatchRule::new();
    rule.msg_type = Some(dbus::MessageType::MethodCall);

    conn.start_receive(
        rule,
        Box::new(move |msg: Message, conn: &Connection| {
            let path = msg.path().map(|p| p.to_string()).unwrap_or_default();
            let iface = msg.interface().map(|i| i.to_string()).unwrap_or_default();
            let member = msg.member().map(|m| m.to_string()).unwrap_or_default();

            let reply = if iface == INTRO_IFACE && member == "Introspect" {
                let xml = if path == MENU_PATH {
                    introspect_menu()
                } else {
                    introspect_sni()
                };
                Some(msg.method_return().append1(xml))
            } else if path == SNI_PATH && iface == PROPS_IFACE {
                let props = sni_props(&icon, &current_snap.status_line);
                if member == "GetAll" {
                    Some(msg.method_return().append1(props))
                } else if member == "Get" {
                    let (_, prop_name): (Option<String>, Option<String>) = msg.get2();
                    if let Some(val) = prop_name.as_deref().and_then(|k| props.get(k)) {
                        Some(msg.method_return().append1(val))
                    } else {
                        Some(msg.error(
                            &dbus::strings::ErrorName::from("org.freedesktop.DBus.Error.InvalidArgs"),
                            c"Unknown property",
                        ))
                    }
                } else {
                    None
                }
            } else if path == SNI_PATH && iface == SNI_IFACE {
                match member.as_str() {
                    "Activate" => {
                        on_action(TrayAction::OpenUi(None));
                        Some(msg.method_return())
                    }
                    "SecondaryActivate" => {
                        on_action(TrayAction::OpenUi(Some("compact")));
                        Some(msg.method_return())
                    }
                    "ContextMenu" | "Scroll" => Some(msg.method_return()),
                    _ => None,
                }
            } else if path == MENU_PATH && iface == PROPS_IFACE {
                let props = menu_props();
                if member == "GetAll" {
                    Some(msg.method_return().append1(props))
                } else if member == "Get" {
                    let (_, prop_name): (Option<String>, Option<String>) = msg.get2();
                    if let Some(val) = prop_name.as_deref().and_then(|k| props.get(k)) {
                        Some(msg.method_return().append1(val))
                    } else {
                        Some(msg.error(
                            &dbus::strings::ErrorName::from("org.freedesktop.DBus.Error.InvalidArgs"),
                            c"Unknown property",
                        ))
                    }
                } else {
                    None
                }
            } else if path == MENU_PATH && iface == MENU_IFACE {
                match member.as_str() {
                    "AboutToShow" => {
                        current_snap = get_snapshot();
                        current_menu = build_menu(&current_snap);
                        revision = revision.wrapping_add(1);
                        let sig = Message::signal(
                            &Path::new(MENU_PATH).unwrap(),
                            &dbus::strings::Interface::new(MENU_IFACE).unwrap(),
                            &dbus::strings::Member::new("LayoutUpdated").unwrap(),
                        )
                        .append2(revision, 0i32);
                        let _ = conn.channel().send(sig);
                        Some(msg.method_return().append1(true))
                    }
                    "GetLayout" => {
                        let parent_id = msg.get1::<i32>().unwrap_or(0);
                        let node = find_item(&current_menu, parent_id).unwrap_or(&current_menu);
                        Some(msg.method_return().append2(revision, node))
                    }
                    "GetGroupProperties" => {
                        let ids = msg.get1::<Vec<i32>>().unwrap_or_default();
                        let mut out: Vec<(i32, &PropMap)> = Vec::new();
                        for id in ids {
                            if let Some(item) = find_item(&current_menu, id) {
                                out.push((item.id, &item.props));
                            }
                        }
                        Some(msg.method_return().append1(out))
                    }
                    "GetProperty" => {
                        let (id, name): (Option<i32>, Option<String>) = msg.get2();
                        if let Some(val) = id
                            .and_then(|i| find_item(&current_menu, i))
                            .and_then(|item| name.as_deref().and_then(|k| item.props.get(k)))
                        {
                            Some(msg.method_return().append1(val))
                        } else {
                            Some(msg.method_return().append1(s_var("")))
                        }
                    }
                    "Event" => {
                        let (id, event_id): (Option<i32>, Option<String>) = msg.get2();
                        if event_id.as_deref() == Some("clicked") {
                            match id.unwrap_or(-1) {
                                1 => on_action(TrayAction::OpenUi(Some("compact"))),
                                2 => on_action(TrayAction::OpenUi(Some("full"))),
                                9 => on_action(TrayAction::Quit),
                                n if (100..200).contains(&n) => {
                                    if let Some((pid, _)) = current_snap.presets.get((n - 100) as usize) {
                                        on_action(TrayAction::ApplyPreset(pid.clone()));
                                    }
                                }
                                n if (200..220).contains(&n) => {
                                    if let Some(opt) = current_snap.power_options.get((n - 200) as usize) {
                                        on_action(TrayAction::SetPower(opt.clone()));
                                    }
                                }
                                _ => {}
                            }
                        }
                        Some(msg.method_return())
                    }
                    "EventGroup" => {
                        let errs: Vec<i32> = Vec::new();
                        Some(msg.method_return().append1(errs))
                    }
                    _ => None,
                }
            } else {
                None
            };

            if let Some(r) = reply {
                let _ = conn.channel().send(r);
            }
            true
        }),
    );

    let sig_rule = MatchRule::new_signal("org.freedesktop.DBus", "NameOwnerChanged");
    let bus_name_sig = bus_name.clone();
    conn.start_receive(
        sig_rule,
        Box::new(move |msg: Message, conn: &Connection| {
            let (name, _old, new): (Option<String>, Option<String>, Option<String>) = msg.get3();
            if name.as_deref() == Some(WATCHER_DEST) && new.as_deref().is_some_and(|s| !s.is_empty())
            {
                register_with_watcher(conn, &bus_name_sig);
            }
            true
        }),
    );

    while !stop.load(Ordering::Acquire) {
        let _ = conn.process(Duration::from_millis(250));
    }
}
