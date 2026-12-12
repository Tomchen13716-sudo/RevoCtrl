pub mod catalog;
pub mod controls;
pub mod cooler;
pub mod fan;
pub mod fan_ec;
pub mod lighting;
pub mod linux;
pub mod pbo;
pub mod system;
pub mod telemetry;
pub mod tuning;
pub mod turbo;
pub mod tuxedo;

use serde::{Deserialize, Serialize};
use serde_json::Value;

#[derive(Clone, Copy, Debug, Deserialize, Eq, PartialEq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum Service {
    Lighting,
    Cooler,
    Turbo,
    Fan,
}

#[derive(Clone, Serialize)]
pub struct WorkerEvent {
    pub service: Service,
    pub kind: &'static str,
    pub data: Value,
}
