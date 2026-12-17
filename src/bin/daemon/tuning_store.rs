//! Merge confirmed hardware changes into the settings restored at startup.
use revo_ctrl::{linux, tuning};
use serde::Deserialize;
use serde_json::{json, Value};
use std::{fs, io, path::{Path, PathBuf}};

pub(super) fn tuning_last_path() -> PathBuf {
    linux::config_dir().join("tuning-last.json")
}

pub(super) fn load_tuning_last(path: &Path) -> io::Result<Option<Value>> {
    let text = match fs::read_to_string(path) {
        Ok(text) => text,
        Err(err) if err.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(err) => return Err(err),
    };
    let val: Value = serde_json::from_str(&text)?;
    let config = val.as_object().ok_or_else(|| io::Error::other("Expected a tuning object"))?;
    // Reject malformed nested values before the restore and merge paths use them.
    tuning::Request::deserialize(&val)?;
    Ok((!config.is_empty()).then_some(val))
}

pub(super) fn save_tuning_last(path: &Path, cfg: &Value) -> io::Result<()> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)?;
    }
    linux::write_atomic(path, |file| Ok(serde_json::to_writer_pretty(file, cfg)?))
}

pub(super) fn persist_tuning_apply(
    path: &Path,
    previous: Option<Value>,
    config: &Value,
    report: &Value,
) -> io::Result<Option<Value>> {
    let had_settings = previous.is_some();
    let mut saved = previous.unwrap_or_else(|| json!({}));
    merge_tuning_apply(&mut saved, config, report);
    let has_settings = saved.as_object().is_some_and(|m| !m.is_empty());
    // A successful reset can remove the final setting. Commit {} so a later
    // startup cannot replay the old lock, and keep the in-memory cache empty.
    if has_settings || had_settings {
        save_tuning_last(path, &saved)?;
    }
    Ok(has_settings.then_some(saved))
}

