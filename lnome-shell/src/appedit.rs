//! Arranging the app grid: moving apps and folders, making folders by dropping one app on
//! another, renaming folders, naming pages. Kept apart from the drawing so it can be tested.
//!
//! Saved where GNOME keeps its own arrangement (`org.gnome.shell app-picker-layout`,
//! `org.gnome.desktop.app-folders`), so GNOME shows the same; page titles, which GNOME doesn't
//! have, go in `~/.config/lnome/app-pages` (one line per page).

use std::collections::HashSet;
use std::path::PathBuf;
use std::process::Command;
use std::sync::Mutex;

use crate::appgrid::{quoted, App, Folder, Item, Settings, PAGE};

/// Where the dragged item came from (indices as shown, the item still in its place).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum From {
    Main { page: usize, idx: usize },
    Folder { f: usize, idx: usize },
}

/// Where it's dropped (indices as shown, the dragged item still in its place).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum To {
    /// In the main grid, before the item at `idx` (`idx` = page length: at the end). `page` may
    /// be one past the last: a new page.
    Before { page: usize, idx: usize },
    /// Onto the item at `idx`: an app makes a folder with it, a folder takes it in.
    Onto { page: usize, idx: usize },
    /// Into an open folder, before its app at `idx`.
    InFolder { f: usize, idx: usize },
}

#[derive(Clone, Debug, Default)]
pub struct Layout {
    pub folders: Vec<Folder>,
    pub pages: Vec<Vec<Item>>,
    /// Per page; "" = none. Kept as long as `pages`.
    pub titles: Vec<String>,
}

/// Moves an item. Returns the folder it made, if it made one (its index after the move).
/// Afterwards there are no empty folders (GNOME removes them too) and no empty pages.
pub fn move_item(l: &mut Layout, apps: &[App], from: From, to: To) -> Option<usize> {
    let item = match from {
        From::Main { page, idx } => *l.pages.get(page)?.get(idx)?,
        From::Folder { f, idx } => Item::App(*l.folders.get(f)?.apps.get(idx)?),
    };
    match to {
        To::Onto { page, idx } => {
            let target = *l.pages.get(page)?.get(idx)?;
            if target == item || !matches!(item, Item::App(_)) {
                return None; // onto itself; folders don't go in folders
            }
            if let (Item::App(a), Item::Folder(f)) = (item, target) {
                if l.folders[f].apps.contains(&a) && !matches!(from, From::Folder { f: g, .. } if g == f) {
                    return None; // already in there
                }
            }
        }
        To::InFolder { f, .. } => {
            if !matches!(item, Item::App(_)) || f >= l.folders.len() {
                return None;
            }
        }
        To::Before { page, .. } => {
            if page > l.pages.len() {
                return None;
            }
        }
    }
    // Indices of the target as they are once the item is out of its place.
    let main = |page: usize, idx: usize| match from {
        From::Main { page: p, idx: i } if p == page && i < idx => idx - 1,
        _ => idx,
    };
    let folder = |f: usize, idx: usize| match from {
        From::Folder { f: g, idx: i } if g == f && i < idx => idx - 1,
        _ => idx,
    };
    match from {
        From::Main { page, idx } => {
            l.pages[page].remove(idx);
        }
        From::Folder { f, idx } => {
            l.folders[f].apps.remove(idx);
        }
    }
    let mut made = None;
    match to {
        To::Before { page, idx } => {
            if page == l.pages.len() {
                l.pages.push(Vec::new());
            }
            let idx = main(page, idx).min(l.pages[page].len());
            l.pages[page].insert(idx, item);
            overflow(l, page);
        }
        To::Onto { page, idx } => {
            let idx = main(page, idx);
            let Item::App(a) = item else { unreachable!() };
            match l.pages[page][idx] {
                Item::Folder(f) => l.folders[f].apps.push(a),
                Item::App(b) => {
                    l.folders.push(Folder {
                        id: new_id(&l.folders),
                        name: folder_name(apps, b, a),
                        apps: vec![b, a],
                        categories: Vec::new(),
                    });
                    let f = l.folders.len() - 1;
                    l.pages[page][idx] = Item::Folder(f);
                    made = Some(f);
                }
            }
        }
        To::InFolder { f, idx } => {
            let Item::App(a) = item else { unreachable!() };
            let idx = folder(f, idx).min(l.folders[f].apps.len());
            l.folders[f].apps.insert(idx, a);
        }
    }
    let map = tidy(l);
    made.and_then(|f| map[f])
}

