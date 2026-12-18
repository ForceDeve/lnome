//! lnome: per-step CPU time inside a frame, read by niri's frame_stats (src/frame_stats.rs).
//! Thread CPU time, so time waiting in the kernel or for the GPU doesn't count.

use std::cell::RefCell;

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
    add(name, 0, n);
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
pub struct Scope(&'static str, u64);

/// Starts timing a step.
pub fn scope(name: &'static str) -> Scope {
    Scope(name, now_ns())
}

impl Drop for Scope {
    fn drop(&mut self) {
        add(self.0, now_ns().saturating_sub(self.1), 1);
    }
}

/// Everything so far on this thread: (name, ns, count), and starts again.
pub fn take() -> Vec<(&'static str, u64, u64)> {
    ACC.with_borrow_mut(std::mem::take)
}
