//! Installed applications, from freedesktop `.desktop` files.

use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone)]
pub struct AppEntry {
    /// Desktop file ID, without `.desktop` (e.g. `org.gnome.Nautilus`).
    pub id: String,
    pub name: String,
    pub icon: Option<String>,
    /// What starts it. Terminal programs (`Terminal=true`) are in FHI: `FHI -e htop`.
    pub exec: Option<String>,
    pub wm_class: Option<String>,
    /// Not shown in menus: `NoDisplay`, `OnlyShowIn`/`NotShowIn` for another desktop, or a
    /// `TryExec` that isn't installed (the same rules GNOME uses).
    pub no_display: bool,
    /// freedesktop `Categories` (GNOME app folders can collect apps by category).
    pub categories: Vec<String>,
    /// Index of the data dir it came from: lower = higher priority.
    pub rank: usize,
}

pub struct AppDb {
    /// Sorted by ID so lookups are deterministic.
    entries: Vec<AppEntry>,
    by_id: HashMap<String, usize>,
    app_id_cache: HashMap<String, Option<usize>>,
}

/// `$XDG_DATA_HOME` then `$XDG_DATA_DIRS`, in priority order.
pub fn data_dirs() -> Vec<PathBuf> {
    let mut dirs = Vec::new();
    match std::env::var_os("XDG_DATA_HOME").filter(|v| !v.is_empty()) {
        Some(v) => dirs.push(PathBuf::from(v)),
        None => {
            if let Some(home) = std::env::var_os("HOME") {
                dirs.push(Path::new(&home).join(".local/share"));
            }
        }
    }
    let sys = std::env::var("XDG_DATA_DIRS")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| "/usr/local/share:/usr/share".into());
    dirs.extend(sys.split(':').filter(|s| !s.is_empty()).map(PathBuf::from));
    // Flatpak's exported apps even if XDG_DATA_DIRS lacks them: it's fixed when the session
    // starts, so an app installed with `flatpak --user` for the first time afterwards (or a
    // session started without /etc/profile.d/flatpak.sh) would never show up otherwise.
    let mut flatpak = Vec::new();
    if let Some(home) = std::env::var_os("HOME") {
        flatpak.push(Path::new(&home).join(".local/share/flatpak/exports/share"));
    }
    flatpak.push(PathBuf::from("/var/lib/flatpak/exports/share"));
    for d in flatpak {
        if !dirs.contains(&d) && d.is_dir() {
            dirs.push(d);
        }
    }
    dirs
}

/// Watches the folders apps' launchers are in, and says when something was installed, removed or
/// changed there (apt, Flatpak, an app's own installer), a second after the last change of a batch.
/// Folders that appear later (a first `flatpak --user` install) are picked up within half a minute.
pub fn spawn_watcher(tx: smithay_client_toolkit::reexports::calloop::channel::Sender<()>) {
    watch(|| data_dirs().into_iter().map(|d| d.join("applications")).collect(), tx);
}

fn watch(
    folders: impl Fn() -> Vec<PathBuf> + Send + 'static,
    tx: smithay_client_toolkit::reexports::calloop::channel::Sender<()>,
) {
    use std::os::fd::FromRawFd;
    use std::os::unix::ffi::OsStrExt;
    let _ = std::thread::Builder::new().name("apps-watch".to_owned()).spawn(move || {
        // SAFETY: plain syscalls; the fd is owned by the File.
        let fd = unsafe { libc::inotify_init1(libc::IN_CLOEXEC | libc::IN_NONBLOCK) };
        if fd < 0 {
            return;
        }
        let mut events = unsafe { fs::File::from_raw_fd(fd) };
        let mask = libc::IN_CREATE | libc::IN_DELETE | libc::IN_MOVED_TO | libc::IN_MOVED_FROM | libc::IN_CLOSE_WRITE;
        let watch_all = || {
            for apps in folders() {
                if let Ok(p) = std::ffi::CString::new(apps.as_os_str().as_bytes()) {
                    // Adding an existing watch again changes nothing; a missing folder just fails.
                    unsafe { libc::inotify_add_watch(fd, p.as_ptr(), mask) };
                }
            }
        };
        watch_all();
        let mut buf = [0u8; 4096];
        let poll = |ms: i32| {
            let mut pfd = libc::pollfd { fd, events: libc::POLLIN, revents: 0 };
            // SAFETY: one valid pollfd.
            unsafe { libc::poll(&mut pfd, 1, ms) > 0 }
        };
        loop {
            if !poll(30_000) {
                watch_all();
                continue;
            }
            // A batch (apt writes many files, Flatpak swaps links): wait until it's quiet for a second.
            loop {
                while matches!(std::io::Read::read(&mut events, &mut buf), Ok(n) if n > 0) {}
                if !poll(1000) {
                    break;
                }
            }
            watch_all();
            if tx.send(()).is_err() {
                return;
            }
        }
    });
}

