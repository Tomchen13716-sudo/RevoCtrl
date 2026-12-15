use super::*;
use std::sync::{Arc, Mutex};

#[derive(Default)]
struct Driver {
    manual: Option<[u8; 2]>,
    writes: Vec<(u8, u8)>,
    fail_write: Option<usize>,
    fail_restore: bool,
    gpu_temp: Option<f64>,
    restores: usize,
}

#[derive(Clone, Default)]
struct Mock(Arc<Mutex<Driver>>);

impl TuxedoControl for Mock {
    fn read_duties(&self) -> (u8, u8) {
        let [a, b] = self.0.lock().unwrap().manual.unwrap_or([40, 35]);
        (a, b)
    }

    fn gpu_temperature(&self) -> Option<f64> {
        self.0.lock().unwrap().gpu_temp
    }

    fn set_channel_duty(&self, channel: u8, duty: u8) -> Result<(), String> {
        let mut driver = self.0.lock().unwrap();
        // uw_init_fan_locked enables a shared table with BOTH duties at raw 1 (off).
        let pair = driver.manual.get_or_insert([0, 0]);
        pair[channel as usize - 1] = duty;
        driver.writes.push((channel, duty));
        if driver.fail_write == Some(driver.writes.len()) {
            return Err("simulated partial write".into());
        }
        Ok(())
    }

    fn auto(&self) -> Result<(), String> {
        let mut driver = self.0.lock().unwrap();
        if driver.fail_restore {
            return Err("simulated firmware timeout".into());
        }
        driver.manual = None;
        driver.restores += 1;
        Ok(())
    }
}

fn setup(name: &str) -> (Session, Mock, PathBuf) {
    let (hwmon, _) = super::tests::mock_session(name);
    let root = hwmon.root.clone();
    let igpu = root.join("hwmon1");
    fs::create_dir(&igpu).unwrap();
    fs::write(igpu.join("name"), "amdgpu").unwrap();
    fs::write(igpu.join("temp1_input"), "30000").unwrap();
    let driver = Mock::default();
    driver.0.lock().unwrap().gpu_temp = Some(80.0);
    let mut session = Session::with_tuxedo(&root, driver.clone());
    session.journal = Some(Journal::open(&root.join("journal")).unwrap().0);
    (session, driver, root)
}

fn manual(channel: u8, duty: u8) -> Request {
    Request::FanManual { channel: format!("tuxedo/fan{channel}"), duty }
}

