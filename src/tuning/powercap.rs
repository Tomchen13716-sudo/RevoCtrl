//! Linux RAPL reports power in microwatts and energy in microjoules.
use super::{cli_watt, linux, valid_sysfs_id, write_node, PowerDomainRequest, PowerRequest, Report};
use serde_json::{json, Value};
use std::path::Path;

fn limit_node(index: u32) -> String {
    format!("constraint_{index}_power_limit_uw")
}

pub(super) fn status(root: &Path) -> Value {
    let mut domains = Vec::new();
    for dir in linux::entries(root) {
        if !dir.is_dir() || !linux::name(&dir).contains("rapl") {
            continue;
        }
        let read = |node: &str| linux::text(dir.join(node));
        let number = |node: &str| read(node).and_then(|value| value.parse::<u64>().ok());
        let mut constraints = Vec::new();
        for index in 0..4_u32 {
            let limit = limit_node(index);
            if !dir.join(&limit).is_file() {
                continue;
            }
            constraints.push(json!({
                "index": index,
                "name": read(&format!("constraint_{index}_name")),
                "min_power_uw": number(&format!("constraint_{index}_min_power_uw")),
                "current_uw": number(&limit),
                "max_window_us": number(&format!("constraint_{index}_max_window_us")),
                "max_power_uw": number(&format!("constraint_{index}_max_power_uw")),
            }));
        }
        if constraints.is_empty() {
            continue;
        }
        domains.push(json!({
            "id": linux::name(&dir),
            "label": read("name").unwrap_or_default(),
            "enabled": read("enabled").map(|value| value.trim() == "1").unwrap_or(false),
            "max_energy_range_uj": number("max_energy_range_uj"),
            "constraints": constraints,
        }));
    }
    json!({ "available": !domains.is_empty(), "domains": domains })
}

fn write_limit(dir: &Path, domain: &PowerDomainRequest, mw: u64) -> Result<String, String> {
    let index = domain.constraint.unwrap_or(0);
    let path = dir.join(limit_node(index));
    let read = |key: &str| linux::text(dir.join(format!("constraint_{index}_{key}")));
    let uw = mw.checked_mul(1000).ok_or("Power limit overflows microwatts")?;
    if let Some(name) = &domain.constraint_name {
        // A saved constraint index may be reused by a different firmware.
        if linux::text(dir.join("name")).as_deref() != Some("package-0")
            || read("name").as_ref() != Some(name)
            || !matches!(name.as_str(), "long_term" | "short_term" | "peak_power")
        {
            return Err(format!("CPU power constraint {name} is no longer available"));
        }
        let bound = |key| read(key).and_then(|s| s.parse::<u64>().ok()).filter(|v| *v > 0);
        if uw == 0 || bound("min_power_uw").is_some_and(|lo| uw < lo)
            || bound("max_power_uw").is_some_and(|hi| uw > hi)
        {
            return Err(format!("{mw} mW outside the CPU power range for {name}"));
        }
    }
    let back = write_node(&path, &uw.to_string())?;
    // RAPL can quantize to hardware steps. Reject a missing or unrelated readback.
    if domain.constraint_name.is_some()
        && !back.parse::<u64>().is_ok_and(|actual| actual > 0 && actual.abs_diff(uw) <= 125_000)
    {
        return Err(format!("Requested {uw} µW, read back {back} µW"));
    }
    Ok(back)
}

pub(super) fn apply(root: &Path, request: &PowerRequest, report: &mut Report) {
    for domain in &request.domains {
        if !valid_sysfs_id(&domain.id) {
            report.record(&format!("power/{}", domain.id), Err("Invalid domain id".to_owned()));
            continue;
        }
        let dir = root.join(&domain.id);
        if !dir.is_dir() {
            report.record(
                &format!("power/{}", domain.id),
                Err(format!("{} does not exist", dir.display())),
            );
            continue;
        }
        if let Some(enabled) = domain.enabled {
            report.record(
                &format!("power/{}/enabled", domain.id),
                write_node(&dir.join("enabled"), if enabled { "1" } else { "0" }),
            );
        }
        if let Some(limit) = domain.limit_mw {
            let node = limit_node(domain.constraint.unwrap_or(0));
            let target = format!("power/{}/{}", domain.id, node);
            report.record(&target, write_limit(&dir, domain, limit));
        }
    }
}

pub(super) fn set_constraint(domains: &mut Vec<PowerDomainRequest>, id: String, index: u32, value: &str) -> Result<(), String> {
    let mut request = PowerDomainRequest { id, constraint: Some(index), ..Default::default() };
    if value.eq_ignore_ascii_case("off") {
        request.enabled = Some(false);
    } else {
        let mw = cli_watt(value)? * 1000.0;
        if !mw.is_finite() || mw < 0.0 || mw > (u64::MAX / 1000) as f64 {
            return Err(format!("Invalid power limit: {value}"));
        }
        request.limit_mw = Some(mw.round() as u64);
    }
    if let Some(old) = domains.iter_mut().find(|d| d.id == request.id && d.constraint == request.constraint) {
        *old = request;
    } else {
        domains.push(request);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rapl_constraints_roundtrip_independently() {
        let root = std::env::temp_dir().join(format!("revo-rapl-{}", std::process::id()));
        let id = "intel-rapl:0";
        std::fs::create_dir(&root).unwrap();
        let dir = root.join(id);
        std::fs::create_dir(&dir).unwrap();
        for i in 0..2 {
            std::fs::write(dir.join(format!("constraint_{i}_power_limit_uw")), "30000000").unwrap();
        }
        std::fs::write(dir.join("name"), "package-0").unwrap();
        std::fs::write(dir.join("constraint_0_name"), "long_term").unwrap();
        std::fs::write(dir.join("constraint_1_name"), "peak_power").unwrap();
        std::fs::write(dir.join("constraint_1_max_power_uw"), "90000000").unwrap();
        let mut req = PowerRequest::default();
        for (index, value) in [(0, "40"), (1, "65"), (0, "42.5W")] {
            set_constraint(&mut req.domains, id.into(), index, value).unwrap();
        }
        assert_eq!(req.domains.len(), 2);
        let mut report = Report { gpu_boost: None, items: vec![] };
        apply(&root, &req, &mut report);
        assert!(report.items.iter().all(|item| item["ok"] == true));
        let snapshot = status(&root);
        let limits = &snapshot["domains"][0]["constraints"];
        assert_eq!(limits[0]["current_uw"], 42500000);
        assert_eq!(limits[1]["current_uw"], 65000000);
        assert_eq!(limits[1]["name"], "peak_power");
        let peak = &mut req.domains[1];
        peak.constraint_name = Some("peak_power".into());
        assert!(write_limit(&dir, peak, 90100).is_err());
        assert_eq!(write_limit(&dir, peak, 73500).unwrap(), "73500000");
        peak.constraint_name = Some("short_term".into());
        assert!(write_limit(&dir, peak, 51000).is_err());
        assert_eq!(status(&root)["domains"][0]["constraints"][1]["current_uw"], 73500000);
        let snapshot = status(&root);
        req.domains.truncate(1);
        req.domains[0].limit_mw = Some(u64::MAX);
        apply(&root, &req, &mut report);
        assert_eq!(report.items.last().unwrap()["ok"], false);
        assert_eq!(status(&root), snapshot);
        std::fs::remove_dir_all(root).unwrap();
    }
}