pub(super) fn merge_tuning_apply(dst: &mut Value, config: &Value, report: &Value) {
    let applied = |name: &str| confirmed(report, name);

    if !dst.is_object() {
        *dst = json!({});
    }
    let root = dst.as_object_mut().expect("object");

    if let Some(gpu) = config.get("gpu").and_then(Value::as_object) {
        // The saved format holds one GPU. Never transfer another card's locks
        // or power target when only part of a request succeeds.
        let index = gpu.get("index").and_then(Value::as_u64).unwrap_or(0);
        let same_gpu = root.get("gpu").is_some_and(|old| old["index"].as_u64().unwrap_or(0) == index);
        let mut saved = root.get("gpu").filter(|_| same_gpu)
            .and_then(Value::as_object).cloned().unwrap_or_default();
        let mut changed = false;
        for (field, target) in [
            ("powerLimitW", "gpu/power-limit"),
            ("persistence", "gpu/persistence"),
            ("lockGpuClocks", "gpu/lock-gpu-clocks"),
            ("lockMemoryClocks", "gpu/lock-memory-clocks"),
        ] {
            if let Some(value) = gpu.get(field).filter(|_| applied(target)) {
                saved.insert(field.into(), value.clone());
                changed = true;
            }
        }
        for (field, reset, target) in [
            ("lockGpuClocks", "resetGpuClocks", "gpu/reset-gpu-clocks"),
            ("lockMemoryClocks", "resetMemoryClocks", "gpu/reset-memory-clocks"),
        ] {
            if saved.contains_key(field) {
                saved.remove(reset);
            }
            if same_gpu && gpu.get(reset).and_then(Value::as_bool) == Some(true) && applied(target) {
                saved.remove(field);
                saved.remove(reset);
                changed = true;
            }
        }
        if changed {
            saved.remove("index");
            if saved.is_empty() {
                root.remove("gpu");
            } else {
                saved.insert("index".into(), json!(index));
                root.insert("gpu".into(), Value::Object(saved));
            }
        }
    }

    if let Some(cpu_cfg) = config.get("cpu").and_then(Value::as_object) {
        let entry = root.entry("cpu").or_insert_with(|| json!({}));
        if !entry.is_object() {
            *entry = json!({});
        }
        let cpu_dst = entry.as_object_mut().expect("object");
        let global_boost_applied = applied("cpu/boost");
        if global_boost_applied {
            // The helper reports one `cpu/boost` target when per-policy boost
            // nodes are absent; persist an explicit global flag so restore does
            // not need to guess the topology again.
            let boost = cpu_cfg.get("boost").and_then(Value::as_bool).or_else(|| {
                let mut values = cpu_cfg.get("policies")?.as_array()?.iter()
                    .filter_map(|policy| policy.get("boost").and_then(Value::as_bool));
                let first = values.next()?;
                values.all(|value| value == first).then_some(first)
            });
            if let Some(boost) = boost {
                cpu_dst.insert("boost".into(), json!(boost));
            }
        }
        let mut per_policy_boost_saved = false;
        if let Some(v) = cpu_cfg.get("amdStatus") {
            if applied("amd_pstate/status") {
                cpu_dst.insert("amdStatus".into(), v.clone());
            }
        }
        if let Some(v) = cpu_cfg.get("dynamicEpp") {
            if applied("amd_pstate/dynamic_epp") {
                cpu_dst.insert("dynamicEpp".into(), v.clone());
            }
        }
        if let Some(pols) = cpu_cfg.get("policies").and_then(Value::as_array) {
            let pol_dst = cpu_dst
                .entry("policies")
                .or_insert_with(|| json!([]))
                .as_array_mut()
                .expect("array");
            for p in pols {
                let Some(id) = p.get("id").and_then(Value::as_str) else {
                    continue;
                };
                let mut merged = pol_dst
                    .iter()
                    .find(|existing| existing.get("id").and_then(Value::as_str) == Some(id))
                    .and_then(Value::as_object)
                    .cloned()
                    .unwrap_or_default();
                merged.insert("id".into(), json!(id));
                for (field, node) in [
                    ("governor", "scaling_governor"),
                    ("epp", "energy_performance_preference"),
                    ("minFreqKhz", "scaling_min_freq"),
                    ("maxFreqKhz", "scaling_max_freq"),
                    ("boost", "boost"),
                ] {
                    if let Some(val) = p.get(field) {
                        if applied(&format!("cpu/{id}/{node}")) {
                            if field == "boost" {
                                per_policy_boost_saved = true;
                            }
                            merged.insert(field.into(), val.clone());
                        }
                    }
                }
                if merged.len() > 1 {
                    if let Some(slot) = pol_dst
                        .iter_mut()
                        .find(|existing| existing.get("id").and_then(Value::as_str) == Some(id))
                    {
                        *slot = Value::Object(merged);
                    } else {
                        pol_dst.push(Value::Object(merged));
                    }
                }
            }
        }
        if global_boost_applied {
            // A confirmed global boost write covers every policy. Drop all
            // superseded per-policy boost values so a later single-policy
            // update cannot revive stale states for the other policies.
            if let Some(pols) = cpu_dst.get_mut("policies").and_then(Value::as_array_mut) {
                for p in pols.iter_mut() {
                    if let Some(obj) = p.as_object_mut() {
                        obj.remove("boost");
                    }
                }
                pols.retain(|p| p.as_object().is_some_and(|obj| obj.len() > 1));
            }
            if cpu_dst.get("policies").and_then(Value::as_array).is_some_and(Vec::is_empty) {
                cpu_dst.remove("policies");
            }
        }
        if per_policy_boost_saved && !global_boost_applied {
            // Per-policy boost nodes now hold the truth; do not let an older
            // saved global flag override them during startup restore.
            cpu_dst.remove("boost");
        }
        if cpu_dst.get("policies").and_then(Value::as_array).is_some_and(Vec::is_empty) {
            cpu_dst.remove("policies");
        }
        let cpu_empty = cpu_dst.get("amdStatus").is_none()
            && cpu_dst.get("boost").is_none()
            && cpu_dst.get("dynamicEpp").is_none()
            && cpu_dst
                .get("policies")
                .and_then(Value::as_array)
                .is_none_or(|a| a.is_empty());
        if cpu_empty {
            root.remove("cpu");
        }
    }

    if let Some(domains) = config["power"]["domains"].as_array() {
        for domain in domains {
            let (Some(id), Some(index), Some(name)) = (
                domain["id"].as_str(), domain["constraint"].as_u64(), domain["constraintName"].as_str()
            ) else { continue };
            if !applied(&format!("power/{id}/constraint_{index}_power_limit_uw")) {
                continue;
            }
            let power = root.entry("power").or_insert_with(|| json!({"domains":[]}));
            let list = power.as_object_mut().expect("validated power object")
                .entry("domains").or_insert_with(|| json!([])).as_array_mut().expect("validated domains");
            list.retain(|old| old["id"] != id ||
                (old["constraint"] != index && old["constraintName"] != name));
            list.push(domain.clone());
        }
    }

    if let Some(smu) = confirmed_smu(root.get("smu"), config, report) {
        root.insert("smu".into(), smu);
    }
}

