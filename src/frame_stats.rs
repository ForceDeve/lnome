//! lnome: what each frame costs, timed by niri itself.
//!
//! Every redraw is split into stages, each timed twice: wall-clock time, and the CPU time of
//! niri's main thread. Where the two differ, niri was waiting (on the GPU, the driver or the
//! kernel) rather than working. Time on the main thread outside redraws is the rest of niri's
//! work: client requests (commits, buffer uploads), input, timers.
//!
//! Counting costs two clock reads per stage, and only happens while a report is wanted. A report is written only while someone asks
//! for it: `LNOME_FRAME_STATS=1` in niri's environment (and the log, every 5 seconds), or a file
//! `$XDG_RUNTIME_DIR/lnome-frame-stats.want` touched in the last 10 seconds (Settings' "What it
//! costs"). The report goes to `$XDG_RUNTIME_DIR/lnome-frame-stats`.
//!
//! It also counts surface commits per program: who keeps asking for new frames.

use std::cell::RefCell;
use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::OnceLock;
use std::time::{Duration, Instant, SystemTime};

use smithay::reexports::wayland_server::backend::ClientId;
use smithay::reexports::wayland_server::protocol::wl_surface::WlSurface;
use smithay::reexports::wayland_server::{DisplayHandle, Resource};

#[derive(Debug, Clone, Copy)]
pub enum Stage {
    /// Niri::update_render_elements: layout, animations, what's where.
    Update,
    /// render_to_vec: gathering every element of the output.
    Elements,
    /// DrmCompositor::render_frame: damage, uploads, GL drawing.
    Draw,
    /// Waiting on the CPU for the GPU to finish the frame (when the driver needs it).
    SyncWait,
    /// DrmCompositor::queue_frame: the atomic commit (page flip).
    Queue,
    /// Frame callbacks to clients.
    Callbacks,
    /// Screencasts and screencopy.
    Capture,
    /// CompositorHandler::commit: a client's new buffer (outside redraws; per frame anyway).
    Commit,
}

const STAGES: usize = 8;
const NAMES: [&str; STAGES] = [
    "update", "elements", "draw", "sync_wait", "queue", "callbacks", "capture", "commit",
];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Outcome {
    Submitted,
    NoDamage,
    Skipped,
}

struct Acc {
    wall: [Duration; STAGES],
    cpu: [Duration; STAGES],
    redraw_wall: Duration,
    redraw_cpu: Duration,
    submitted: u32,
    no_damage: u32,
    skipped: u32,
    since: Instant,
    thread_cpu_at_since: Duration,
    /// Commits per client in this period.
    commits: HashMap<ClientId, u32>,
    /// Damage rectangles sent by clients, and after merging.
    rects_in: u64,
    rects_out: u64,
}

impl Acc {
    fn new() -> Self {
        Self {
            wall: [Duration::ZERO; STAGES],
            cpu: [Duration::ZERO; STAGES],
            redraw_wall: Duration::ZERO,
            redraw_cpu: Duration::ZERO,
            submitted: 0,
            no_damage: 0,
            skipped: 0,
            since: Instant::now(),
            thread_cpu_at_since: thread_cpu(),
            commits: HashMap::new(),
            rects_in: 0,
            rects_out: 0,
        }
    }
}

thread_local! {
    static ACC: RefCell<Acc> = RefCell::new(Acc::new());
    /// Client → pid, looked up once per client.
    static PIDS: RefCell<HashMap<ClientId, i32>> = RefCell::new(HashMap::new());
}

/// Whether somebody reads the statistics. Off, nothing is measured or remembered.
static ON: AtomicBool = AtomicBool::new(false);

fn is_on() -> bool {
    ON.load(Ordering::Relaxed)
}

