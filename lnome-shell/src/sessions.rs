//! What the login screen can start and for whom: the desktops installed here (the same files GDM
//! reads) and the people with an account.

use std::ffi::CStr;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, PartialEq)]
pub struct Session {
    /// The file's name without `.desktop`.
    pub id: String,
    pub file: PathBuf,
    /// As shown: "GNOME on X11".
    pub name: String,
    pub wayland: bool,
    /// `XDG_CURRENT_DESKTOP`.
    pub desktops: String,
}

impl Session {
    pub fn key(&self) -> String {
        format!("{}:{}", if self.wayland { "wayland" } else { "x11" }, self.id)
    }
}

/// The desktops installed here, lnome first. `dirs` are data folders, the first one wins.
pub fn sessions(dirs: &[PathBuf]) -> Vec<Session> {
    let x11 = std::env::var_os("LNOME_GREET_DATA").is_some() || in_path("startx");
    let mut found: Vec<Session> = Vec::new();
    for (sub, wayland) in [("wayland-sessions", true), ("xsessions", false)] {
        if !wayland && !x11 {
            continue;
        }
        for dir in dirs {
            let Ok(rd) = std::fs::read_dir(dir.join(sub)) else { continue };
            let mut files: Vec<PathBuf> = rd.flatten().map(|e| e.path()).collect();
            files.sort();
            for file in files {
                let Ok(text) = std::fs::read_to_string(&file) else { continue };
                let Some(s) = parse(&file, &text, wayland) else { continue };
                // Debian has GNOME twice, as "GNOME" and "GNOME on Wayland" (or "on Xorg").
                if !found.iter().any(|f| f.wayland == wayland && (f.id == s.id || f.name == s.name)) {
                    found.push(s);
                }
            }
        }
    }
    let names: Vec<(String, bool)> = found.iter().map(|s| (s.name.clone(), s.wayland)).collect();
    for s in &mut found {
        if names.iter().any(|(n, w)| *n == s.name && *w != s.wayland) {
            s.name.push_str(if s.wayland { " on Wayland" } else { " on X11" });
        }
    }
    found.sort_by_key(|s| (s.id != "lnome", s.name.to_lowercase()));
    found
}

fn parse(file: &Path, text: &str, wayland: bool) -> Option<Session> {
    let id = file.file_name()?.to_str()?.strip_suffix(".desktop")?.to_owned();
    // It becomes part of a command line.
    if !file.to_str()?.chars().all(|c| c.is_ascii_alphanumeric() || "/._+-".contains(c)) {
        return None;
    }
    let section = text.lines().skip_while(|l| l.trim() != "[Desktop Entry]").skip(1);
    let section: Vec<&str> = section.take_while(|l| !l.starts_with('[')).collect();
    let get = |key: &str| {
        section.iter().find_map(|l| {
            let (k, v) = l.split_once('=')?;
            (k.trim() == key).then(|| v.trim().to_owned()).filter(|v| !v.is_empty())
        })
    };
    if [get("Hidden"), get("NoDisplay")].contains(&Some("true".into())) {
        return None;
    }
    get("Exec")?;
    if get("TryExec").is_some_and(|t| !in_path(&t)) {
        return None;
    }
    let mut name = get("Name")?;
    for end in [" on Wayland", " on Xorg", " on X11", " (Wayland)", " (Xorg)", " (X11)"] {
        if let Some(n) = name.strip_suffix(end) {
            name = n.to_owned();
        }
    }
    let desktops = get("DesktopNames").unwrap_or_default();
    let desktops = desktops.split(';').filter(|d| !d.is_empty()).collect::<Vec<_>>().join(":");
    Some(Session { id, file: file.to_owned(), name, wayland, desktops })
}

fn in_path(program: &str) -> bool {
    if program.starts_with('/') {
        return Path::new(program).exists();
    }
    let path = std::env::var("PATH").unwrap_or_default();
    let mut dirs = path.split(':').chain(["/usr/local/bin", "/usr/bin", "/bin"]);
    dirs.any(|d| Path::new(d).join(program).exists())
}

