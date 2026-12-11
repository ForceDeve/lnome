//! lnome: notices programs that have stopped responding.
//!
//! A program is asked for a sign of life (xdg-shell's ping) when its window gets a key press, a
//! click or is asked to close. If it doesn't answer in time, lnome-dialogs is told, which after a
//! while more offers to force it to quit; and told again if the answer comes after all.

use std::time::{Duration, Instant};

use calloop::timer::{TimeoutAction, Timer};
use smithay::utils::SERIAL_COUNTER;
use smithay::wayland::shell::xdg::{ShellClient, ToplevelSurface};

use crate::niri::Niri;
use crate::utils::spawning::spawn;
use crate::utils::with_toplevel_role;
use crate::window::mapped::MappedId;

/// No answer for this long: it isn't just busy for a moment. lnome-dialogs' `hang.c` knows this
/// number too.
const TIMEOUT: Duration = Duration::from_secs(5);
/// Keys come in fast; no need to ask for each.
const ASK_EVERY: Duration = Duration::from_secs(1);

/// A program that was asked and hasn't answered yet.
struct Ping {
    client: ShellClient,
    asked: Instant,
    pid: i32,
    /// lnome-dialogs knows about it.
    reported: bool,
}

#[derive(Default)]
pub struct Unresponsive {
    waiting: Vec<Ping>,
    last_ask: Option<(MappedId, Instant)>,
}

impl Niri {
    pub fn check_focused_window_responds(&mut self) {
        if !self.keyboard_focus.is_layout() {
            return;
        }
        let Some(mapped) = self.layout.focus() else {
            return;
        };
        let (id, toplevel) = (mapped.id(), mapped.toplevel().clone());
        let pid = mapped.credentials().map(|c| c.pid);
        self.check_responds(id, toplevel, pid);
    }

    pub fn check_window_under_cursor_responds(&mut self) {
        let Some(mapped) = self.window_under_cursor() else {
            return;
        };
        let (id, toplevel) = (mapped.id(), mapped.toplevel().clone());
        let pid = mapped.credentials().map(|c| c.pid);
        self.check_responds(id, toplevel, pid);
    }

    fn check_responds(&mut self, id: MappedId, toplevel: ToplevelSurface, pid: Option<i32>) {
        // Without knowing which program it is, there'd be nothing to offer.
        let Some(pid) = pid else { return };

        let now = Instant::now();
        let last = &mut self.unresponsive.last_ask;
        if last.is_some_and(|(last_id, at)| last_id == id && now - at < ASK_EVERY) {
            return;
        }
        *last = Some((id, now));

        let waiting = &mut self.unresponsive.waiting;
        waiting.retain(|p| p.client.alive());

        let client = toplevel.client();
        // Fails if it's still to answer the last one.
        if client.send_ping(SERIAL_COUNTER.next_serial()).is_err() {
            return;
        }
        waiting.push(Ping {
            client,
            asked: now,
            pid,
            reported: false,
        });

        let res = self
            .event_loop
            .insert_source(Timer::from_duration(TIMEOUT), move |_, _, state| {
                state.niri.check_answered(now, &toplevel);
                TimeoutAction::Drop
            });
        if let Err(err) = res {
            warn!("error inserting the ping timer: {err:?}");
        }
    }

    /// The time for the ping of `asked` is up.
    fn check_answered(&mut self, asked: Instant, toplevel: &ToplevelSurface) {
        let mut waiting = self.unresponsive.waiting.iter_mut();
        let Some(ping) = waiting.find(|p| p.asked == asked) else {
            return;
        };
        if !ping.client.alive() || !toplevel.alive() {
            return;
        }

        // X11 apps: it isn't them who'd be asked, and quitting this would end all of them.
        let comm = std::fs::read_to_string(format!("/proc/{}/comm", ping.pid)).unwrap_or_default();
        if comm.trim_end().starts_with("xwayland-satel") {
            return;
        }

        ping.reported = true;
        let pid = ping.pid.to_string();
        let (app_id, title) = with_toplevel_role(toplevel, |role| {
            (
                role.app_id.clone().unwrap_or_default(),
                role.title.clone().unwrap_or_default(),
            )
        });
        debug!(app_id, pid, "the app doesn't respond");
        spawn(
            vec![
                "lnome-dialogs".to_owned(),
                "--not-responding".to_owned(),
                pid,
                // Never taken for options.
                format!("app={app_id}"),
                format!("title={title}"),
            ],
            None,
        );
    }

    pub fn client_responded(&mut self, client: &ShellClient) {
        let waiting = &mut self.unresponsive.waiting;
        let Some(i) = waiting.iter().position(|p| p.client == *client) else {
            return;
        };
        let ping = waiting.swap_remove(i);
        if ping.reported {
            debug!(pid = ping.pid, "the app responds again");
            let pid = ping.pid.to_string();
            let args = ["lnome-dialogs", "--responding", &pid];
            spawn(args.map(str::to_owned).to_vec(), None);
        }
    }
}
