//! Shared privileged controls session (--controls-session).
//! Opens lighting HID nodes, turbo sysfs node, and fan PWM/EC nodes while root,
//! then immediately drops privileges back to invoking user.

use crate::{
    fan, lighting,
    linux::{drop_pkexec_privileges, emit, request_line},
    turbo, Service, WorkerEvent,
};
use serde::Deserialize;
use serde_json::{json, Value};
use std::{io, sync::mpsc, thread};

#[derive(Deserialize)]
struct Command {
    service: Service,
    request: Option<Value>,
}

fn reply(service: Service, kind: &'static str, data: Value) -> io::Result<()> {
    emit(&WorkerEvent {
        service,
        kind,
        data,
    })
}

pub fn run() -> io::Result<()> {
    // Must open hardware fds while still root before dropping pkexec privileges.
    let mut lighting = lighting::Session::open();
    let turbo = turbo::Session::open();
    let fan = fan::Session::open();
    drop_pkexec_privileges()?;
    emit(&json!({"ready": true}))?;

    let (send, requests) = mpsc::channel();
    let (fan_send, fan_requests) = mpsc::channel();

    let (fan_monitor, fan_error) = match fan {
        Ok(session) => (
            Some(thread::spawn(move || {
                if let Err(error) =
                    session.run(fan_requests, |data| reply(Service::Fan, "message", data))
                {
                    let _ = reply(Service::Fan, "exit", json!({"detail": error.to_string()}));
                }
            })),
            None,
        ),
        Err(error) => (None, Some(error)),
    };

    let (monitor, turbo_error) = match turbo {
        Ok(session) => (
            Some(thread::spawn(move || {
                if let Err(error) = session.run(requests, |data| {
                    reply(Service::Turbo, "message", data.clone())
                }) {
                    let _ = reply(Service::Turbo, "exit", json!({"detail": error.to_string()}));
                }
            })),
            None,
        ),
        Err(error) => (None, Some(error.to_string())),
    };

    let result = (|| {
        let mut input = io::stdin().lock();
        while let Some(line) = request_line(&mut input)? {
            let command: Command = serde_json::from_slice(&line)?;
            match command.service {
                Service::Lighting => {
                    let starting = command.request.is_none();
                    let mut retried_open = false;
                    let mut fatal_device_err = false;
                    let result = loop {
                        let res = lighting
                            .as_mut()
                            .map_err(|error| {
                                fatal_device_err = true;
                                error.to_string()
                            })
                            .and_then(|session| {
                                let op = match command.request.as_ref() {
                                    Some(request) => session.request(request.clone()),
                                    None => session.status(),
                                };
                                op.map_err(|error| {
                                    if error.kind() != io::ErrorKind::InvalidInput {
                                        fatal_device_err = true;
                                    }
                                    error.to_string()
                                })
                            });
                        if res.is_ok() || starting || retried_open || !fatal_device_err {
                            break res;
                        }
                        retried_open = true;
                        fatal_device_err = false;
                        match lighting::Session::open() {
                            Ok(fresh) => lighting = Ok(fresh),
                            Err(error) => {
                                fatal_device_err = true;
                                break Err(error.to_string());
                            }
                        }
                    };
                    match result {
                        Ok(data) => reply(Service::Lighting, "message", data)?,
                        Err(detail) if starting || fatal_device_err => {
                            reply(Service::Lighting, "exit", json!({"detail": detail}))?
                        }
                        Err(error) => reply(Service::Lighting, "message", json!({"error": error}))?,
                    }
                }
                Service::Turbo => {
                    if let Some(detail) = turbo_error.as_ref() {
                        reply(Service::Turbo, "exit", json!({"detail": detail}))?;
                    } else {
                        let turbo::Request::TurboPolicy { enabled } =
                            serde_json::from_value(command.request.unwrap_or_default())?;
                        if send.send(enabled).is_err() {
                            reply(
                                Service::Turbo,
                                "exit",
                                json!({"detail": "Turbo control session ended"}),
                            )?;
                        }
                    }
                }
                Service::Fan => {
                    if let Some(detail) = fan_error.as_ref() {
                        reply(Service::Fan, "exit", json!({"detail": detail}))?;
                    } else {
                        let request = command
                            .request
                            .unwrap_or_else(|| json!({"action": "fan_status"}));
                        match serde_json::from_value::<fan::Request>(request) {
                            Ok(request) => {
                                if fan_send.send(request).is_err() {
                                    reply(
                                        Service::Fan,
                                        "exit",
                                        json!({"detail": "Fan control session ended"}),
                                    )?;
                                }
                            }
                            Err(error) => reply(
                                Service::Fan,
                                "message",
                                json!({"error": format!("Invalid fan request: {error}")}),
                            )?,
                        }
                    }
                }
                Service::Cooler => return Err(io::Error::other("Unsupported service on controls session")),
            }
        }
        Ok(())
    })();

    drop(send);
    drop(fan_send);
    if let Some(monitor) = monitor {
        let _ = monitor.join();
    }
    if let Some(monitor) = fan_monitor {
        let _ = monitor.join();
    }
    result
}
