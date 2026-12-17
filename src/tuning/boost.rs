//! Dynamic Boost has two limits: the budget accepted by firmware and the
//! share the driver currently assigns to the GPU. Only the latter varies
//! with workload. Check the actual NPCF fields, not just the EC capability.
use super::{acpi_call_int, power_source, try_gpu_power_profile, GpuPowerLimit, UniwillPowerPlan};
use serde::{Deserialize, Serialize};
use std::{thread, time::Duration};

#[derive(Clone, Copy, Debug, Deserialize, Serialize)]
pub struct BoostBudget {
    pub index: u32,
    pub target_w: f64,
    pub base_w: u16,
    pub max_w: u16,
}

#[derive(Debug, Clone, Copy)]
struct Readback {
    acbt: u64,
    dbac: u64,
    amat: u64,
    dbap: u64,
    dben: bool,
    enabled: u64,
}

impl Readback {
    fn read() -> Result<Self, String> {
        Ok(Self {
            acbt: acpi_call_int("\\_SB.NPCF.ACBT")?,
            dbac: acpi_call_int("\\_SB.NPCF.DBAC")?,
            amat: acpi_call_int("\\_SB.NPCF.AMAT")?,
            dbap: acpi_call_int("\\_SB.INOU.ECRR 0x07D5")?,
            dben: acpi_call_int("\\_SB.INOU.ECRR 0x07C4")? & 0x08 != 0,
            enabled: acpi_call_int("\\_SB.INOU.ECRR 0x0743")? & 0x07,
        })
    }

    fn verify(self, plan: UniwillPowerPlan) -> Result<(), String> {
        // CANGLONG PWBT/PWDB use 125 mW units. _Q84 reloads AMAT from
        // DBAP (watts) when DBEN is set. DBAC=0 means enabled, not 0 W.
        if self.acbt != u64::from(plan.ctgp_w) * 8
            || self.dbac != 0
            || self.amat != u64::from(plan.db_w) * 8
            || self.dbap != u64::from(plan.db_w)
            || !self.dben
            || self.enabled != 7
        {
            return Err(format!("Dynamic Boost readback mismatch for +{} W and +{} W: {self:?}",
                plan.ctgp_w, plan.db_w));
        }
        Ok(())
    }
}

impl BoostBudget {
    fn limit(self, enforced: f64, source: Option<u32>) -> Result<GpuPowerLimit, String> {
        let max = f64::from(self.max_w);
        if self.target_w > max || enforced < f64::from(self.base_w) - 0.5 || enforced > max + 0.5 {
            return Err(format!("Dynamic Boost range {}–{} W, driver limit {enforced} W, requested {} W",
                self.base_w, self.max_w, self.target_w));
        }
        if source != Some(0) && enforced + 0.5 < self.target_w {
            return Err(format!("Cannot confirm AC power for Dynamic Boost. Driver limit {enforced} W, requested {} W", self.target_w));
        }
        // An intermediate request still needs the governor when the driver
        // later allocates more than the requested watts.
        Ok(GpuPowerLimit {
            target: Some(self.target_w),
            start_governor: self.target_w < max - 0.5,
            boost: Some(self),
            note: format!("Dynamic Boost configured for {}–{} W, target {} W, current driver limit {enforced} W",
                self.base_w, self.max_w, self.target_w),
        })
    }
}

pub(super) fn confirm(index: u32, target_w: f64, plan: UniwillPowerPlan) -> Result<GpuPowerLimit, String> {
    let budget = BoostBudget {
        index,
        target_w,
        base_w: plan.expected_enforced_w - u16::from(plan.db_w),
        max_w: plan.expected_enforced_w,
    };
    let device = index.to_string();
    // Allow the asynchronous ACPI notifications to settle. A momentary
    // peak alone is not confirmation. Fail closed if readback is missing.
    let mut previous_ok = false;
    for attempt in 0..=10 {
        thread::sleep(Duration::from_millis(100));
        let readback = Readback::read()?;
        let enforced = try_gpu_power_profile(&device)?.enforced_w;
        let result = readback.verify(plan).and_then(|()| budget.limit(enforced, power_source::read(index)));
        if previous_ok && result.is_ok() {
            return result;
        }
        if attempt == 10 {
            result?;
            return Err("Dynamic Boost readback did not stabilize".into());
        }
        previous_ok = result.is_ok();
    }
    unreachable!()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::tuning::{finish_gpu_power_change, plan_uniwill_ctgp_db};
    use std::cell::Cell;

    const VALID: Readback = Readback {
        acbt: 440, dbac: 0, amat: 200, dbap: 25, dben: true, enabled: 7,
    };

    const FULL: BoostBudget = BoostBudget { index: 0, target_w: 175.0, base_w: 150, max_w: 175 };

    #[test]
    fn firmware_must_confirm_both_offsets_and_enable_bits() {
        let plan = plan_uniwill_ctgp_db(175.0, 95.0, 96.0, 55, 25);
        VALID.verify(plan).unwrap();
        for invalid in [
            Readback { acbt: 0, ..VALID },
            Readback { dbac: 1, ..VALID },
            Readback { amat: 40, ..VALID },
            Readback { dbap: 5, ..VALID },
            Readback { dben: false, ..VALID },
            Readback { enabled: 5, ..VALID },
        ] {
            assert!(invalid.verify(plan).is_err());
        }
    }

    #[test]
    fn dynamic_ceiling_does_not_reinstate_old_governor() {
        for cap in [150.0, 155.0, 175.0] {
            let target = Cell::new(Some(90.0));
            let result = finish_gpu_power_change(
                FULL.limit(cap, Some(0)), target.get(), Some("0"),
                |watts| { target.set(watts); Ok(()) }, "0",
                |_| panic!("unexpected governor restart"),
            ).unwrap();
            assert_eq!(target.get(), Some(175.0));
            assert_eq!(result.boost.unwrap().base_w, 150);
            for target_w in [151.0, 160.0, 174.0] {
                let budget = BoostBudget { target_w, ..FULL };
                assert!(budget.limit(cap, Some(0)).unwrap().start_governor);
            }
        }
    }

    #[test]
    fn driver_must_reach_ctgp_and_power_source_must_allow_boost() {
        for cap in [40.0, 95.0, 149.0, 180.0] {
            assert!(FULL.limit(cap, Some(0)).is_err());
        }
        for source in [None, Some(1), Some(2)] {
            assert!(FULL.limit(155.0, source).is_err());
        }
        assert!(super::super::fixed_power_limit(151.0, 150.0).is_err());
    }
}