impl AppDb {
    pub fn load() -> Self {
        let mut found: HashMap<String, AppEntry> = HashMap::new();
        let desktops = current_desktops();
        for (rank, dir) in data_dirs().into_iter().enumerate() {
            let apps = dir.join("applications");
            scan(&apps, &apps, rank, &desktops, &mut found);
        }
        let mut entries: Vec<_> = found.into_values().collect();
        entries.sort_by(|a, b| a.id.cmp(&b.id));
        let by_id = entries.iter().enumerate().map(|(i, e)| (e.id.clone(), i)).collect();
        Self {
            entries,
            by_id,
            app_id_cache: HashMap::new(),
        }
    }

    /// Entries shown in app menus that have something to run. When two have the same name (e.g.
    /// the same app installed as a Flatpak and as a .deb), only the one from the
    /// highest-priority data dir is listed.
    pub fn launchable(&self) -> Vec<&AppEntry> {
        let mut best: HashMap<String, &AppEntry> = HashMap::new();
        for e in self.entries.iter().filter(|e| !e.no_display && e.exec.is_some() && !e.name.is_empty()) {
            best.entry(e.name.to_lowercase())
                .and_modify(|b| {
                    if (e.rank, &e.id) < (b.rank, &b.id) {
                        *b = e;
                    }
                })
                .or_insert(e);
        }
        let mut out: Vec<_> = best.into_values().collect();
        out.sort_by(|a, b| a.id.cmp(&b.id));
        out
    }

    pub fn get(&self, id: &str) -> Option<&AppEntry> {
        let id = id.strip_suffix(".desktop").unwrap_or(id);
        self.by_id.get(id).map(|&i| &self.entries[i])
    }

    /// Finds the desktop entry for a window's Wayland app_id (or X11 WM_CLASS).
    pub fn find_for_app_id(&mut self, app_id: &str) -> Option<&AppEntry> {
        let idx = match self.app_id_cache.get(app_id) {
            Some(&idx) => idx,
            None => {
                let idx = self.match_app_id(app_id);
                self.app_id_cache.insert(app_id.to_owned(), idx);
                idx
            }
        };
        idx.map(|i| &self.entries[i])
    }

    fn match_app_id(&self, app_id: &str) -> Option<usize> {
        if let Some(&i) = self.by_id.get(app_id) {
            return Some(i);
        }
        let lower = app_id.to_lowercase();
        let last = |s: &str| s.rsplit('.').next().unwrap_or(s).to_lowercase();
        let exec_name = |e: &AppEntry| {
            let exec = e.exec.as_deref()?;
            let cmd = exec.strip_prefix(IN_TERMINAL).unwrap_or(exec).split_whitespace().next()?;
            let cmd = cmd.trim_matches('"');
            Some(cmd.rsplit('/').next().unwrap_or(cmd).to_lowercase())
        };

        // Rules from most to least specific; entries shown in menus win over hidden ones.
        let rules: [&dyn Fn(&AppEntry) -> bool; 4] = [
            &|e| e.id.to_lowercase() == lower,
            &|e| e.wm_class.as_deref().is_some_and(|c| c.to_lowercase() == lower),
            &|e| last(&e.id) == last(app_id),
            &|e| exec_name(e).is_some_and(|n| n == lower),
        ];
        for rule in rules {
            let mut hit = None;
            for (i, e) in self.entries.iter().enumerate() {
                if rule(e) {
                    if !e.no_display {
                        return Some(i);
                    }
                    hit.get_or_insert(i);
                }
            }
            if hit.is_some() {
                return hit;
            }
        }
        None
    }
}

fn scan(root: &Path, dir: &Path, rank: usize, desktops: &[String], found: &mut HashMap<String, AppEntry>) {
    let Ok(read) = fs::read_dir(dir) else { return };
    for item in read.flatten() {
        let path = item.path();
        if path.is_dir() {
            scan(root, &path, rank, desktops, found);
            continue;
        }
        if path.extension().is_none_or(|e| e != "desktop") {
            continue;
        }
        let Ok(rel) = path.strip_prefix(root) else { continue };
        let id = rel.with_extension("").to_string_lossy().replace('/', "-");
        // Earlier data dirs take priority, and a hidden entry still shadows later ones.
        if found.contains_key(&id) {
            continue;
        }
        if let Some(entry) = parse(&path, id.clone(), rank, desktops) {
            found.insert(id, entry);
        } else {
            found.insert(
                id.clone(),
                AppEntry {
                    id,
                    name: String::new(),
                    icon: None,
                    exec: None,
                    wm_class: None,
                    no_display: true,
                    categories: Vec::new(),
                    rank,
                },
            );
        }
    }
}

/// Runs a program in a terminal; its command line follows.
const IN_TERMINAL: &str = "FHI -e ";

