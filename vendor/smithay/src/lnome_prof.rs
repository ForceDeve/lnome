//! lnome: per-step CPU time inside a frame, read by niri's frame_stats (src/frame_stats.rs).
//! Thread CPU time, so time waiting in the kernel or for the GPU doesn't count.

use std::cell::RefCell;
use std::sync::atomic::{AtomicBool, Ordering};

/// Reading the thread's clock is a system call, and there are dozens of steps in a frame: nothing is
/// measured until someone wants the numbers.
static ON: AtomicBool = AtomicBool::new(false);

/// Starts or stops measuring.
pub fn set_on(on: bool) {
    ON.store(on, Ordering::Relaxed);
}

thread_local! {
    static ACC: RefCell<Vec<(&'static str, u64, u64)>> = const { RefCell::new(Vec::new()) };
}

fn now_ns() -> u64 {
    let mut ts = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    // SAFETY: plain syscall with a valid pointer.
    unsafe { libc::clock_gettime(libc::CLOCK_THREAD_CPUTIME_ID, &mut ts) };
    ts.tv_sec as u64 * 1_000_000_000 + ts.tv_nsec as u64
}

/// Adds `n` to a counter (no time).
pub fn count(name: &'static str, n: u64) {
    if ON.load(Ordering::Relaxed) {
        add(name, 0, n);
    }
}

fn add(name: &'static str, ns: u64, n: u64) {
    ACC.with_borrow_mut(|acc| match acc.iter_mut().find(|e| e.0 == name) {
        Some(e) => {
            e.1 += ns;
            e.2 += n;
        }
        None => acc.push((name, ns, n)),
    });
}

/// Times until dropped.
#[derive(Debug)]
pub struct Scope(&'static str, Option<u64>);

/// Starts timing a step.
pub fn scope(name: &'static str) -> Scope {
    Scope(name, ON.load(Ordering::Relaxed).then(now_ns))
}

impl Drop for Scope {
    fn drop(&mut self) {
        if let Some(since) = self.1 {
            add(self.0, now_ns().saturating_sub(since), 1);
        }
    }
}

/// Everything so far on this thread: (name, ns, count), and starts again.
pub fn take() -> Vec<(&'static str, u64, u64)> {
    ACC.with_borrow_mut(std::mem::take)
}