fn confirmed(report: &Value, name: &str) -> bool {
    let mut success = false;
    for item in report["results"].as_array().into_iter().flatten() {
        if item["target"] == name {
            if item["ok"] != true {
                return false;
            }
            success = true;
        }
    }
    success
}

// RyzenAdj reports one result per command. Direct MP1 writes report each field.
pub(super) fn confirmed_smu(previous: Option<&Value>, config: &Value, report: &Value) -> Option<Value> {
    let fields = config["smu"].as_object()?;
    if fields.is_empty() {
        return None;
    }
    let batch = confirmed(report, "smu/ryzenadj");
    let mut merged = previous.and_then(Value::as_object).cloned().unwrap_or_default();
    let mut updated = false;
    for (field, target) in [
        ("stapmLimitMw", "smu/stapm"),
        ("fastLimitMw", "smu/fast"),
        ("slowLimitMw", "smu/slow"),
        ("slowTime", "smu/slow-time"),
        ("stapmTime", "smu/stapm-time"),
        ("tctlTemp", "smu/tctl"),
    ] {
        if let Some(value) = fields.get(field).filter(|v| v.is_u64()) {
            if batch || confirmed(report, target) {
                merged.insert(field.into(), value.clone());
                updated = true;
            }
        }
    }
    updated.then_some(Value::Object(merged))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn confirmed_power_limits_survive_partial_updates() {
        let mut saved = json!({});
        let mut config = json!({"power":{"domains":[
            {"id":"intel-rapl:0","constraint":0,"constraintName":"long_term","limitMw":45000},
            {"id":"intel-rapl:0","constraint":1,"constraintName":"peak_power","limitMw":82000}
        ]}});
        let mut report = json!({"results":[
            {"target":"power/intel-rapl:0/constraint_0_power_limit_uw","ok":true},
            {"target":"power/intel-rapl:0/constraint_1_power_limit_uw","ok":true}
        ]});
        merge_tuning_apply(&mut saved, &config, &report);
        config["power"]["domains"][0]["limitMw"] = json!(42000);
        config["power"]["domains"][1]["limitMw"] = json!(95000);
        report["results"][1]["ok"] = json!(false);
        merge_tuning_apply(&mut saved, &config, &report);
        let restored: tuning::Request = serde_json::from_value(saved).unwrap();
        let domains = restored.power.domains;
        assert_eq!(domains.len(), 2);
        assert_eq!(domains[0].limit_mw, Some(82000));
        assert_eq!(domains[1].limit_mw, Some(42000));
    }

    #[test]
    fn switching_gpu_does_not_transfer_old_limits() {
        let mut saved = json!({"gpu":{"index":0,"powerLimitW":140}});
        let cfg = json!({"gpu":{"index":1,"powerLimitW":90,"persistence":true}});
        let report = json!({"results":[
            {"target":"gpu/power-limit","ok":false},
            {"target":"gpu/persistence","ok":true}
        ]});
        merge_tuning_apply(&mut saved, &cfg, &report);
        assert_eq!(saved, json!({"gpu":{"index":1,"persistence":true}}));
        let cfg = json!({"gpu":{"powerLimitW":60}});
        merge_tuning_apply(&mut saved, &cfg, &json!({"results":[{"target":"gpu/power-limit","ok":true}]}));
        assert_eq!(saved, json!({"gpu":{"index":0,"powerLimitW":60}}));
    }

    #[test]
    fn confirmed_global_cpu_boost_is_persisted_for_restore() {
        let mut saved = json!({});
        let cfg = json!({"cpu":{"policies":[{"id":"policy0","boost":true}]}});
        let report = json!({"results":[{"target":"cpu/boost","ok":true}]});
        merge_tuning_apply(&mut saved, &cfg, &report);
        assert_eq!(saved, json!({"cpu":{"boost":true}}));
        let restored: tuning::Request = serde_json::from_value(saved).unwrap();
        assert_eq!(restored.cpu.boost, Some(true));
        assert!(restored.cpu.policies.is_empty());

        // A failed global write must not create a saved setting.
        let mut empty = json!({});
        merge_tuning_apply(&mut empty, &cfg, &json!({"results":[{"target":"cpu/boost","ok":false}]}));
        assert_eq!(empty, json!({}));

        // A later successful per-policy write supersedes an older global flag.
        let mut legacy = json!({"cpu":{"boost":false}});
        let report = json!({"results":[{"target":"cpu/policy0/boost","ok":true}]});
        merge_tuning_apply(&mut legacy, &cfg, &report);
        assert_eq!(legacy, json!({"cpu":{"policies":[{"id":"policy0","boost":true}]}}));
    }

    #[test]
    fn confirmed_global_boost_clears_stale_per_policy_boost() {
        let mut saved = json!({"cpu":{"policies":[
            {"id":"policy0","governor":"powersave","boost":true},
            {"id":"policy1","boost":true}
        ]}});
        let report = json!({"results":[{"target":"cpu/boost","ok":true}]});
        merge_tuning_apply(&mut saved, &json!({"cpu":{"boost":false}}), &report);
        assert_eq!(
            saved,
            json!({"cpu":{"boost":false,"policies":[{"id":"policy0","governor":"powersave"}]}})
        );

        let report = json!({"results":[{"target":"cpu/policy0/boost","ok":true}]});
        merge_tuning_apply(
            &mut saved,
            &json!({"cpu":{"policies":[{"id":"policy0","boost":true}]}}),
            &report,
        );
        assert_eq!(
            saved,
            json!({"cpu":{"policies":[{"id":"policy0","governor":"powersave","boost":true}]}})
        );
    }

    #[test]
    fn smu_cache_and_restore_only_follow_confirmed_results() {
        let mut saved = json!({"smu": {"fastLimitMw": 80000, "slowTime": 9}});
        let cfg = json!({"smu": {"fastLimitMw": 90000, "slowTime": 12}});
        let failed = json!({"results": [{"target":"smu/ryzenadj","ok":false}]});
        assert!(confirmed_smu(Some(&saved["smu"]), &cfg, &failed).is_none());
        let partial = json!({"results": [
            {"target":"smu/fast","ok":false}, {"target":"smu/slow-time","ok":true}
        ]});
        merge_tuning_apply(&mut saved, &cfg, &partial);
        assert_eq!(saved["smu"], json!({"fastLimitMw": 80000, "slowTime": 12}));
        let ok = json!({"results": [{"target":"smu/ryzenadj","ok":true}]});
        merge_tuning_apply(&mut saved, &cfg, &ok);
        assert_eq!(saved, cfg);
    }
}