#[test]
fn first_takeover_drives_both_fans_and_preserves_separate_targets() {
    let (mut session, driver, root) = setup("tuxedo-pair");
    let report = session.handle(manual(1, 47));
    assert_eq!(driver.read_duties(), (47, 82));
    assert_eq!(report["active"]["channel"], "tuxedo/fan1");
    let gpu = &report["active_channels"]["tuxedo/fan2"];
    assert_eq!(gpu["kind"], "software_auto");
    assert_eq!(gpu["source"], "gpu");
    assert_eq!(gpu["temp_c"], 80.0);
    driver.0.lock().unwrap().gpu_temp = Some(50.0);
    session.tick();
    assert_eq!(driver.read_duties(), (47, 74));
    session.handle(manual(2, 65));
    session.handle(manual(1, 0));
    assert_eq!(driver.read_duties(), (MIN_FAN_DUTY, 65));
    assert_eq!(fs::read_to_string(root.join("journal")).unwrap().lines().count(), 1);
    session.restore_all();
    assert_eq!(driver.read_duties(), (40, 35));
    assert_eq!(fs::metadata(root.join("journal")).unwrap().len(), 0);
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn quick_retakeover_replaces_the_other_channels_old_manual_duty() {
    let (mut session, driver, root) = setup("tuxedo-retake");
    session.handle(manual(1, 70));
    session.handle(manual(2, 75));
    session.handle(Request::FanRestore);
    assert!(session.pending_tuxedo_auto.is_some());
    let report = session.handle(manual(2, 42));
    assert_eq!(driver.read_duties(), (52, 42)); // CPU balanced at 60 C
    assert_eq!(report["active_channels"]["tuxedo/fan1"]["source"], "cpu");
    assert!(session.pending_tuxedo_auto.is_none());
    assert_eq!(fs::read_to_string(root.join("journal")).unwrap().lines().count(), 1);
    session.restore_all();
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn partial_pair_write_returns_both_fans_to_firmware() {
    let (mut session, driver, root) = setup("tuxedo-partial");
    for fail_write in [1, 2] {
        driver.0.lock().unwrap().fail_write = Some(fail_write);
        let report = session.handle(manual(2, 66));
        assert!(report["active"].is_null());
        assert!(report["note"].as_str().unwrap().contains("partial write"));
        assert!(driver.0.lock().unwrap().manual.is_none());
        assert_eq!(fs::metadata(root.join("journal")).unwrap().len(), 0);
        driver.0.lock().unwrap().writes.clear();
    }
    assert_eq!(driver.0.lock().unwrap().restores, 2);
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn losing_discrete_gpu_temperature_does_not_substitute_integrated_gpu() {
    let (mut session, driver, root) = setup("tuxedo-sensor");
    session.handle(manual(1, 60));
    driver.0.lock().unwrap().gpu_temp = None;
    let failure = session.tick().unwrap();
    assert!(failure["error"].is_string());
    assert_eq!(failure["channels"][0]["duty"], 40);
    assert_eq!(failure["channels"][1]["duty"], 35);
    assert!(driver.0.lock().unwrap().manual.is_none());
    session.handle(manual(1, 60));
    assert!(driver.0.lock().unwrap().manual.is_none());
    assert_eq!(driver.0.lock().unwrap().writes.len(), 2);
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn deferred_restore_keeps_the_journal_until_the_driver_confirms_auto() {
    let (mut session, driver, root) = setup("tuxedo-retry");
    session.handle(manual(1, 70));
    let waiting = session.handle(Request::FanRestore);
    assert_eq!(waiting["restoring"], true);
    assert_eq!(waiting["channels"][1]["mode"], "restoring");
    assert!(session.flush_pending_tuxedo_auto().is_none());
    driver.0.lock().unwrap().fail_restore = true;
    session.pending_tuxedo_auto = Some(Instant::now());
    let failed = session.flush_pending_tuxedo_auto().unwrap();
    assert_eq!(failed["restore_failed"], true);
    assert!(fs::metadata(root.join("journal")).unwrap().len() > 0);
    driver.0.lock().unwrap().fail_restore = false;
    let recovered = session.tick().unwrap();
    assert_eq!(recovered["restore_failed"], false);
    assert_eq!(recovered["restoring"], false);
    assert_eq!(recovered["channels"][1]["mode"], "auto");
    assert_eq!(fs::metadata(root.join("journal")).unwrap().len(), 0);
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn restart_recovers_if_interrupted_between_the_two_writes() {
    let (mut first, driver, root) = setup("tuxedo-interrupted");
    first.apply("tuxedo/fan2", 65).unwrap();
    assert_eq!(driver.read_duties(), (0, 65));
    // Lose the original process's handles without invoking firmware cleanup.
    drop(first.journal.take());
    drop(first.uw.take());
    drop(first);
    let (journal, entries) = Journal::open(&root.join("journal")).unwrap();
    assert!(matches!(entries.as_slice(), [Snapshot::Tuxedo]));
    let mut next = Session::with_tuxedo(&root, driver.clone());
    next.recover(journal, entries).unwrap();
    assert_eq!(driver.read_duties(), (40, 35));
    assert_eq!(fs::metadata(root.join("journal")).unwrap().len(), 0);
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn adjusting_one_channel_keeps_the_other_curve_running() {
    let (session, driver, root) = setup("tuxedo-tick");
    let (tx, rx) = mpsc::channel();
    tx.send(manual(1, 45)).unwrap();
    let start = Instant::now();
    let updated = std::cell::Cell::new(false);
    session.run(rx, |report| {
        if report.get("error").is_some() {
            return Err(io::Error::other(report.to_string()));
        }
        if report["active"].is_object() {
            driver.0.lock().unwrap().gpu_temp = Some(50.0);
            if report["active_channels"]["tuxedo/fan2"]["duty"] == 74 {
                updated.set(true);
            }
            if updated.get() || start.elapsed() > TICK * 2 {
                tx.send(Request::FanStop).unwrap();
            } else {
                thread::sleep(TICK / 5);
                tx.send(manual(1, 45)).unwrap();
            }
        }
        Ok(())
    }).unwrap();
    assert!(updated.get());
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn release_to_bios_has_a_short_reversal_window() {
    let (mut session, driver, root) = setup("tuxedo-latency");
    session.handle(manual(1, 70));
    let start = Instant::now();
    session.handle(Request::FanRestore);
    let deadline = session.pending_tuxedo_auto.unwrap();
    assert!(deadline.duration_since(start) <= Duration::from_millis(350));
    session.pending_tuxedo_auto = Some(Instant::now());
    assert_eq!(session.flush_pending_tuxedo_auto().unwrap()["restoring"], false);
    assert_eq!(driver.0.lock().unwrap().restores, 1);
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn mode_only_change_skips_slow_write_but_preserves_keepalive() {
    let (mut session, driver, root) = setup("tuxedo-policy");
    session.handle(manual(1, 55));
    session.active.last_mut().unwrap().last_assert = Instant::now() - KEEPALIVE;
    driver.0.lock().unwrap().writes.clear();
    let report = session.handle(Request::FanCurve {
        channel: "tuxedo/fan1".into(),
        points: vec![Point { c: 30, duty: 55 }, Point { c: 70, duty: 55 }],
        source: Source::Cpu, enabled: true,
    });
    assert_eq!(report["active"]["kind"], "curve");
    assert!(driver.0.lock().unwrap().writes.is_empty());
    session.tick();
    assert!(driver.0.lock().unwrap().writes.contains(&(1, 55)));
    session.restore_all();
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn request_during_sensor_read_skips_stale_write_only_on_that_channel() {
    let (mut session, driver, root) = setup("tuxedo-priority");
    session.handle(manual(1, 65));
    for fan in &mut session.active { fan.last_assert = Instant::now() - KEEPALIVE; }
    driver.0.lock().unwrap().writes.clear();
    let mut reads = 0;
    session.tick_except(|id| {
        if id != "tuxedo/fan2" { return false; }
        reads += 1;
        reads > 1
    });
    assert_eq!(driver.0.lock().unwrap().writes, vec![(1, 65)]);
    session.restore_all();
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn software_auto_and_curve_to_manual_keep_the_table_and_the_peer() {
    let (mut session, driver, root) = setup("tuxedo-software-auto");
    let cpu = "tuxedo/fan1";
    let gpu = "tuxedo/fan2";
    let auto = || Request::FanSoftwareAuto { channel: cpu.into() };
    let report = session.handle(auto());
    assert_eq!(report["active_channels"][cpu]["kind"], "software_auto");
    assert_eq!(report["active_channels"][gpu]["kind"], "software_auto");
    assert_eq!(driver.read_duties(), (52, 82));
    session.handle(manual(2, 63));
    for mode in [auto(), Request::FanCurve {
        channel: cpu.into(), points: BALANCED.to_vec(), source: Source::Cpu, enabled: true,
    }] {
        session.handle(mode);
        driver.0.lock().unwrap().writes.clear();
        let report = session.handle(manual(1, 41));
        assert_eq!(report["active"]["kind"], "manual");
        assert_eq!(driver.read_duties(), (41, 63));
        let d = driver.0.lock().unwrap();
        assert_eq!(d.writes, [(1, 41)]);
        assert_eq!(d.restores, 0);
    }
    let batch = coalesce_requests(vec![auto(), manual(2, 64), manual(1, 45)]);
    assert_eq!(batch.len(), 2);
    assert!(matches!(batch[1], Request::FanManual { duty: 45, .. }));
    session.handle(Request::FanRestore);
    session.restore_all();
    assert_eq!(driver.0.lock().unwrap().restores, 1);
    fs::remove_dir_all(root).unwrap();
}

#[test]
fn software_auto_does_not_fall_back_to_igpu_or_accept_unknown_channels() {
    let (mut session, driver, root) = setup("tuxedo-software-sensors");
    session.handle(manual(1, 45));
    let auto = |id: &str| Request::FanSoftwareAuto { channel: id.into() };
    let report = session.handle(auto("hwmon0/pwm1"));
    assert!(report["error"].is_string());
    assert_eq!(driver.read_duties(), (45, 82));
    driver.0.lock().unwrap().gpu_temp = None;
    let report = session.handle(auto("tuxedo/fan2"));
    assert!(report["error"].is_string());
    assert_eq!(driver.0.lock().unwrap().restores, 1);
    fs::remove_dir_all(root).unwrap();
}