fn parse(path: &Path, id: String, rank: usize, desktops: &[String]) -> Option<AppEntry> {
    let text = fs::read_to_string(path).ok()?;
    let mut in_main = false;
    let mut kv: HashMap<&str, &str> = HashMap::new();
    for line in text.lines() {
        let line = line.trim();
        if line.starts_with('[') {
            in_main = line == "[Desktop Entry]";
            continue;
        }
        if !in_main || line.starts_with('#') {
            continue;
        }
        if let Some((k, v)) = line.split_once('=') {
            kv.entry(k.trim()).or_insert(v.trim());
        }
    }
    if kv.get("Type").copied() != Some("Application") || kv.get("Hidden") == Some(&"true") {
        return None;
    }
    let s = |k: &str| kv.get(k).filter(|v| !v.is_empty()).map(|v| v.to_string());
    let list = |k: &str| -> Vec<String> {
        kv.get(k).map_or_else(Vec::new, |v| v.split(';').filter(|x| !x.is_empty()).map(str::to_owned).collect())
    };
    let ours = |l: &[String]| l.iter().any(|d| desktops.iter().any(|c| c.eq_ignore_ascii_case(d)));
    let only = list("OnlyShowIn");
    let wrong_desktop = (!only.is_empty() && !ours(&only)) || ours(&list("NotShowIn"));
    let missing = kv.get("TryExec").is_some_and(|t| !t.is_empty() && !on_path(t));
    Some(AppEntry {
        name: s("Name").unwrap_or_else(|| id.clone()),
        id,
        icon: s("Icon"),
        exec: s("Exec").map(|e| if kv.get("Terminal") == Some(&"true") { format!("{IN_TERMINAL}{e}") } else { e }),
        wm_class: s("StartupWMClass"),
        no_display: kv.get("NoDisplay") == Some(&"true") || wrong_desktop || missing,
        categories: list("Categories"),
        rank,
    })
}

/// `XDG_CURRENT_DESKTOP` split on `:` (lnome runs as `lnome:GNOME`).
fn current_desktops() -> Vec<String> {
    std::env::var("XDG_CURRENT_DESKTOP")
        .unwrap_or_default()
        .split(':')
        .filter(|s| !s.is_empty())
        .map(str::to_owned)
        .collect()
}

fn on_path(program: &str) -> bool {
    use std::os::unix::fs::PermissionsExt;
    let exe = |p: &Path| fs::metadata(p).is_ok_and(|m| m.is_file() && m.permissions().mode() & 0o111 != 0);
    if program.contains('/') {
        return exe(Path::new(program));
    }
    std::env::var_os("PATH").is_some_and(|path| std::env::split_paths(&path).any(|d| exe(&d.join(program))))
}

/// Turns a desktop entry `Exec` line into a shell command: drops field codes like `%U` and
/// Flatpak's `@@u … @@` file-forwarding markers (the dock never passes files).
pub fn exec_to_shell(exec: &str) -> String {
    exec.split_whitespace()
        .filter(|t| !matches!(*t, "@@" | "@@u" | "@@f"))
        .filter(|t| !(t.len() == 2 && t.starts_with('%') && *t != "%%"))
        .map(|t| t.replace("%%", "%"))
        .collect::<Vec<_>>()
        .join(" ")
}

#[cfg(test)]
mod tests {
    /// An app installed: told once for the batch, about a second later. A folder made after the start
    /// (a first `flatpak --user` install) is the one test left to the 30 s re-check, not run here.
    #[test]
    fn watcher_sees_installs() {
        use smithay_client_toolkit::reexports::calloop::{channel, EventLoop};
        use std::time::{Duration, Instant};
        let dir = std::env::temp_dir().join(format!("lnome-apps-{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let d = dir.clone();
        let (tx, rx) = channel::channel();
        watch(move || vec![d.clone()], tx);
        let mut ev: EventLoop<u32> = EventLoop::try_new().unwrap();
        ev.handle().insert_source(rx, |e, _, n: &mut u32| if let channel::Event::Msg(()) = e { *n += 1 }).unwrap();
        std::thread::sleep(Duration::from_millis(200));
        for i in 0..5 {
            fs::write(dir.join(format!("app{i}.desktop")), "[Desktop Entry]\n").unwrap();
        }
        let start = Instant::now();
        let mut n = 0;
        while start.elapsed() < Duration::from_secs(4) {
            ev.dispatch(Duration::from_millis(100), &mut n).unwrap();
        }
        let _ = fs::remove_dir_all(&dir);
        assert_eq!(n, 1, "one notice for the batch");
    }

    use super::*;

    #[test]
    fn exec_cleanup() {
        assert_eq!(
            exec_to_shell("/usr/bin/flatpak run --command=spotify com.spotify.Client @@u %U @@"),
            "/usr/bin/flatpak run --command=spotify com.spotify.Client"
        );
        assert_eq!(exec_to_shell("\"/opt/py charm.sh\" %f"), "\"/opt/py charm.sh\"");
        assert_eq!(exec_to_shell("app --pct=50%%"), "app --pct=50%");
    }
}
