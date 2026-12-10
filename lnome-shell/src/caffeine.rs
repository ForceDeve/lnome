//! Caffeine (quick settings tile, a cup in the status pill): while it's on, the screen neither
//! locks nor turns off by itself. The state is a flag file in the runtime directory, so it ends
//! with the session; `lnome-settings --run-idle` (which starts swayidle) leaves the idle timeouts
//! out while it exists, and is restarted on every change. Locking before suspend stays.
//!
//! 400mg goes further: the computer doesn't sleep at all. The file then says "400mg", which
//! lnome-dialogs (awake.c) watches for, to hold systemd's lock on sleeping and the lid.

use std::path::PathBuf;

use niri_ipc::Action;

use crate::ipc;

fn flag() -> PathBuf {
    let dir = std::env::var_os("XDG_RUNTIME_DIR").unwrap_or_else(|| "/tmp".into());
    PathBuf::from(dir).join("lnome/caffeine")
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Level {
    #[default]
    Off,
    /// The screen neither locks nor turns off by itself.
    Caffeine,
    /// And the computer doesn't sleep at all, not even with the lid closed (400mg).
    Max,
}

pub const LEVELS: [Level; 3] = [Level::Off, Level::Caffeine, Level::Max];

pub fn level() -> Level {
    match std::fs::read_to_string(flag()) {
        Ok(text) if text.trim() == "400mg" => Level::Max,
        Ok(_) => Level::Caffeine,
        Err(_) => Level::Off,
    }
}

pub fn set(level: Level) {
    let path = flag();
    let write = |text: &str| path.parent().map_or(Ok(()), std::fs::create_dir_all).and_then(|()| std::fs::write(&path, text));
    let res = match level {
        Level::Caffeine => write("on\n"),
        Level::Max => write("400mg\n"),
        Level::Off => match std::fs::remove_file(&path) {
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(()),
            r => r,
        },
    };
    if let Err(e) = res {
        tracing::warn!("caffeine: {}: {e}", path.display());
        return;
    }
    // swayidle reads its timeouts only when it starts; this replaces the running one.
    ipc::action(Action::SpawnSh {
        command: "setsid -f lnome-settings --run-idle".into(),
    });
}