#[derive(Debug, Clone, PartialEq)]
pub struct User {
    pub name: String,
    pub full_name: String,
    pub uid: u32,
    pub home: PathBuf,
}

/// Everyone who can log in, as GDM lists them: real accounts (Debian: 1000 to 59999) with a shell.
pub fn users() -> Vec<User> {
    let mut out: Vec<User> = Vec::new();
    // SAFETY: getpwent's entries are copied before the next call; nothing else here uses it.
    unsafe {
        let text = |p: *const libc::c_char| {
            if p.is_null() { String::new() } else { CStr::from_ptr(p).to_string_lossy().into_owned() }
        };
        libc::setpwent();
        loop {
            let p = libc::getpwent();
            if p.is_null() {
                break;
            }
            let (uid, name, shell) = ((*p).pw_uid, text((*p).pw_name), text((*p).pw_shell));
            let no_shell = ["nologin", "false", "sync"].iter().any(|s| shell.rsplit('/').next() == Some(s));
            if !(1000..60000).contains(&uid) || no_shell || out.iter().any(|u| u.uid == uid) {
                continue;
            }
            let full = text((*p).pw_gecos).split(',').next().unwrap_or_default().trim().to_owned();
            out.push(User {
                full_name: if full.is_empty() { name.clone() } else { full },
                name,
                uid,
                home: text((*p).pw_dir).into(),
            });
        }
        libc::endpwent();
    }
    out.sort_by_key(|u| u.full_name.to_lowercase());
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn entry(name: &str, exec: &str) -> String {
        format!("[Desktop Entry]\nName={name}\nName[ro]=x\nExec={exec}\nDesktopNames=A;B;\n[Other]\nName=no\n")
    }

    #[test]
    fn parses() {
        let s = parse(Path::new("/x/gnome.desktop"), &entry("GNOME on Xorg", "g"), false).unwrap();
        assert_eq!((s.name.as_str(), s.desktops.as_str(), s.key().as_str()), ("GNOME", "A:B", "x11:gnome"));
        assert!(parse(Path::new("/x/a b.desktop"), &entry("A", "a"), true).is_none());
        assert!(parse(Path::new("/x/a;b.desktop"), &entry("A", "a"), true).is_none());
        assert!(parse(Path::new("/x/a.desktop"), &entry("A", ""), true).is_none());
        let hidden = entry("A", "a").replace("Exec", "Hidden=true\nExec");
        assert!(parse(Path::new("/x/a.desktop"), &hidden, true).is_none());
        let missing = entry("A", "a").replace("Exec", "TryExec=/no/such/thing\nExec");
        assert!(parse(Path::new("/x/a.desktop"), &missing, true).is_none());
    }

    #[test]
    fn lists() {
        let d = std::env::temp_dir().join(format!("lnome-sessions-{}", std::process::id()));
        for sub in ["wayland-sessions", "xsessions"] {
            std::fs::create_dir_all(d.join(sub)).unwrap();
        }
        let put = |f: &str, name: &str| std::fs::write(d.join(f), entry(name, "x")).unwrap();
        put("wayland-sessions/gnome.desktop", "GNOME");
        put("wayland-sessions/gnome-wayland.desktop", "GNOME on Wayland");
        put("wayland-sessions/lnome.desktop", "lnome");
        put("xsessions/gnome.desktop", "GNOME");
        put("xsessions/gnome-xorg.desktop", "GNOME on Xorg");
        put("xsessions/i3.desktop", "i3");
        std::env::set_var("LNOME_GREET_DATA", "x");
        let names: Vec<String> = sessions(&[d.clone(), d.join("none")]).into_iter().map(|s| s.name).collect();
        assert_eq!(names, ["lnome", "GNOME on Wayland", "GNOME on X11", "i3"]);
        std::fs::remove_dir_all(d).unwrap();
    }
}