/// A surface commit: counts it for its program.
pub fn commit(surface: &WlSurface) {
    if !is_on() {
        return;
    }
    let Some(handle) = surface.handle().upgrade() else {
        return;
    };
    let dh = DisplayHandle::from(handle);
    let Ok(client) = dh.get_client(surface.id()) else {
        return;
    };
    let id = client.id();
    let known = PIDS.with_borrow(|pids| pids.contains_key(&id));
    if !known {
        let pid = crate::utils::get_credentials_for_client(&dh, &client).map_or(0, |c| c.pid);
        PIDS.with_borrow_mut(|pids| pids.insert(id.clone(), pid));
    }
    ACC.with_borrow_mut(|acc| *acc.commits.entry(id).or_default() += 1);
}

/// A commit's damage rectangles, as sent and after merging.
pub fn damage_rects(before: usize, after: usize) {
    if !is_on() {
        return;
    }
    ACC.with_borrow_mut(|acc| {
        acc.rects_in += before as u64;
        acc.rects_out += after as u64;
    });
}

fn program(pid: i32) -> String {
    std::fs::read_to_string(format!("/proc/{pid}/comm"))
        .map(|s| s.trim().replace(' ', "_"))
        .unwrap_or_else(|_| "gone".to_owned())
}

/// CPU time of the calling thread.
pub fn thread_cpu() -> Duration {
    let mut ts = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    // SAFETY: a valid clock id and a valid pointer.
    unsafe { libc::clock_gettime(libc::CLOCK_THREAD_CPUTIME_ID, &mut ts) };
    Duration::new(ts.tv_sec as u64, ts.tv_nsec as u32)
}

/// Times its stage until dropped. Nothing in it: the statistics are off.
pub struct Timer(Option<Running>);

struct Running {
    stage: Option<Stage>,
    wall: Instant,
    cpu: Duration,
}

impl Timer {
    fn start(stage: Option<Stage>) -> Self {
        Self(is_on().then(|| Running {
            stage,
            wall: Instant::now(),
            cpu: thread_cpu(),
        }))
    }
}

impl Drop for Timer {
    fn drop(&mut self) {
        let Some(this) = self.0.take() else {
            return;
        };
        let wall = this.wall.elapsed();
        let cpu = thread_cpu().saturating_sub(this.cpu);
        ACC.with_borrow_mut(|acc| match this.stage {
            Some(stage) => {
                acc.wall[stage as usize] += wall;
                acc.cpu[stage as usize] += cpu;
            }
            None => {
                acc.redraw_wall += wall;
                acc.redraw_cpu += cpu;
            }
        });
    }
}

pub fn stage(stage: Stage) -> Timer {
    Timer::start(Some(stage))
}

/// Times a whole redraw (all its stages, and what's between them).
pub fn redraw() -> Timer {
    Timer::start(None)
}

pub fn outcome(outcome: Outcome) {
    if !is_on() {
        return;
    }
    ACC.with_borrow_mut(|acc| match outcome {
        Outcome::Submitted => acc.submitted += 1,
        Outcome::NoDamage => acc.no_damage += 1,
        Outcome::Skipped => acc.skipped += 1,
    });
}

const PERIOD: Duration = Duration::from_secs(5);

fn runtime_dir() -> Option<PathBuf> {
    std::env::var_os("XDG_RUNTIME_DIR").map(PathBuf::from)
}

fn by_env() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("LNOME_FRAME_STATS").is_some_and(|v| v != "0"))
}

fn wanted() -> bool {
    let Some(dir) = runtime_dir() else {
        return false;
    };
    std::fs::metadata(dir.join("lnome-frame-stats.want"))
        .and_then(|m| m.modified())
        .ok()
        .and_then(|t| SystemTime::now().duration_since(t).ok())
        .is_some_and(|age| age < Duration::from_secs(10))
}

fn ms_per_s(d: Duration, secs: f64) -> f64 {
    d.as_secs_f64() * 1000.0 / secs
}

