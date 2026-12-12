//! Headless hardware/diagnostics helper (`revo-ctrl-hw`).
//! Zero GUI dependencies (no GTK/GLib/WebKit) — RSS ~3–4 MB.

use revo_ctrl::{catalog, controls, cooler, fan, lighting, linux, pbo, system, telemetry, tuning, turbo};
use serde_json::Value;
use std::io::ErrorKind;
use std::process::ExitCode;

type Boxed = Box<dyn std::error::Error>;

fn fail(label: &str, error: Boxed) -> ExitCode {
    eprintln!("{label}: {error}");
    if let Some(io) = error.downcast_ref::<std::io::Error>() {
        if io.kind() == ErrorKind::PermissionDenied {
            return ExitCode::from(77);
        }
    }
    ExitCode::FAILURE
}

trait IntoBoxed {
    fn boxed(self) -> Result<Value, Boxed>;
}

impl<T: serde::Serialize> IntoBoxed for Result<T, std::io::Error> {
    fn boxed(self) -> Result<Value, Boxed> {
        self.map(|value| serde_json::to_value(value).unwrap_or(Value::Null))
            .map_err(|e| -> Boxed { e.into() })
    }
}

impl IntoBoxed for Result<Value, String> {
    fn boxed(self) -> Result<Value, Boxed> {
        self.map_err(|e| -> Boxed { e.into() })
    }
}

fn number(text: &str) -> Result<u32, Boxed> {
    let trimmed = text.trim();
    let parsed = match trimmed
        .strip_prefix("0x")
        .or_else(|| trimmed.strip_prefix("0X"))
    {
        Some(hex) => u32::from_str_radix(hex, 16),
        None => trimmed.parse::<u32>(),
    };
    parsed.map_err(|_| -> Boxed { format!("Expected integer or 0x hex: {text}").into() })
}

