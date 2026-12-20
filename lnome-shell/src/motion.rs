//! Which of the shell's animations are on (lnome Settings → Animations) and how long they take.
//! Off means nothing is drawn in between: no frames, no timers.

use std::sync::RwLock;

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Motion {
    /// The pills' menus grow out of their pill and shrink back into it.
    pub menus: bool,
    /// The app grid's pages slide.
    pub pages: bool,
    /// Times as long (1 = normal).
    pub slowdown: f32,
}

static CURRENT: RwLock<Motion> = RwLock::new(Motion { menus: true, pages: true, slowdown: 1. });

pub fn get() -> Motion {
    *CURRENT.read().unwrap_or_else(|e| e.into_inner())
}

pub fn set(m: Motion) {
    *CURRENT.write().unwrap_or_else(|e| e.into_inner()) = m;
}

/// How far a menu's animation of `secs` goes in `dt`: all the way when they're off.
pub fn menu_step(dt: f32, secs: f32) -> f32 {
    let m = get();
    if m.menus { dt / (secs * m.slowdown.max(0.05)) } else { 1. }
}