/// Writes a report every 5 seconds while one is wanted. Call it often (once per event loop
/// iteration is fine: it's a clock read until a report is due).
pub fn maybe_report() {
    let due = ACC.with_borrow(|acc| acc.since.elapsed() >= PERIOD);
    if !due {
        return;
    }
    let acc = ACC.with_borrow_mut(|acc| std::mem::replace(acc, Acc::new()));
    // Inside smithay's frame (vendor/smithay/src/lnome_prof.rs); taken every period so it restarts.
    let inside = smithay::lnome_prof::take();
    let env = by_env();
    let on = env || wanted();
    smithay::lnome_prof::set_on(on);
    let was_on = ON.swap(on, Ordering::Relaxed);
    if !on {
        PIDS.with_borrow_mut(HashMap::clear);
        return;
    }
    // Just switched on: nothing was measured until now, the next period is the first.
    if !was_on {
        return;
    }

    let secs = acc.since.elapsed().as_secs_f64();
    let thread = thread_cpu().saturating_sub(acc.thread_cpu_at_since);
    let frames = acc.submitted + acc.no_damage + acc.skipped;
    let per_frame = |d: Duration| {
        if acc.submitted == 0 {
            0.0
        } else {
            d.as_secs_f64() * 1000.0 / f64::from(acc.submitted)
        }
    };

    // ms of the main thread's CPU per second = % of a core × 10.
    let mut text = format!(
        "seconds={secs:.1}\nframes_per_s={:.1}\nsubmitted_per_s={:.1}\nno_damage_per_s={:.1}\nskipped_per_s={:.1}\n\
         main_cpu_ms_per_s={:.2}\nredraw_cpu_ms_per_s={:.2}\nredraw_wall_ms_per_s={:.2}\nother_cpu_ms_per_s={:.2}\n\
         redraw_cpu_ms_per_frame={:.3}\nredraw_wall_ms_per_frame={:.3}\n",
        f64::from(frames) / secs,
        f64::from(acc.submitted) / secs,
        f64::from(acc.no_damage) / secs,
        f64::from(acc.skipped) / secs,
        ms_per_s(thread, secs),
        ms_per_s(acc.redraw_cpu, secs),
        ms_per_s(acc.redraw_wall, secs),
        ms_per_s(thread.saturating_sub(acc.redraw_cpu), secs),
        per_frame(acc.redraw_cpu),
        per_frame(acc.redraw_wall),
    );
    for (i, name) in NAMES.iter().enumerate() {
        text.push_str(&format!(
            "{name}_cpu_ms_per_frame={:.3}\n{name}_wall_ms_per_frame={:.3}\n",
            per_frame(acc.cpu[i]),
            per_frame(acc.wall[i]),
        ));
    }

    text.push_str(&format!(
        "damage_rects_in_per_s={:.1}\ndamage_rects_out_per_s={:.1}\n",
        acc.rects_in as f64 / secs,
        acc.rects_out as f64 / secs
    ));

    // Steps inside smithay: sm_<step>_ms_per_frame (time) and sm_<step>_n_per_frame (how often,
    // or a count such as damage rectangles).
    for (name, ns, n) in &inside {
        let per = |v: f64| if acc.submitted == 0 { 0.0 } else { v / f64::from(acc.submitted) };
        if *ns > 0 {
            text.push_str(&format!("sm_{name}_ms_per_frame={:.3}\n", per(*ns as f64 / 1e6)));
        }
        text.push_str(&format!("sm_{name}_n_per_frame={:.2}\n", per(*n as f64)));
    }

    // Who committed, most first: `commits=<per second> <pid> <program>`.
    let mut commits: Vec<(ClientId, u32)> = acc.commits.into_iter().collect();
    commits.sort_by(|a, b| b.1.cmp(&a.1));
    PIDS.with_borrow_mut(|pids| {
        for (id, n) in commits.iter().take(8) {
            let pid = pids.get(id).copied().unwrap_or(0);
            text.push_str(&format!("commits={:.1} {pid} {}\n", f64::from(*n) / secs, program(pid)));
        }
        // Forget clients that are gone.
        pids.retain(|_, pid| *pid == 0 || std::path::Path::new(&format!("/proc/{pid}")).exists());
    });

    if env {
        info!("frame stats:\n{text}");
    }
    if let Some(dir) = runtime_dir() {
        let path = dir.join("lnome-frame-stats");
        let tmp = dir.join(".lnome-frame-stats.tmp");
        if std::fs::write(&tmp, &text).is_ok() {
            let _ = std::fs::rename(&tmp, &path);
        }
    }
}