fn cooler_call(request: Value) -> Result<Value, Boxed> {
    let helper = std::env::current_exe().map_err(|e| -> Boxed { e.into() })?;
    cooler::cli_request(&helper, request).map_err(|e| -> Boxed { e.into() })
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let Some(first) = args.first().cloned() else {
        eprintln!("Usage: revo-ctrl-hw <command> (--help for list)");
        return ExitCode::from(2);
    };
    let arg = args.get(1).cloned().unwrap_or_default();

    let session: Result<(), Boxed> = match first.as_str() {
        "--turbo-session" => turbo::run().map_err(|e| -> Boxed { e.into() }),
        "--lighting-session" => lighting::run(lighting::Operation::Session).map_err(|e| -> Boxed { e.into() }),
        "--keyboard-status" => lighting::run(lighting::Operation::KeyboardStatus).map_err(|e| -> Boxed { e.into() }),
        "--chassis-status" => lighting::run(lighting::Operation::ChassisStatus).map_err(|e| -> Boxed { e.into() }),
        "--verify-brightness" => lighting::run(lighting::Operation::VerifyBrightness).map_err(|e| -> Boxed { e.into() }),
        "--controls-session" => controls::run().map_err(|e| -> Boxed { e.into() }),
        "--cooler-session" => cooler::run(false).map_err(|e| -> Boxed { e.into() }),
        "--cooler-list" => cooler::run(true).map_err(|e| -> Boxed { e.into() }),
        "--fan-daemon" => fan::serve_default().map_err(|e| -> Boxed { e.into() }),
        "--cooler-daemon" => cooler::serve_default().map_err(|e| -> Boxed { e.into() }),
        _ => {
            let result: Result<Value, Boxed> = match first.as_str() {
                "--telemetry" => Ok(telemetry::snapshot()),
                "--catalog" => Ok(catalog::snapshot()),
                "--system-status" => system::run(system::Request::Read).boxed(),
                "--gpu-status" => system::run(system::Request::Gpu).boxed(),
                "--tuning-status" => Ok(tuning::status()),
                "--fan-status" => Ok(fan::status()),
                "--fan-ec-dump" => fan::dump_ec().map_err(Box::from),
                "--fan-ask" => serde_json::from_str::<Value>(&arg)
                    .map_err(|e| -> Boxed { e.into() })
                    .and_then(|request| fan::ask(&request).boxed()),
                "--fan-set" => arg
                    .parse::<u8>()
                    .map_err(|_| -> Boxed { format!("Duty must be 0–100: {arg}").into() })
                    .and_then(|percent| fan::cli_set(percent).boxed()),
                "--fan-curve" => {
                    let source = args.get(2).cloned().unwrap_or_default();
                    fan::cli_curve(&arg, &source).boxed()
                }
                "--fan-auto" => fan::cli_auto().boxed(),
                "--fan-raw" => fan::parse_profile(&arg)
                    .and_then(|_| {
                        fan::write_profile_text(&arg)
                            .map(|()| serde_json::json!({ "ok": true, "profile": arg }))
                    })
                    .boxed(),
                "--fan-ensure" => std::env::current_exe()
                    .map_err(|e| -> Boxed { e.into() })
                    .and_then(|helper| fan::ensure_daemon(&helper).map_err(|e| -> Boxed { e.into() }))
                    .map(|()| serde_json::json!({ "ok": true })),
                "--cooler-status" => cooler_call(serde_json::json!({"action": "list"})),
                "--cooler-scan" => cooler_call(serde_json::json!({"action": "scan"})),
                "--cooler-connect" => {
                    let request = if arg.is_empty() {
                        serde_json::json!({"action": "scan"})
                    } else {
                        serde_json::json!({"action": "connect", "path": arg})
                    };
                    cooler_call(request)
                }
                "--cooler-fan" => arg
                    .parse::<u8>()
                    .map_err(|_| -> Boxed { format!("Duty must be 0–100: {arg}").into() })
                    .and_then(|duty| cooler_call(serde_json::json!({"action": "fan", "duty": duty}))),
                "--cooler-pump" => {
                    let duty: Option<u8> = args.get(2).and_then(|text| text.parse().ok());
                    cooler_call(serde_json::json!({"action": "pump", "mode": arg, "duty": duty}))
                }
                "--cooler-light" => {
                    let zone = args.get(3).cloned().unwrap_or_default();
                    let zone = if zone.is_empty() {
                        Value::Null
                    } else {
                        Value::String(zone)
                    };
                    cooler_call(serde_json::json!({
                        "action": "lighting",
                        "mode": arg,
                        "color": args.get(2).cloned().unwrap_or_default(),
                        "zone": zone
                    }))
                }
                "--cooler-ask" => serde_json::from_str::<Value>(&arg)
                    .map_err(|e| -> Boxed { e.into() })
                    .and_then(cooler_call),
                "--cooler-stop" => cooler::ask(&serde_json::json!({"action": "stop"})).boxed(),
                "--gpu-caps" => tuning::gpu_caps().boxed(),
                "--tuning-presets" => Ok(tuning::presets()),
                "--tuning-apply" => tuning::run_apply(&arg).boxed(),
                "--gpu-power-governor" => tuning::run_power_governor(&arg)
                    .map(|()| Value::Null)
                    .map_err(|e| -> Boxed { e.into() }),
                "--tune" => tuning::cli_tune(&args[1..]).boxed(),
                "--pbo-status" => Ok(pbo::status()),
                "--pbo-read" => pbo::read_hardware().boxed(),
                "--pbo-apply" => pbo::apply_config(&arg).boxed(),
                "--renice" => arg
                    .parse::<i32>()
                    .map_err(|_| -> Boxed { format!("Invalid nice value: {arg}").into() })
                    .map(|raw| {
                        let nice = raw.clamp(-20, 19);
                        let mut updated = 0usize;
                        for raw_pid in args.iter().skip(2) {
                            let Ok(pid) = raw_pid.parse::<i32>() else { continue };
                            if pid <= 1 {
                                continue;
                            }
                            if unsafe { libc::setpriority(libc::PRIO_PROCESS, pid as libc::id_t, nice) } == 0 {
                                updated += 1;
                            }
                        }
                        serde_json::json!({ "ok": true, "nice": nice, "updated": updated })
                    }),
                "--smu-send" => number(&arg).and_then(|message| {
                    let mut words: Vec<u32> = Vec::new();
                    for word in &args[2..] {
                        words.push(number(word)?);
                    }
                    tuning::smu_send(message, &words).boxed()
                }),
                "--system-request" => serde_json::from_str::<system::Request>(&arg)
                    .map_err(|e| -> Boxed { e.into() })
                    .and_then(|request| system::run(request).boxed()),
                "--help" | "-h" => {
                    println!(
                        "revo-ctrl-hw — RevoCtrl hardware helper\n\
                         Sessions: --turbo-session --lighting-session --keyboard-status --chassis-status\n\
                                   --verify-brightness --controls-session --cooler-session --cooler-list --fan-daemon --cooler-daemon\n\
                         Queries:  --telemetry --catalog --system-status --gpu-status --tuning-status --tuning-presets --gpu-caps --fan-status --fan-ec-dump\n\
                         Tuning:   --tune <key=value ...> | --tuning-apply <json> | --smu-send <cmd> [args...]\n\
                         GPU cap:  --gpu-power-governor <index> (internal: detach via --tune gpu.power=<W>)\n\
                         Cooler:   --cooler-status --cooler-scan --cooler-connect [<path>] --cooler-fan <0-100> --cooler-pump <mode> [duty] --cooler-light <mode> <color> [zone]\n\
                         Fans:     --fan-set <0-100> --fan-curve <45:30,60:55,...> [cpu|gpu] --fan-auto --fan-raw <offsets>\n\
                         System:   --system-request <json>"
                    );
                    return ExitCode::SUCCESS;
                }
                other => {
                    eprintln!("Unknown argument: {other}");
                    return ExitCode::from(2);
                }
            };
            return match result
                .and_then(|value| linux::emit(&value).map_err(|e| -> Boxed { e.into() }))
            {
                Ok(()) => ExitCode::SUCCESS,
                Err(error) => fail(&first, error),
            };
        }
    };
    match session {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => fail(&first, error),
    }
}
