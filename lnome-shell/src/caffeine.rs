//! Caffeine (quick settings tile, a cup in the status pill): while it's on, the screen neither
//! locks nor turns off by itself. The state is a flag file in the runtime directory, so it ends
//! with the session; `lnome-settings --run-idle` (which starts swayidle) leaves the idle timeouts
//! out while it exists, and is restarted on every change. Locking before suspend stays.

use std::path::PathBuf;

use niri_ipc::Action;

use crate::ipc;

fn flag() -> PathBuf {
    let dir = std::env::var_os("XDG_RUNTIME_DIR").unwrap_or_else(|| "/tmp".into());
    PathBuf::from(dir).join("lnome/caffeine")
}

pub fn is_on() -> bool {
    flag().exists()
}

pub fn set(on: bool) {
    let path = flag();
    let res = if on {
        path.parent().map_or(Ok(()), std::fs::create_dir_all).and_then(|()| std::fs::write(&path, b"on\n"))
    } else {
        match std::fs::remove_file(&path) {
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(()),
            r => r,
        }
    };
    if let Err(e) = res {
        tracing::warn!("caffeine: {}: {e}", path.display());
        return;
    }
    // swayidle reads its timeouts only when it starts (as lnome Settings does on a change).
    ipc::action(Action::SpawnSh {
        command: "pkill -x swayidle; setsid -f lnome-settings --run-idle".into(),
    });
}