/// A full page passes its last item on to the next one, and so on.
fn overflow(l: &mut Layout, mut page: usize) {
    while l.pages[page].len() > PAGE {
        let last = l.pages[page].pop().unwrap();
        if page + 1 == l.pages.len() {
            l.pages.push(Vec::new());
        }
        l.pages[page + 1].insert(0, last);
        page += 1;
    }
}

/// Removes empty folders (from the pages too) and empty pages (with their titles). Returns
/// where each folder went (`None`: removed).
fn tidy(l: &mut Layout) -> Vec<Option<usize>> {
    let mut map = Vec::with_capacity(l.folders.len());
    let mut n = 0;
    for f in &l.folders {
        if f.apps.is_empty() {
            map.push(None);
        } else {
            map.push(Some(n));
            n += 1;
        }
    }
    l.folders.retain(|f| !f.apps.is_empty());
    for page in &mut l.pages {
        page.retain_mut(|item| match *item {
            Item::Folder(f) => match map[f] {
                Some(g) => {
                    *item = Item::Folder(g);
                    true
                }
                None => false,
            },
            Item::App(_) => true,
        });
    }
    l.titles.resize(l.pages.len(), String::new());
    let mut k = 0;
    l.titles.retain(|_| {
        k += 1;
        !l.pages[k - 1].is_empty()
    });
    l.pages.retain(|p| !p.is_empty());
    map
}

fn new_id(folders: &[Folder]) -> String {
    let t = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or_default();
    let mut n = 0u32;
    loop {
        let id = format!("lnome-{:x}{}", t, if n == 0 { String::new() } else { format!("-{n}") });
        if folders.iter().all(|f| f.id != id) {
            return id;
        }
        n += 1;
    }
}

/// A name for a new folder from what its two apps have in common (their menu categories).
pub fn folder_name(apps: &[App], a: usize, b: usize) -> String {
    const NAMES: &[(&str, &str)] = &[
        ("Game", "Games"),
        ("AudioVideo", "Media"),
        ("Audio", "Media"),
        ("Video", "Media"),
        ("Graphics", "Graphics"),
        ("Office", "Office"),
        ("Development", "Development"),
        ("Network", "Internet"),
        ("Education", "Education"),
        ("Science", "Science"),
        ("Settings", "Settings"),
        ("System", "System"),
        ("Utility", "Utilities"),
    ];
    let has = |i: usize, c: &str| apps[i].categories.iter().any(|x| x == c);
    NAMES
        .iter()
        .find(|(c, _)| has(a, c) && has(b, c))
        .map_or_else(|| "Folder".to_owned(), |(_, n)| (*n).to_owned())
}

/// A name or title as typed: one line, no quotes GNOME's settings format would need escaped.
pub fn clean(text: &str) -> String {
    text.replace(['\'', '\\'], "’").replace(['\n', '\r', '\t'], " ").trim().to_owned()
}

// ---------------------------------------------------------------------------------------------
// Saving

fn list(items: impl IntoIterator<Item = String>) -> String {
    let v: Vec<String> = items.into_iter().map(|s| format!("'{s}'")).collect();
    if v.is_empty() {
        "@as []".to_owned()
    } else {
        format!("[{}]", v.join(", "))
    }
}

fn folder_schema(id: &str) -> String {
    format!("org.gnome.desktop.app-folders.folder:/org/gnome/desktop/app-folders/folders/{id}/")
}

