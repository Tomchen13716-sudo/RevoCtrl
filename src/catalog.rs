use serde::Serialize;
use serde_json::{json, Value};

pub const BRIGHTNESS_MAX: u8 = 50;
pub const USER_MODE: u8 = 0x33;

#[derive(Serialize)]
pub struct Effect {
    pub id: &'static str,
    pub label: &'static str,
    pub label_zh: &'static str,
    pub code: u8,
    pub color: bool,
}

const fn effect(
    id: &'static str,
    label: &'static str,
    label_zh: &'static str,
    code: u8,
    color: bool,
) -> Effect {
    Effect {
        id,
        label,
        label_zh,
        code,
        color,
    }
}

pub const KEYBOARD_EFFECTS: &[Effect] = &[
    effect("static", "Solid", "单色常亮", USER_MODE, true),
    effect("breathe", "Breathing", "单色呼吸", 0x02, true),
    effect("wave", "Wave", "波浪流光", 0x03, false),
    effect("reactive", "Reactive", "按键微光", 0x04, true),
    effect("rainbow", "Rainbow", "彩虹循环", 0x05, false),
    effect("ripple", "Ripple", "涟漪扩散", 0x06, false),
    effect("marquee", "Marquee", "全彩跑马", 0x09, false),
    effect("rain", "Rain", "随机雨滴", 0x0a, false),
    effect("aurora", "Aurora", "极光", 0x0e, false),
    effect("spark", "Fireworks", "烟花", 0x11, false),
    effect("off", "Off", "关闭", 0, false),
];

pub const CHASSIS_EFFECTS: &[Effect] = &[
    effect("static", "Solid", "单色常亮", 1, true),
    effect("breathe", "Breathing", "单色呼吸", 2, true),
    effect("rainbow-breathe", "Rainbow Breath", "彩虹呼吸", 2, false),
    effect("wave", "Rainbow Wave", "全彩波浪", 3, false),
    effect("collision", "Collision", "动态对撞", 4, false),
    effect("meteor", "Meteor", "流星", 6, true),
    effect("off", "Off", "关闭", 255, false),
];

pub struct Zone {
    pub id: &'static str,
    pub label: &'static str,
    pub label_zh: &'static str,
    pub selector: u8,
    pub palette: u8,
    pub capabilities: &'static [u8],
}

pub const ZONES: &[Zone] = &[
    Zone {
        id: "front",
        label: "Front Light Bar",
        label_zh: "前灯条",
        selector: 0x22,
        palette: 0,
        capabilities: &[1, 3, 4, 5, 7, 9, 11],
    },
    Zone {
        id: "logo",
        label: "Lid Logo",
        label_zh: "A 面徽标",
        selector: 0x23,
        palette: 3,
        capabilities: &[5, 8, 9, 10, 11],
    },
    Zone {
        id: "rear",
        label: "Rear Vent Light",
        label_zh: "出风口灯",
        selector: 0x21,
        palette: 1,
        capabilities: &[0, 2, 3, 4, 6, 7, 10, 11],
    },
];

#[derive(Serialize)]
pub struct Pump {
    pub id: &'static str,
    pub label: &'static str,
    pub label_zh: &'static str,
    pub duty: u8,
    #[serde(skip)]
    pub voltage: Option<u8>,
}

pub const PUMPS: &[Pump] = &[
    Pump {
        id: "7v",
        label: "7V Quiet",
        label_zh: "7 V 静音",
        duty: 45,
        voltage: Some(0x02),
    },
    Pump {
        id: "8v",
        label: "8V Balanced",
        label_zh: "8 V 均衡",
        duty: 60,
        voltage: Some(0x03),
    },
    Pump {
        id: "11v",
        label: "11V Performance",
        label_zh: "11 V 性能",
        duty: 80,
        voltage: Some(0x00),
    },
    Pump {
        id: "12v",
        label: "12V Full",
        label_zh: "12 V 全速",
        duty: 100,
        voltage: Some(0x01),
    },
    Pump {
        id: "off",
        label: "Pump Off",
        label_zh: "停泵",
        duty: 0,
        voltage: None,
    },
];

#[derive(Serialize)]
pub struct CoolerLight {
    pub id: &'static str,
    pub label: &'static str,
    pub label_zh: &'static str,
    pub color: bool,
    #[serde(skip)]
    pub code: Option<u8>,
}

pub const COOLER_LIGHTS: &[CoolerLight] = &[
    CoolerLight {
        id: "static",
        label: "Solid",
        label_zh: "单色常亮",
        color: true,
        code: Some(0),
    },
    CoolerLight {
        id: "breathe",
        label: "Breathing",
        label_zh: "单色呼吸",
        color: true,
        code: Some(1),
    },
    CoolerLight {
        id: "rainbow",
        label: "Rainbow Flow",
        label_zh: "彩色流光",
        color: false,
        code: Some(2),
    },
    CoolerLight {
        id: "rainbow-breathe",
        label: "Color Breath",
        label_zh: "彩色呼吸",
        color: false,
        code: Some(3),
    },
    CoolerLight {
        id: "off",
        label: "Off",
        label_zh: "关闭",
        color: false,
        code: None,
    },
];

pub fn snapshot() -> Value {
    let zones = ZONES
        .iter()
        .map(|zone| (zone.id, json!({ "en": zone.label, "zh": zone.label_zh })))
        .collect::<std::collections::BTreeMap<_, _>>();
    json!({
        "keyboard_max": BRIGHTNESS_MAX,
        "keyboard": KEYBOARD_EFFECTS,
        "chassis": CHASSIS_EFFECTS,
        "zones": zones,
        "pump": PUMPS,
        "cooler_lights": COOLER_LIGHTS
    })
}
