//! Monitor layout: applies the arrangement saved by GNOME (or by GNOME Settings in lnome) through
//! niri IPC, at startup and whenever a monitor is plugged in or out, and finds the main display.
//! Parsing and matching of `monitors.xml` live in the `lnome-monitors` crate, shared with the
//! compositor (which saves it and reports the main display to GNOME Settings).

use lnome_monitors::{find, load_layouts, primary, Placement};
use niri_ipc::{
    ConfiguredMode, ConfiguredPosition, ModeToSet, OutputAction, PositionToSet, Reply, Request, Response, ScaleToSet, VrrToSet,
};
use tracing::{debug, info, warn};

fn request(req: Request) -> anyhow::Result<Response> {
    let path =
        std::env::var_os(niri_ipc::socket::SOCKET_PATH_ENV).ok_or_else(|| anyhow::anyhow!("NIRI_SOCKET not set"))?;
    let reply: Reply = niri_ipc::socket::Socket::connect_to(path)?.send(req)?;
    reply.map_err(anyhow::Error::msg)
}

/// Applies the saved layout for the connected monitors, if there is one, and returns the
/// connector name of the main display. Only when the set of connected monitors isn't the one it
/// was last applied for: otherwise a monitor being turned off or on (Settings trying a layout out)
/// would bring the saved layout back.
pub fn apply_saved_layout(dry_run: bool) -> Option<String> {
    let outputs = match request(Request::Outputs) {
        Ok(Response::Outputs(o)) => o,
        Ok(_) => return None,
        Err(err) => {
            warn!("monitors: cannot list outputs: {err:#}");
            return None;
        }
    };
    let layouts = load_layouts();
    let main = primary(&layouts, &outputs);
    if dry_run {
        println!("main display: {main:?}");
    }
    let mut connected: Vec<String> = outputs.keys().cloned().collect();
    connected.sort();
    if !dry_run {
        static APPLIED: std::sync::Mutex<Vec<String>> = std::sync::Mutex::new(Vec::new());
        let mut applied = APPLIED.lock().unwrap();
        if *applied == connected {
            return main;
        }
        *applied = connected;
    }
    let Some(plan) = find(&layouts, &outputs) else {
        if dry_run {
            println!("no saved layout for the connected monitors");
        }
        debug!("monitors: no saved layout for the connected monitors");
        return main;
    };
    for Placement { name, logical, conf: mc, mirror } in plan {
        let out = &outputs[&name];
        let mut actions = Vec::new();
        if logical.off {
            if out.logical.is_some() {
                actions.push(OutputAction::Off);
            }
            run(&name, actions, dry_run);
            continue;
        }
        if out.logical.is_none() && out.mirror_of.is_none() {
            actions.push(OutputAction::On);
        }
        if out.mirror_of != mirror {
            actions.push(OutputAction::Mirror { source: mirror.clone() });
        }
        if let Some(vrr) = mc.vrr.filter(|v| out.vrr_supported && *v != out.vrr_enabled) {
            actions.push(OutputAction::Vrr {
                vrr: VrrToSet {
                    vrr,
                    on_demand: false,
                },
            });
        }
        if let Some((width, height, rate)) = mc.mode {
            let current = out.current_mode.and_then(|i| out.modes.get(i));
            let same = current.is_some_and(|m| {
                m.width == width && m.height == height && (m.refresh_rate as f64 / 1000. - rate).abs() < 0.01
            });
            if !same {
                actions.push(OutputAction::Mode {
                    mode: ModeToSet::Specific(ConfiguredMode {
                        width,
                        height,
                        refresh: Some(rate),
                    }),
                });
            }
        }
        if mirror.is_some() {
            // It shows the other one's desktop, so it has no place or scale.
            run(&name, actions, dry_run);
            continue;
        }
        let cur = out.logical.as_ref();
        if cur.is_none_or(|l| (l.scale - logical.scale).abs() > 1e-6) {
            actions.push(OutputAction::Scale {
                scale: ScaleToSet::Specific(logical.scale),
            });
        }
        if cur.is_none_or(|l| l.transform != logical.transform) {
            actions.push(OutputAction::Transform {
                transform: logical.transform,
            });
        }
        if cur.is_none_or(|l| l.x != logical.x || l.y != logical.y) {
            actions.push(OutputAction::Position {
                position: PositionToSet::Specific(ConfiguredPosition {
                    x: logical.x,
                    y: logical.y,
                }),
            });
        }
        run(&name, actions, dry_run);
    }
    main
}

fn run(name: &str, actions: Vec<OutputAction>, dry_run: bool) {
    if dry_run {
        println!("{name}: {actions:?}");
        return;
    }
    if !actions.is_empty() {
        info!("monitors: applying saved layout to {name}: {actions:?}");
    }
    for action in actions {
        if let Err(err) = request(Request::Output {
            output: name.to_owned(),
            action,
        }) {
            warn!("monitors: {name}: {err:#}");
        }
    }
}