/// The commands that save `l`. `named`: folders whose name to write (new or renamed);
/// `removed`: folders that are gone; `children`: `folder-children` as it is now (folders lnome
/// doesn't show, empty ones, are kept).
pub fn commands(
    l: &Layout,
    apps: &[App],
    named: &HashSet<String>,
    removed: &[String],
    children: &[String],
) -> Vec<Vec<String>> {
    let set = |schema: &str, key: &str, value: String| {
        vec!["gsettings".into(), "set".into(), schema.to_owned(), key.to_owned(), value]
    };
    let mut out = Vec::new();
    for f in &l.folders {
        let schema = folder_schema(&f.id);
        if named.contains(&f.id) {
            out.push(set(&schema, "name", format!("'{}'", f.name)));
            out.push(set(&schema, "translate", "false".into()));
        }
        let members: HashSet<usize> = f.apps.iter().copied().collect();
        out.push(set(&schema, "apps", list(f.apps.iter().map(|&i| format!("{}.desktop", apps[i].id)))));
        out.push(set(&schema, "categories", list(f.categories.iter().cloned())));
        // Apps its categories would bring in that were taken out.
        let excluded = apps
            .iter()
            .enumerate()
            .filter(|(i, a)| !members.contains(i) && a.categories.iter().any(|c| f.categories.contains(c)))
            .map(|(_, a)| format!("{}.desktop", a.id));
        out.push(set(&schema, "excluded-apps", list(excluded)));
    }
    let mut ids: Vec<String> = l.folders.iter().map(|f| f.id.clone()).collect();
    for c in children {
        if !ids.contains(c) && !removed.contains(c) {
            ids.push(c.clone());
        }
    }
    out.push(set("org.gnome.desktop.app-folders", "folder-children", list(ids)));
    for id in removed {
        out.push(vec!["dconf".into(), "reset".into(), "-f".into(), format!("/org/gnome/desktop/app-folders/folders/{id}/")]);
    }
    let pages: Vec<String> = l
        .pages
        .iter()
        .map(|page| {
            let items: Vec<String> = page
                .iter()
                .enumerate()
                .map(|(n, item)| {
                    let key = match *item {
                        Item::App(i) => format!("{}.desktop", apps[i].id),
                        Item::Folder(f) => l.folders[f].id.clone(),
                    };
                    format!("'{key}': <{{'position': <{n}>}}>")
                })
                .collect();
            format!("{{{}}}", items.join(", "))
        })
        .collect();
    let layout = if pages.is_empty() { "@aa{sv} []".to_owned() } else { format!("[{}]", pages.join(", ")) };
    out.push(set("org.gnome.shell", "app-picker-layout", layout));
    out
}

pub fn titles_file() -> PathBuf {
    let base = std::env::var_os("XDG_CONFIG_HOME")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(std::env::var_os("HOME").unwrap_or_default()).join(".config"));
    base.join("lnome").join("app-pages")
}

pub fn load_titles() -> Vec<String> {
    std::fs::read_to_string(titles_file()).map(|t| t.lines().map(str::to_owned).collect()).unwrap_or_default()
}

/// One save at a time, in order.
static SAVING: Mutex<()> = Mutex::new(());

