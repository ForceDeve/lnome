//! lnome: the safety net for waking from sleep.
//!
//! - Before the session pauses (sleep, or switching to another VT), the open apps are written to
//!   `$XDG_STATE_HOME/lnome/session-apps`: app id and program, one per line.
//! - For a minute after waking a watchdog thread runs. If niri's main loop stops answering (stuck
//!   in the GPU driver), or the GPU couldn't be rebuilt (tty.rs), niri gives up: it writes
//!   `wake-failed` next to that list and exits. The session ends, the login screen comes back
//!   (nothing restarts niri inside the old session, so a locked screen stays locked), and after
//!   logging in lnome-dialogs offers to reopen the apps.
//!
//! Outside that minute nothing runs: no thread, no timer.

use std::io::Write as _;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::OnceLock;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use smithay::reexports::calloop::timer::{TimeoutAction, Timer};
use smithay::reexports::calloop::LoopHandle;

use crate::niri::State;

/// How long after waking the watchdog runs.
const WATCH: Duration = Duration::from_secs(60);
/// How long the main loop may go without a beat before it counts as stuck.
const STUCK: Duration = Duration::from_secs(15);
/// How often the main loop beats while watched.
const BEAT_EVERY: Duration = Duration::from_secs(2);

static START: OnceLock<Instant> = OnceLock::new();
static BEAT_MS: AtomicU64 = AtomicU64::new(0);
static ARMED: AtomicBool = AtomicBool::new(false);
static GENERATION: AtomicU64 = AtomicU64::new(0);

fn now_ms() -> u64 {
    START.get_or_init(Instant::now).elapsed().as_millis() as u64
}

fn beat() {
    BEAT_MS.store(now_ms(), Ordering::Relaxed);
}

fn state_dir() -> Option<PathBuf> {
    let base = std::env::var_os("XDG_STATE_HOME")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".local/state")))?;
    Some(base.join("lnome"))
}

fn write_atomic(name: &str, text: &str) {
    let Some(dir) = state_dir() else { return };
    let _ = std::fs::create_dir_all(&dir);
    let tmp = dir.join(format!(".{name}.new"));
    let ok = std::fs::File::create(&tmp)
        .and_then(|mut f| f.write_all(text.as_bytes()).and_then(|()| f.sync_all()))
        .is_ok();
    if ok {
        let _ = std::fs::rename(&tmp, dir.join(name));
    }
}

/// How often the computer has slept (or tried to) since it started.
pub fn sleep_count() -> u64 {
    ["success", "fail"]
        .iter()
        .filter_map(|f| std::fs::read_to_string(format!("/sys/power/suspend_stats/{f}")).ok())
        .filter_map(|s| s.trim().parse::<u64>().ok())
        .sum()
}

/// Before the session pauses: what's open, as (app id, pid).
pub fn save_apps(apps: impl IntoIterator<Item = (String, Option<i32>)>) {
    let mut seen = std::collections::HashSet::new();
    let mut text = String::new();
    for (app_id, pid) in apps {
        if app_id.is_empty() || !seen.insert(app_id.clone()) {
            continue;
        }
        let exe = pid
            .and_then(|pid| std::fs::read_link(format!("/proc/{pid}/exe")).ok())
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or_default();
        // Tabs and newlines can't be in either, but be safe.
        let clean = |s: &str| s.replace(['\t', '\n'], " ");
        text.push_str(&format!("{}\t{}\n", clean(&app_id), clean(&exe)));
    }
    write_atomic("session-apps", &text);
}

/// The session paused: nothing to watch until it's back.
pub fn disarm() {
    ARMED.store(false, Ordering::Relaxed);
    GENERATION.fetch_add(1, Ordering::Relaxed);
}

/// The session is back: watch the main loop for a minute.
pub fn arm(event_loop: &LoopHandle<'static, State>) {
    if std::env::var_os("LNOME_NO_WAKE_GUARD").is_some() {
        return;
    }
    let generation = GENERATION.fetch_add(1, Ordering::Relaxed) + 1;
    let armed_at = now_ms();
    beat();
    ARMED.store(true, Ordering::Relaxed);

    // The main loop's beat. A timer, because an idle loop (locked, nothing moving) otherwise
    // never wakes and would look stuck.
    let _ = event_loop.insert_source(Timer::from_duration(BEAT_EVERY), move |_, _, _| {
        if GENERATION.load(Ordering::Relaxed) != generation
            || now_ms().saturating_sub(armed_at) > WATCH.as_millis() as u64
        {
            ARMED.store(false, Ordering::Relaxed);
            return TimeoutAction::Drop;
        }
        beat();
        TimeoutAction::ToDuration(BEAT_EVERY)
    });

    let spawned = std::thread::Builder::new()
        .name("lnome wake guard".into())
        .spawn(move || loop {
            std::thread::sleep(Duration::from_secs(1));
            if GENERATION.load(Ordering::Relaxed) != generation || !ARMED.load(Ordering::Relaxed) {
                return;
            }
            let quiet = now_ms().saturating_sub(BEAT_MS.load(Ordering::Relaxed));
            if quiet > STUCK.as_millis() as u64 {
                give_up(&format!("niri stopped answering {}s after waking", quiet / 1000));
            }
        });
    if let Err(err) = spawned {
        warn!("couldn't start the wake guard: {err}");
    }
}

/// A GPU is being rebuilt after waking (tty.rs).
pub fn rebuilding_gpu() {
    warn!("the GPU lost its memory while asleep; rebuilding the renderer");
}

/// Can't recover: note why, and end the session (back to the login screen).
pub fn give_up(reason: &str) -> ! {
    error!("{reason}: ending the session; the open apps can be reopened after logging in");
    let when = SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    write_atomic("wake-failed", &format!("{when}\n{reason}\n"));
    // Not a normal exit: the main thread may be stuck inside the driver, holding locks.
    unsafe { libc::_exit(70) }
}