/// Saves in the background (each `gsettings` call takes a moment).
pub fn save(l: Layout, apps: Vec<App>, named: HashSet<String>, removed: Vec<String>, settings: impl Settings + Send + 'static) {
    if cfg!(test) {
        return; // tests never touch the real settings
    }
    std::thread::spawn(move || {
        let _one = SAVING.lock();
        let children = quoted(&settings.get("org.gnome.desktop.app-folders", "folder-children"));
        for cmd in commands(&l, &apps, &named, &removed, &children) {
            match Command::new(&cmd[0]).args(&cmd[1..]).output() {
                Ok(o) if o.status.success() => {}
                Ok(o) => tracing::warn!("app grid: {:?} failed: {}", cmd, String::from_utf8_lossy(&o.stderr).trim()),
                Err(e) => tracing::warn!("app grid: {:?}: {e}", cmd[0]),
            }
        }
        let path = titles_file();
        let mut titles = l.titles.clone();
        while titles.last().is_some_and(String::is_empty) {
            titles.pop();
        }
        let _ = std::fs::create_dir_all(path.parent().unwrap());
        if titles.is_empty() {
            let _ = std::fs::remove_file(&path);
        } else if let Err(e) = std::fs::write(&path, titles.join("\n") + "\n") {
            tracing::warn!("app grid: could not save the page titles: {e}");
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    fn app(id: &str, cats: &[&str]) -> App {
        App {
            id: id.into(),
            name: id.into(),
            icon: None,
            exec: String::new(),
            categories: cats.iter().map(|c| c.to_string()).collect(),
        }
    }

    fn folder(id: &str, apps: &[usize]) -> Folder {
        Folder { id: id.into(), name: id.into(), apps: apps.to_vec(), categories: Vec::new() }
    }

    use Item::{App as A, Folder as F};

    #[test]
    fn reorder_on_a_page() {
        let apps: Vec<App> = (0..4).map(|i| app(&format!("a{i}"), &[])).collect();
        let mut l = Layout { pages: vec![vec![A(0), A(1), A(2), A(3)]], ..Default::default() };
        // a0 dropped before a3 (the gap between a2 and a3).
        move_item(&mut l, &apps, From::Main { page: 0, idx: 0 }, To::Before { page: 0, idx: 3 });
        assert_eq!(l.pages[0], [A(1), A(2), A(0), A(3)]);
        // a3 to the front.
        move_item(&mut l, &apps, From::Main { page: 0, idx: 3 }, To::Before { page: 0, idx: 0 });
        assert_eq!(l.pages[0], [A(3), A(1), A(2), A(0)]);
        // Dropped where it was: nothing changes.
        move_item(&mut l, &apps, From::Main { page: 0, idx: 1 }, To::Before { page: 0, idx: 2 });
        assert_eq!(l.pages[0], [A(3), A(1), A(2), A(0)]);
    }

    #[test]
    fn pages_overflow_and_empty_ones_go() {
        let apps: Vec<App> = (0..30).map(|i| app(&format!("a{i}"), &[])).collect();
        let full: Vec<Item> = (0..PAGE).map(A).collect();
        let mut l = Layout {
            pages: vec![full, vec![A(24)]],
            titles: vec!["Main".into(), "Games".into()],
            ..Default::default()
        };
        // a24 onto the full first page: its last app moves on to page 2.
        move_item(&mut l, &apps, From::Main { page: 1, idx: 0 }, To::Before { page: 0, idx: 0 });
        assert_eq!(l.pages[0][0], A(24));
        assert_eq!(l.pages[0].len(), PAGE);
        assert_eq!(l.pages[1], [A(23)]);
        assert_eq!(l.titles, ["Main", "Games"]);
        // a23 to a new page: page 2 is empty and goes, with its title.
        move_item(&mut l, &apps, From::Main { page: 1, idx: 0 }, To::Before { page: 2, idx: 0 });
        assert_eq!(l.pages.len(), 2);
        assert_eq!(l.pages[1], [A(23)]);
        assert_eq!(l.titles, ["Main", ""]);
        // A page that doesn't exist yet, past the new one: refused.
        assert_eq!(move_item(&mut l, &apps, From::Main { page: 1, idx: 0 }, To::Before { page: 5, idx: 0 }), None);
    }

    #[test]
    fn folders_made_filled_and_emptied() {
        let apps = vec![app("mpv", &["AudioVideo", "Video"]), app("vlc", &["AudioVideo"]), app("calc", &[]), app("x", &[])];
        let mut l = Layout { pages: vec![vec![A(0), A(2), A(1), A(3)]], ..Default::default() };
        // vlc onto mpv: a "Media" folder where mpv was.
        let f = move_item(&mut l, &apps, From::Main { page: 0, idx: 2 }, To::Onto { page: 0, idx: 0 });
        assert_eq!(f, Some(0));
        assert_eq!(l.pages[0], [F(0), A(2), A(3)]);
        assert_eq!(l.folders[0].apps, [0, 1]);
        assert_eq!(l.folders[0].name, "Media");
        // x onto the folder; calc onto x is gone now, so calc onto the folder.
        move_item(&mut l, &apps, From::Main { page: 0, idx: 2 }, To::Onto { page: 0, idx: 0 });
        move_item(&mut l, &apps, From::Main { page: 0, idx: 1 }, To::Onto { page: 0, idx: 0 });
        assert_eq!(l.pages[0], [F(0)]);
        assert_eq!(l.folders[0].apps, [0, 1, 3, 2]);
        // Reordered inside the folder: calc to the front.
        move_item(&mut l, &apps, From::Folder { f: 0, idx: 3 }, To::InFolder { f: 0, idx: 0 });
        assert_eq!(l.folders[0].apps, [2, 0, 1, 3]);
        // All dragged out onto the page: the folder goes.
        for _ in 0..4 {
            move_item(&mut l, &apps, From::Folder { f: 0, idx: 0 }, To::Before { page: 0, idx: 1 });
        }
        assert!(l.folders.is_empty());
        assert_eq!(l.pages[0], [A(3), A(1), A(0), A(2)]);
        // Folders don't go into folders, and nothing onto itself.
        let mut l = Layout { pages: vec![vec![A(0), A(1)]], ..Default::default() };
        assert_eq!(move_item(&mut l, &apps, From::Main { page: 0, idx: 0 }, To::Onto { page: 0, idx: 0 }), None);
        assert_eq!(l.pages[0], [A(0), A(1)]);
        assert_eq!(folder_name(&apps, 2, 3), "Folder");
    }

    #[test]
    fn a_folder_before_a_new_one_goes() {
        // The last app of folder 0 makes a new folder with another app: folder 0 is removed and
        // the new one is folder 0 now.
        let apps = vec![app("a", &[]), app("b", &[])];
        let mut l = Layout { folders: vec![folder("old", &[0])], pages: vec![vec![F(0), A(1)]], ..Default::default() };
        let f = move_item(&mut l, &apps, From::Folder { f: 0, idx: 0 }, To::Onto { page: 0, idx: 1 });
        assert_eq!(f, Some(0));
        assert_eq!(l.pages[0], [F(0)]);
        assert_eq!(l.folders[0].apps, [1, 0]);
    }

    #[test]
    fn what_is_saved() {
        let apps = vec![app("org.gnome.baobab", &["X-GNOME-Utilities"]), app("htop", &["X-GNOME-Utilities"]), app("calc", &[])];
        let mut util = folder("Utilities", &[0]);
        util.categories = vec!["X-GNOME-Utilities".into()];
        let mut mine = folder("lnome-1", &[2]);
        mine.name = "My stuff".into();
        let l = Layout { folders: vec![util, mine], pages: vec![vec![F(0), A(1), F(1)]], titles: vec!["Start".into()] };
        let named = HashSet::from(["lnome-1".to_owned()]);
        let cmds = commands(&l, &apps, &named, &["gone".into()], &["Utilities".into(), "gone".into(), "empty".into()]);
        let flat: Vec<String> = cmds.iter().map(|c| c.join(" ")).collect();
        let u = folder_schema("Utilities");
        let m = folder_schema("lnome-1");
        assert!(flat.contains(&format!("gsettings set {u} apps ['org.gnome.baobab.desktop']")));
        // htop came out of Utilities: excluded, or its category would bring it back.
        assert!(flat.contains(&format!("gsettings set {u} excluded-apps ['htop.desktop']")));
        assert!(!flat.iter().any(|c| c.starts_with(&format!("gsettings set {u} name"))));
        assert!(flat.contains(&format!("gsettings set {m} name 'My stuff'")));
        assert!(flat.contains(&format!("gsettings set {m} categories @as []")));
        // An empty folder lnome doesn't show stays; the removed one goes.
        assert!(flat.contains(&"gsettings set org.gnome.desktop.app-folders folder-children ['Utilities', 'lnome-1', 'empty']".to_owned()));
        assert!(flat.contains(&"dconf reset -f /org/gnome/desktop/app-folders/folders/gone/".to_owned()));
        assert_eq!(
            flat.last().unwrap(),
            "gsettings set org.gnome.shell app-picker-layout [{'Utilities': <{'position': <0>}>, 'htop.desktop': <{'position': <1>}>, 'lnome-1': <{'position': <2>}>}]"
        );
        assert_eq!(clean("  Bob's\tgames \n"), "Bob’s games");
    }
}
