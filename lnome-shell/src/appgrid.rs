//! The app grid ("Show Apps"), laid out like GNOME's: pages of 24 with page dots, and GNOME's
//! app folders. The page order and folders come from GNOME's own settings
//! (`org.gnome.shell app-picker-layout`, `org.gnome.desktop.app-folders`), so the arrangement
//! made in GNOME carries over. Apps GNOME hasn't placed yet go at the end, alphabetically.
//!
//! Speed: icons and names are rendered ahead of time on a worker thread ([`prepare`]). While the
//! grid is open, the full screen is only drawn when the view changes (page, search, folder);
//! hovering or moving the selection repaints just the affected cells, from a copy of the
//! background kept in `base`, and the compositor gets only those rectangles as damage.
//!
//! Keys: type to search, arrows + Enter, Page Up/Down, Esc closes the folder, then the search,
//! then the grid. Mouse: click to launch / open a folder, wheel or page dots to change page,
//! click outside to close.
//!
//! Arranging (the rules in [`crate::appedit`]): drag an app or folder to move it, against the
//! screen's left or right edge for the page before or after (past the last: a new page); drop
//! an app onto another to make a folder, onto a folder to put it in; drag one out of an open
//! folder to take it out. Click a folder's name to rename it, the space above a page's icons to
//! name the page; search finds both.

use std::collections::{HashMap, HashSet};
use std::process::Command;
use std::sync::Arc;
use std::time::{Duration, Instant};

use smithay_client_toolkit::seat::keyboard::Keysym;
use smithay_client_toolkit::shell::wlr_layer::LayerSurface;
use smithay_client_toolkit::shm::slot::SlotPool;
use tiny_skia::{Color, FillRule, FilterQuality, IntRect, Pixmap, PixmapPaint, Rect, Transform};

use crate::appedit::{self, From, To};
use crate::apps::{data_dirs, exec_to_shell, AppDb};
use crate::dock::{paint, rounded_rect};
use crate::icons::IconCache;
use crate::text::{self, Line};
use crate::theme;

/// Items per page, as in GNOME (8×3, 6×4, … depending on the screen's shape).
pub const PAGE: usize = 24;
const FOLDER_COLS: usize = 4;
const FOLDER_ROWS: usize = 3;
/// Icon size the assets are rendered at (logical px); cells smaller than this scale it down.
const ICON: f32 = 96.;
const LABEL_SIZE: f32 = 13.;
const LABEL_CHARS: usize = 20;
/// How long one page takes to slide into the next.
const SLIDE_SECS: f32 = 0.28;
const SEARCH_W: f32 = 440.;
const SEARCH_H: f32 = 40.;
const SEARCH_Y: f32 = 56.;
const DOTS_FROM_BOTTOM: f32 = 46.;

const DIM: [u8; 4] = [0, 0, 0, 110];
/// While dragging, this close to the screen's left or right edge turns the page.
const EDGE: f32 = 48.;
/// The pointer moves this far with the button down before it's a drag (not a click).
const DRAG_START: f64 = 8.;

#[derive(Clone, Debug)]
pub struct App {
    pub id: String,
    pub name: String,
    pub icon: Option<String>,
    pub exec: String,
    pub categories: Vec<String>,
}

#[derive(Clone, Debug)]
pub struct Folder {
    pub id: String,
    pub name: String,
    /// Indices into `Prepared::apps`: the ones it lists in their order, then the ones its
    /// categories bring in, alphabetically.
    pub apps: Vec<usize>,
    /// Menu categories whose apps it takes in by itself (GNOME's Utilities, System).
    pub categories: Vec<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Item {
    App(usize),
    Folder(usize),
}

/// Everything the grid shows, ready to draw. Built off the main thread.
pub struct Prepared {
    pub scale: u32,
    pub apps: Vec<App>,
    pub folders: Vec<Folder>,
    pub pages: Vec<Vec<Item>>,
    /// Per page, "" for none (lnome's own: `~/.config/lnome/app-pages`).
    pub titles: Vec<String>,
    /// By app ID, `ICON` logical px. Shared with the copies made by arranging.
    icons: Arc<HashMap<String, Pixmap>>,
    /// `a:<id>:<name>` / `f:<id>:<name>`.
    labels: HashMap<String, Line>,
}

impl Prepared {
    pub fn layout(&self) -> crate::appedit::Layout {
        let mut titles = self.titles.clone();
        titles.resize(self.pages.len(), String::new());
        crate::appedit::Layout { folders: self.folders.clone(), pages: self.pages.clone(), titles }
    }

    /// The same apps arranged as `l` (names of new or renamed folders rendered here).
    pub fn with_layout(&self, l: crate::appedit::Layout) -> Prepared {
        let mut labels = self.labels.clone();
        for f in &l.folders {
            let key = format!("f:{}:{}", f.id, f.name);
            if !labels.contains_key(&key) {
                if let Some(line) = label(&f.name, self.scale) {
                    labels.insert(key, line);
                }
            }
        }
        Prepared {
            scale: self.scale,
            apps: self.apps.clone(),
            folders: l.folders,
            pages: l.pages,
            titles: l.titles,
            icons: self.icons.clone(),
            labels,
        }
    }

    fn app_label(&self, i: usize) -> Option<&Line> {
        let a = &self.apps[i];
        self.labels.get(&format!("a:{}:{}", a.id, a.name))
    }

    fn folder_label(&self, i: usize) -> Option<&Line> {
        let f = &self.folders[i];
        self.labels.get(&format!("f:{}:{}", f.id, f.name))
    }
}

fn label(name: &str, scale: u32) -> Option<Line> {
    let mut s: String = name.chars().take(LABEL_CHARS).collect();
    if name.chars().count() > LABEL_CHARS {
        s.push('…');
    }
    text::render(&s, LABEL_SIZE, theme::text(), false, scale as f32)
}

/// Loads the apps and GNOME's layout and renders every icon and name. Slow (hundreds of ms the
/// first time): run it on a worker thread. Icons and names already in `prev` are reused.
pub fn prepare(scale: u32, prev: Option<&Prepared>, cache: &mut IconCache) -> Prepared {
    let db = AppDb::load();
    let apps: Vec<App> = db
        .launchable()
        .into_iter()
        .map(|e| App {
            id: e.id.clone(),
            name: e.name.clone(),
            icon: e.icon.clone(),
            exec: exec_to_shell(e.exec.as_deref().unwrap_or_default()),
            categories: e.categories.clone(),
        })
        .collect();
    let (folders, pages) = gnome_layout(&apps, &GSettings);

    let prev = prev.filter(|p| p.scale == scale);
    let px = (ICON * scale as f32).round() as u32;
    let mut icons = HashMap::new();
    let mut labels = HashMap::new();
    for a in &apps {
        let icon = prev.and_then(|p| p.icons.get(&a.id).cloned()).or_else(|| {
            a.icon
                .as_deref()
                .and_then(|n| cache.get(n, px).cloned())
                .or_else(|| cache.get("application-x-executable", px).cloned())
        });
        if let Some(icon) = icon {
            icons.insert(a.id.clone(), icon);
        }
        let key = format!("a:{}:{}", a.id, a.name);
        if let Some(l) = prev.and_then(|p| p.labels.get(&key).cloned()).or_else(|| label(&a.name, scale)) {
            labels.insert(key, l);
        }
    }
    for f in &folders {
        let key = format!("f:{}:{}", f.id, f.name);
        if let Some(l) = prev.and_then(|p| p.labels.get(&key).cloned()).or_else(|| label(&f.name, scale)) {
            labels.insert(key, l);
        }
    }
    let mut titles = crate::appedit::load_titles();
    titles.resize(pages.len(), String::new());
    Prepared {
        scale,
        apps,
        folders,
        pages,
        titles,
        icons: Arc::new(icons),
        labels,
    }
}

// ---------------------------------------------------------------------------------------------
// GNOME's layout

pub trait Settings {
    fn get(&self, schema: &str, key: &str) -> String;
}

pub struct GSettings;

impl Settings for GSettings {
    fn get(&self, schema: &str, key: &str) -> String {
        Command::new("gsettings")
            .args(["get", schema, key])
            .output()
            .ok()
            .filter(|o| o.status.success())
            .map(|o| String::from_utf8_lossy(&o.stdout).into_owned())
            .unwrap_or_default()
    }
}

/// Every single-quoted string in a GVariant text value (`['a', 'b']`, `'name'`).
pub fn quoted(v: &str) -> Vec<String> {
    let mut out = Vec::new();
    let mut rest = v;
    while let Some(a) = rest.find('\'') {
        let r = &rest[a + 1..];
        let Some(b) = r.find('\'') else { break };
        out.push(r[..b].to_owned());
        rest = &r[b + 1..];
    }
    out
}

/// `app-picker-layout` (`aa{sv}`): per page, (item ID, position), sorted by position.
fn parse_layout(v: &str) -> Vec<Vec<(String, u32)>> {
    let mut pages = Vec::new();
    let mut depth = 0;
    let mut start = 0;
    for (i, c) in v.char_indices() {
        match c {
            '{' => {
                if depth == 0 {
                    start = i;
                }
                depth += 1;
            }
            '}' if depth > 0 => {
                depth -= 1;
                if depth == 0 {
                    pages.push(parse_page(&v[start..=i]));
                }
            }
            _ => {}
        }
    }
    pages
}

fn parse_page(page: &str) -> Vec<(String, u32)> {
    const POS: &str = "'position': <";
    let mut out = Vec::new();
    let mut rest = page;
    while let Some(a) = rest.find('\'') {
        let r = &rest[a + 1..];
        let Some(b) = r.find('\'') else { break };
        let key = &r[..b];
        rest = &r[b + 1..];
        if key == "position" {
            continue;
        }
        if let Some(p) = rest.find(POS) {
            let n: String = rest[p + POS.len()..].chars().take_while(char::is_ascii_digit).collect();
            if let Ok(n) = n.parse() {
                out.push((key.to_owned(), n));
            }
        }
    }
    out.sort_by_key(|(_, p)| *p);
    out
}

/// Name from a `.directory` file (GNOME folder names like `X-GNOME-Utilities.directory`), in
/// the user's language.
fn directory_name(file: &str) -> Option<String> {
    let locale = ["LC_ALL", "LC_MESSAGES", "LANG"]
        .iter()
        .find_map(|v| std::env::var(v).ok().filter(|s| !s.is_empty()))
        .unwrap_or_default();
    let locale = locale.split(['.', '@']).next().unwrap_or("").to_owned();
    let lang = locale.split('_').next().unwrap_or("").to_owned();
    for dir in data_dirs() {
        let Ok(text) = std::fs::read_to_string(dir.join("desktop-directories").join(file)) else {
            continue;
        };
        let mut names = HashMap::new();
        for line in text.lines() {
            if let Some((k, v)) = line.split_once('=') {
                names.entry(k.trim().to_owned()).or_insert_with(|| v.trim().to_owned());
            }
        }
        for key in [format!("Name[{locale}]"), format!("Name[{lang}]"), "Name".to_owned()] {
            if let Some(n) = names.get(&key).filter(|n| !n.is_empty()) {
                return Some(n.clone());
            }
        }
    }
    None
}

pub fn gnome_layout(apps: &[App], settings: &dyn Settings) -> (Vec<Folder>, Vec<Vec<Item>>) {
    let strip = |s: &str| s.strip_suffix(".desktop").unwrap_or(s).to_owned();
    let by_id: HashMap<&str, usize> = apps.iter().enumerate().map(|(i, a)| (a.id.as_str(), i)).collect();

    let mut folders = Vec::new();
    let mut in_folder = HashSet::new();
    for fid in quoted(&settings.get("org.gnome.desktop.app-folders", "folder-children")) {
        let schema = format!("org.gnome.desktop.app-folders.folder:/org/gnome/desktop/app-folders/folders/{fid}/");
        let get = |k: &str| settings.get(&schema, k);
        let excluded: HashSet<String> = quoted(&get("excluded-apps")).iter().map(|s| strip(s)).collect();
        let categories = quoted(&get("categories"));
        let mut members = Vec::new();
        let mut by_category = Vec::new();
        for id in quoted(&get("apps")) {
            if let Some(&i) = by_id.get(strip(&id).as_str()) {
                if !excluded.contains(&apps[i].id) && !members.contains(&i) {
                    members.push(i);
                }
            }
        }
        for (i, a) in apps.iter().enumerate() {
            if a.categories.iter().any(|c| categories.contains(c)) && !excluded.contains(&a.id) && !members.contains(&i)
            {
                by_category.push(i);
            }
        }
        by_category.sort_by_key(|&i| apps[i].name.to_lowercase());
        members.extend(by_category);
        if members.is_empty() {
            continue; // GNOME hides empty folders too
        }
        let raw = quoted(&get("name")).into_iter().next().unwrap_or_else(|| fid.clone());
        let name = if get("translate").trim() == "true" && raw.ends_with(".directory") {
            directory_name(&raw).unwrap_or_else(|| raw.trim_end_matches(".directory").to_owned())
        } else {
            raw
        };
        in_folder.extend(members.iter().copied());
        folders.push(Folder {
            id: fid,
            name,
            apps: members,
            categories,
        });
    }

    let mut placed_apps = HashSet::new();
    let mut placed_folders = HashSet::new();
    let mut pages: Vec<Vec<Item>> = Vec::new();
    for page in parse_layout(&settings.get("org.gnome.shell", "app-picker-layout")) {
        let mut items = Vec::new();
        for (key, _) in page {
            if let Some(f) = folders.iter().position(|f| f.id == key) {
                if placed_folders.insert(f) {
                    items.push(Item::Folder(f));
                }
            } else if let Some(&a) = by_id.get(strip(&key).as_str()) {
                if !in_folder.contains(&a) && placed_apps.insert(a) {
                    items.push(Item::App(a));
                }
            }
        }
        pages.extend(items.chunks(PAGE).map(<[Item]>::to_vec));
    }

    // Everything GNOME hasn't placed (new apps, or no saved layout): folders first, then apps,
    // alphabetically, filling up the last page.
    let mut rest: Vec<(u8, String, Item)> = Vec::new();
    for (i, f) in folders.iter().enumerate() {
        if !placed_folders.contains(&i) {
            rest.push((0, f.name.to_lowercase(), Item::Folder(i)));
        }
    }
    for (i, a) in apps.iter().enumerate() {
        if !placed_apps.contains(&i) && !in_folder.contains(&i) {
            rest.push((1, a.name.to_lowercase(), Item::App(i)));
        }
    }
    rest.sort_by(|a, b| (a.0, &a.1).cmp(&(b.0, &b.1)));
    for (_, _, item) in rest {
        if pages.last().is_none_or(|p| p.len() >= PAGE) {
            pages.push(Vec::new());
        }
        pages.last_mut().unwrap().push(item);
    }
    pages.retain(|p| !p.is_empty());
    (folders, pages)
}

/// Apps matching `query`: names starting with it (or with a word starting with it) first, then
/// names containing it, then matches on the desktop ID or command, then the apps of folders and
/// titled pages whose name matches ("media" finds what's in Media); alphabetical within each.
/// `groups`: (name, its apps).
fn filter(apps: &[App], groups: &[(String, Vec<usize>)], query: &str) -> Vec<usize> {
    let q = query.to_lowercase();
    let mut starts = Vec::new();
    let mut contains = Vec::new();
    let mut other = Vec::new();
    for (i, a) in apps.iter().enumerate() {
        let name = a.name.to_lowercase();
        if q.is_empty() || name.starts_with(&q) || name.split_whitespace().any(|w| w.starts_with(&q)) {
            starts.push(i);
        } else if name.contains(&q) {
            contains.push(i);
        } else if a.id.to_lowercase().contains(&q) || a.exec.to_lowercase().contains(&q) {
            other.push(i);
        }
    }
    let mut in_folder = Vec::new();
    if !q.is_empty() {
        for (name, members) in groups {
            let name = name.to_lowercase();
            if name.starts_with(&q) || name.split_whitespace().any(|w| w.starts_with(&q)) {
                in_folder.extend(members.iter().copied());
            }
        }
        in_folder.retain(|i| !starts.contains(i) && !contains.contains(i) && !other.contains(i));
        in_folder.sort_unstable();
        in_folder.dedup();
    }
    for v in [&mut starts, &mut contains, &mut other, &mut in_folder] {
        v.sort_by_key(|&i| apps[i].name.to_lowercase());
        v.dedup();
    }
    starts.extend(contains);
    starts.extend(other);
    starts.extend(in_folder);
    starts
}

// ---------------------------------------------------------------------------------------------
// The overlay

pub enum Outcome {
    Nothing,
    /// Something changed in the frame: present it.
    Redraw,
    Close,
    Launch(String),
}

/// An app or folder being dragged.
struct Drag {
    from: From,
    item: Item,
    x: f32,
    y: f32,
    /// Where it would go if dropped now.
    to: Option<To>,
    /// The frame without the dragged item on it, and where that was last drawn (buffer pixels).
    under: Option<Pixmap>,
    drawn: Option<IntRect>,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Name {
    Folder(usize),
    Page(usize),
}

/// A folder name or page title being typed.
struct Editing {
    what: Name,
    text: String,
}

/// Where in a grid the pointer is, for dropping.
#[derive(Debug, PartialEq, Eq)]
enum Slot {
    Before(usize),
    Onto(usize),
}

/// `n` items in a grid of `rows`: before which one the pointer is, or onto which (the middle of
/// a cell, when `onto` can be).
fn slot(g: &Geom, rows: usize, x: f32, y: f32, n: usize, onto: bool) -> Slot {
    let cx = (x - g.x) / g.cell_w;
    let cy = (y - g.y) / g.cell_h;
    let col = cx.floor().clamp(0., (g.cols - 1) as f32) as usize;
    let row = cy.floor().clamp(0., (rows - 1) as f32) as usize;
    let k = row * g.cols + col;
    if k >= n {
        return Slot::Before(n);
    }
    let (fx, fy) = (cx - col as f32, cy - row as f32);
    if onto && (0.22..0.78).contains(&fx) && (0.08..0.8).contains(&fy) {
        return Slot::Onto(k);
    }
    Slot::Before(if fx > 0.5 { k + 1 } else { k })
}

/// Where one grid's cells are.
#[derive(Clone, Copy)]
struct Geom {
    cols: usize,
    cell_w: f32,
    cell_h: f32,
    x: f32,
    y: f32,
}

impl Geom {
    fn cell(&self, k: usize) -> Rect {
        let (r, c) = (k / self.cols, k % self.cols);
        Rect::from_xywh(self.x + c as f32 * self.cell_w, self.y + r as f32 * self.cell_h, self.cell_w, self.cell_h)
            .unwrap()
    }
}

pub struct AppGrid {
    pub layer: LayerSurface,
    pub configured: bool,
    pub frame_pending: bool,
    /// What its frames are sent in; none before the first.
    pub pool: Option<SlotPool>,
    pub needs_present: bool,
    view: View,
}

impl std::ops::Deref for AppGrid {
    type Target = View;
    fn deref(&self) -> &View {
        &self.view
    }
}

impl std::ops::DerefMut for AppGrid {
    fn deref_mut(&mut self) -> &mut View {
        &mut self.view
    }
}

/// What the grid shows and how it reacts, apart from its surface (so tests can draw it).
pub struct View {
    pub width: u32,
    pub height: u32,
    data: Arc<Prepared>,
    query: String,
    results: Vec<usize>,
    /// Page of the main grid (or of the search results).
    page: usize,
    /// Open folder and its page.
    folder: Option<(usize, usize)>,
    /// Hovered / selected cell of the view on top (index on the current page).
    hover: Option<usize>,
    selected: usize,
    /// Show the selection (after an arrow key, or while searching).
    keyboard: bool,
    /// Interactive cells of the view on top, from the last full draw.
    cells: Vec<(Rect, Item)>,
    dots: Vec<(Rect, usize)>,
    panel: Option<Rect>,
    /// Background without cell contents; cells are restored from it.
    base: Option<Pixmap>,
    frame: Option<Pixmap>,
    damage: Vec<IntRect>,
    scroll_acc: f64,
    last_flip: Instant,
    slide: Option<Slide>,
    /// Rendered search text, placeholder and folder titles.
    texts: HashMap<String, Option<Line>>,
    /// Left button down here, until it's a click or a drag.
    press: Option<(f64, f64)>,
    drag: Option<Drag>,
    editing: Option<Editing>,
    /// The pointer is over the page title's place (shows "Name this page").
    title_hover: bool,
    /// Arranged since it opened: its data is what to keep.
    edited: bool,
    /// Folders named here (new or renamed): their names are saved.
    named: HashSet<String>,
}

impl AppGrid {
    pub fn new(layer: LayerSurface, data: Arc<Prepared>) -> Self {
        let mut grid = Self::blank(layer, data);
        // For screenshots in tests (no way to click there): `folder` opens the first folder,
        // `search:<text>` types a search, `page:<n>` turns to a page.
        if let Ok(demo) = std::env::var("LNOME_GRID_DEMO") {
            if demo == "folder" {
                let first = grid.data.pages.iter().flatten().find_map(|i| match i {
                    Item::Folder(f) => Some(*f),
                    Item::App(_) => None,
                });
                grid.folder = first.map(|f| (f, 0));
            } else if let Some(q) = demo.strip_prefix("search:") {
                grid.query = q.to_owned();
                grid.refilter();
            } else if let Some(p) = demo.strip_prefix("page:").and_then(|p| p.parse().ok()) {
                grid.page = p;
            }
        }
        grid
    }

    fn blank(layer: LayerSurface, data: Arc<Prepared>) -> Self {
        Self { layer, configured: false, frame_pending: false, pool: None, needs_present: false, view: View::new(data) }
    }
}

impl View {
    pub fn new(data: Arc<Prepared>) -> Self {
        Self {
            width: 0,
            height: 0,
            data,
            query: String::new(),
            results: Vec::new(),
            page: 0,
            folder: None,
            hover: None,
            selected: 0,
            keyboard: false,
            cells: Vec::new(),
            dots: Vec::new(),
            panel: None,
            base: None,
            frame: None,
            damage: Vec::new(),
            scroll_acc: 0.,
            last_flip: Instant::now() - Duration::from_secs(1),
            slide: None,
            texts: HashMap::new(),
            press: None,
            drag: None,
            editing: None,
            title_hover: false,
            edited: false,
            named: HashSet::new(),
        }
    }

    /// Arranged since it opened (then `data` is what to show next time).
    pub fn edited(&self) -> bool {
        self.edited
    }

    pub fn data(&self) -> Arc<Prepared> {
        self.data.clone()
    }

    /// Before it closes: a name being typed is kept, a drag dropped.
    pub fn finish(&mut self) {
        self.commit_edit();
        self.drag = None;
    }

    pub fn scale(&self) -> u32 {
        self.data.scale
    }

    /// The finished frame (premultiplied RGBA = wl_shm ABGR8888).
    pub fn frame(&self) -> Option<&Pixmap> {
        self.slide.as_ref().map(|s| &s.out).or(self.frame.as_ref())
    }

    pub fn sliding(&self) -> bool {
        self.slide.is_some()
    }

    /// The next step of the pages' slide, if one is on.
    pub fn slide_on(&mut self) {
        let (Some(slide), Some(to)) = (&mut self.slide, &self.frame) else { return };
        let secs = SLIDE_SECS * crate::motion::get().slowdown;
        let p = (slide.start.elapsed().as_secs_f32() / secs).min(1.);
        self.damage.push(slide.area);
        if p >= 1. {
            self.slide = None; // `frame` is what's there now
            return;
        }
        let gone = ((1. - (1. - p).powi(3)) * slide.area.width() as f32).round() as usize;
        slide.draw(to, gone);
    }

    /// What changed (buffer pixels) since the last call.
    pub fn take_damage(&mut self) -> Vec<IntRect> {
        std::mem::take(&mut self.damage)
    }

    fn searching(&self) -> bool {
        !self.query.is_empty()
    }

    fn main_items(&self) -> Vec<Item> {
        if self.searching() {
            self.results.iter().skip(self.page * PAGE).take(PAGE).map(|&i| Item::App(i)).collect()
        } else {
            self.data.pages.get(self.page).cloned().unwrap_or_default()
        }
    }

    fn main_pages(&self) -> usize {
        if self.searching() {
            self.results.len().div_ceil(PAGE).max(1)
        } else if self.drag.is_some() {
            self.data.pages.len() + 1 // an empty one at the end, to start a new page
        } else {
            self.data.pages.len().max(1)
        }
    }

    fn page_title_rect(&self) -> Rect {
        Rect::from_xywh(((self.width as f32 - 360.) / 2.).round(), SEARCH_Y + SEARCH_H + 8., 360., 30.).unwrap()
    }

    fn folder_title_rect(panel: Rect) -> Rect {
        Rect::from_xywh(panel.left() + 40., panel.top() + 12., panel.width() - 80., 40.).unwrap()
    }

    fn folder_items(&self, f: usize, page: usize) -> Vec<Item> {
        let per = FOLDER_COLS * FOLDER_ROWS;
        self.data.folders[f].apps.iter().skip(page * per).take(per).map(|&i| Item::App(i)).collect()
    }

    fn folder_pages(&self, f: usize) -> usize {
        self.data.folders[f].apps.len().div_ceil(FOLDER_COLS * FOLDER_ROWS).max(1)
    }

    fn main_geom(&self) -> Geom {
        let (w, h) = (self.width as f32, self.height as f32);
        let top = SEARCH_Y + SEARCH_H + 42.; // below the page's title
        let bottom = h - DOTS_FROM_BOTTOM - 22.;
        let (aw, ah) = ((w - 80.).max(100.), (bottom - top).max(100.));
        // GNOME's grid shapes for 24 items; take the one closest to the screen's shape.
        let shape = |(c, r): (usize, usize)| ((c as f32 / r as f32) / (aw / ah)).ln().abs();
        let (cols, rows) = [(8, 3), (6, 4), (4, 6), (3, 8)]
            .into_iter()
            .min_by(|a, b| shape(*a).total_cmp(&shape(*b)))
            .unwrap();
        let cell_w = (aw / cols as f32).min(180.).floor();
        let cell_h = (ah / rows as f32).min(170.).floor();
        Geom {
            cols,
            cell_w,
            cell_h,
            x: ((w - cols as f32 * cell_w) / 2.).round(),
            y: (top + (ah - rows as f32 * cell_h) / 2.).round(),
        }
    }

    /// The folder panel and its grid.
    fn folder_geom(&self) -> (Rect, Geom) {
        let m = self.main_geom();
        let (w, h) = (self.width as f32, self.height as f32);
        let cell_w = m.cell_w.min((w - 120.) / FOLDER_COLS as f32).floor();
        let cell_h = m.cell_h.min((h - 220.) / FOLDER_ROWS as f32).floor();
        let (gw, gh) = (cell_w * FOLDER_COLS as f32, cell_h * FOLDER_ROWS as f32);
        let (pw, ph) = (gw + 48., gh + 64. + 40.);
        let px = ((w - pw) / 2.).round();
        let py = ((h - ph) / 2.).round().max(20.);
        let panel = Rect::from_xywh(px, py, pw, ph).unwrap();
        let g = Geom {
            cols: FOLDER_COLS,
            cell_w,
            cell_h,
            x: px + 24.,
            y: py + 64.,
        };
        (panel, g)
    }

    // ---- input ----

    pub fn key(&mut self, keysym: Keysym, utf8: Option<&str>) -> Outcome {
        if let Some(e) = &mut self.editing {
            match keysym {
                Keysym::Return | Keysym::KP_Enter => {
                    self.commit_edit();
                    return self.full();
                }
                Keysym::Escape => {
                    self.editing = None;
                    return self.full();
                }
                Keysym::BackSpace => {
                    e.text.pop();
                    return self.full();
                }
                _ => {}
            }
            let Some(t) = utf8.filter(|t| !t.is_empty() && t.chars().all(|c| !c.is_control())) else {
                return Outcome::Nothing;
            };
            if e.text.chars().count() < 40 {
                e.text.push_str(t);
            }
            return self.full();
        }
        if keysym == Keysym::Escape && self.drag.take().is_some() {
            self.press = None;
            return self.full();
        }
        let n = self.cells.len();
        let cols = match self.folder {
            Some(_) => FOLDER_COLS,
            None => self.main_geom().cols,
        };
        match keysym {
            Keysym::Escape => {
                if self.folder.take().is_some() {
                    self.hover = None;
                    return self.full();
                }
                if self.searching() {
                    self.query.clear();
                    self.page = 0;
                    self.selected = 0;
                    return self.full();
                }
                return Outcome::Close;
            }
            Keysym::Return | Keysym::KP_Enter => {
                let i = if self.searching() || self.keyboard { self.selected } else { 0 };
                return match self.cells.get(i) {
                    Some(&(_, item)) => self.activate(item),
                    None => Outcome::Nothing,
                };
            }
            Keysym::BackSpace => {
                if self.query.pop().is_none() {
                    return Outcome::Nothing;
                }
                self.refilter();
                return self.full();
            }
            Keysym::Page_Down => return self.flip(1),
            Keysym::Page_Up => return self.flip(-1),
            Keysym::Right | Keysym::Left | Keysym::Down | Keysym::Up => {
                if !self.keyboard {
                    self.keyboard = true;
                    return self.repaint(&[self.selected]);
                }
                let step = match keysym {
                    Keysym::Right => 1,
                    Keysym::Left => -1,
                    Keysym::Down => cols as isize,
                    _ => -(cols as isize),
                };
                let next = self.selected as isize + step;
                // Off the end of the page: turn the page.
                if next >= n as isize && keysym == Keysym::Right {
                    return self.flip(1);
                }
                if next < 0 && keysym == Keysym::Left {
                    let out = self.flip(-1);
                    if let Outcome::Redraw = out {
                        let old = self.selected;
                        self.selected = self.cells.len().saturating_sub(1);
                        self.repaint(&[old, self.selected]);
                    }
                    return out;
                }
                if next < 0 || next >= n as isize {
                    return Outcome::Nothing;
                }
                let old = self.selected;
                self.selected = next as usize;
                return self.repaint(&[old, self.selected]);
            }
            _ => {}
        }
        let Some(t) = utf8.filter(|t| !t.is_empty() && t.chars().all(|c| !c.is_control())) else {
            return Outcome::Nothing;
        };
        self.query.push_str(t);
        self.folder = None;
        self.refilter();
        self.full()
    }

    /// Folders and titled pages, with their apps, for search.
    fn groups(&self) -> Vec<(String, Vec<usize>)> {
        let d = &*self.data;
        let mut out: Vec<(String, Vec<usize>)> = d.folders.iter().map(|f| (f.name.clone(), f.apps.clone())).collect();
        for (page, title) in d.pages.iter().zip(&d.titles) {
            if title.is_empty() {
                continue;
            }
            let mut members = Vec::new();
            for item in page {
                match *item {
                    Item::App(a) => members.push(a),
                    Item::Folder(f) => members.extend(&d.folders[f].apps),
                }
            }
            out.push((title.clone(), members));
        }
        out
    }

    fn refilter(&mut self) {
        self.results = filter(&self.data.apps, &self.groups(), &self.query);
        self.page = 0;
        self.selected = 0;
        self.hover = None;
    }

    fn activate(&mut self, item: Item) -> Outcome {
        match item {
            Item::App(i) => Outcome::Launch(self.data.apps[i].exec.clone()),
            Item::Folder(f) => {
                self.folder = Some((f, 0));
                self.selected = 0;
                self.hover = None;
                self.full()
            }
        }
    }

    pub fn press(&mut self, x: f64, y: f64) -> Outcome {
        self.press = Some((x, y));
        Outcome::Nothing
    }

    /// The left button let go: a click where it went down, or the end of a drag.
    pub fn release(&mut self, _x: f64, _y: f64) -> Outcome {
        let press = self.press.take();
        if self.drag.is_some() {
            return self.drop_drag();
        }
        match press {
            Some((x, y)) => self.click(x, y),
            None => Outcome::Nothing,
        }
    }

    pub fn pointer_motion(&mut self, x: f64, y: f64) -> Outcome {
        if self.drag.is_some() {
            return self.drag_to(x as f32, y as f32);
        }
        if let Some((px, py)) = self.press {
            if (x - px).hypot(y - py) > DRAG_START && !self.searching() {
                if let Some(k) = self.hit(px, py) {
                    self.press = None;
                    return self.start_drag(k, x as f32, y as f32);
                }
            }
        }
        let on_title = self.folder.is_none()
            && !self.searching()
            && self.page < self.data.pages.len()
            && inside(&self.page_title_rect(), x as f32, y as f32);
        let hover = self.hit(x, y);
        if on_title != self.title_hover {
            self.title_hover = on_title;
            self.hover = hover;
            return self.full();
        }
        if hover == self.hover {
            return Outcome::Nothing;
        }
        let old = std::mem::replace(&mut self.hover, hover);
        let changed: Vec<usize> = [old, hover].into_iter().flatten().collect();
        self.repaint(&changed)
    }

    pub fn click(&mut self, x: f64, y: f64) -> Outcome {
        let (fx, fy) = (x as f32, y as f32);
        if let Some(e) = &self.editing {
            // On the name being typed: carry on. Anywhere else: it's done.
            let field = match (e.what, self.panel) {
                (Name::Folder(_), Some(p)) => Some(Self::folder_title_rect(p)),
                (Name::Page(_), _) => Some(self.page_title_rect()),
                _ => None,
            };
            if field.is_some_and(|r| inside(&r, fx, fy)) {
                return Outcome::Nothing;
            }
            self.commit_edit();
            return self.full();
        }
        match (self.folder, self.panel) {
            (Some((f, _)), Some(p)) if inside(&Self::folder_title_rect(p), fx, fy) => {
                return self.start_edit(Name::Folder(f));
            }
            (None, _) if !self.searching() && self.page < self.data.pages.len() && inside(&self.page_title_rect(), fx, fy) => {
                return self.start_edit(Name::Page(self.page));
            }
            _ => {}
        }
        if let Some(i) = self.hit(x, y) {
            let item = self.cells[i].1;
            return self.activate(item);
        }
        if let Some(&(_, page)) = self.dots.iter().find(|(r, _)| inside(r, fx, fy)) {
            return self.set_page(page);
        }
        match (self.folder, self.panel) {
            (Some(_), Some(p)) if inside(&p, fx, fy) => Outcome::Nothing,
            (Some(_), _) => {
                self.folder = None;
                self.hover = None;
                self.full()
            }
            _ => Outcome::Close,
        }
    }

    /// Wheel or touchpad scrolling: one page per notch, or per swipe.
    pub fn scroll(&mut self, delta: f64, discrete: bool) -> Outcome {
        if discrete {
            return self.flip(if delta > 0. { 1 } else { -1 });
        }
        if self.last_flip.elapsed() < Duration::from_millis(350) {
            self.scroll_acc = 0.;
            return Outcome::Nothing; // the rest of the same swipe
        }
        self.scroll_acc += delta;
        if self.scroll_acc.abs() < 40. {
            return Outcome::Nothing;
        }
        let dir = if self.scroll_acc > 0. { 1 } else { -1 };
        self.scroll_acc = 0.;
        self.flip(dir)
    }

    fn flip(&mut self, dir: isize) -> Outcome {
        let (page, pages) = match self.folder {
            Some((f, p)) => (p, self.folder_pages(f)),
            None => (self.page, self.main_pages()),
        };
        let next = page as isize + dir;
        if next < 0 || next >= pages as isize {
            return Outcome::Nothing;
        }
        self.last_flip = Instant::now();
        self.set_page(next as usize)
    }

    fn set_page(&mut self, page: usize) -> Outcome {
        // What's on screen now, also in the middle of a slide.
        let from = (crate::motion::get().pages && self.drag.is_none()).then(|| self.frame().cloned()).flatten();
        let forward = page > self.folder.map_or(self.page, |(_, p)| p);
        match &mut self.folder {
            Some((_, p)) => *p = page,
            None => self.page = page,
        }
        self.selected = 0;
        self.hover = None;
        let out = self.full();
        if let (Some(from), Some(to), Some(area)) = (from, &self.frame, self.page_area()) {
            if from.width() == to.width() && from.height() == to.height() {
                let mut slide = Slide { from, out: to.clone(), area, forward, start: Instant::now() };
                slide.draw(to, 0);
                self.slide = Some(slide);
            }
        }
        out
    }

    /// Where the icons of a page are (buffer pixels): what slides.
    fn page_area(&self) -> Option<IntRect> {
        let s = self.scale() as f32;
        let (x, y, w, b) = match self.panel {
            Some(p) if self.folder.is_some() => (p.left() + 1., p.top() + 56., p.width() - 2., p.bottom() - 42.),
            _ => (0., SEARCH_Y + SEARCH_H + 6., self.width as f32, self.height as f32 - DOTS_FROM_BOTTOM - 16.),
        };
        let r = IntRect::from_xywh((x * s) as i32, (y * s) as i32, (w * s) as u32, ((b - y).max(0.) * s) as u32)?;
        let whole = IntRect::from_xywh(0, 0, self.frame.as_ref()?.width(), self.frame.as_ref()?.height())?;
        whole.contains(&r).then_some(r)
    }

    /// The app under the pointer, for its right-click menu: its desktop id, exec line and cell.
    pub fn app_at(&self, x: f64, y: f64) -> Option<(String, String, Rect)> {
        let (r, item) = self.cells[self.hit(x, y)?];
        let Item::App(i) = item else { return None };
        let app = &self.data.apps[i];
        Some((app.id.clone(), app.exec.clone(), r))
    }

    // ---- arranging ----

    fn start_drag(&mut self, k: usize, x: f32, y: f32) -> Outcome {
        self.commit_edit();
        let Some(&(_, item)) = self.cells.get(k) else { return Outcome::Nothing };
        let from = match self.folder {
            Some((f, fpage)) => From::Folder { f, idx: fpage * FOLDER_COLS * FOLDER_ROWS + k },
            None => From::Main { page: self.page, idx: k },
        };
        self.hover = None;
        self.drag = Some(Drag { from, item, x, y, to: None, under: None, drawn: None });
        // Where the pointer is already counts (it may be out of the folder by now).
        let to = self.target(x, y);
        if let Some(d) = &mut self.drag {
            d.to = to;
        }
        match self.drag_to(x, y) {
            Outcome::Nothing => self.full(),
            out => {
                self.full();
                out
            }
        }
    }

    fn drag_to(&mut self, x: f32, y: f32) -> Outcome {
        let Some(drag) = &mut self.drag else { return Outcome::Nothing };
        drag.x = x;
        drag.y = y;
        let from_folder = matches!(drag.from, From::Folder { .. });
        // Out of the open folder: back on the main grid, still in hand.
        if let (Some(_), Some(p)) = (self.folder, self.panel) {
            if from_folder && !inside(&p, x, y) {
                self.folder = None;
                self.drag.as_mut().unwrap().to = self.target(x, y);
                return self.full();
            }
        }
        // Against the left or right edge: the page before or after.
        if self.folder.is_none() && (x < EDGE || x > self.width as f32 - EDGE) {
            if self.last_flip.elapsed() > Duration::from_millis(700) {
                self.drag.as_mut().unwrap().to = None;
                if let Outcome::Redraw = self.flip(if x < EDGE { -1 } else { 1 }) {
                    return Outcome::Redraw;
                }
            }
        }
        let to = self.target(x, y);
        let drag = self.drag.as_mut().unwrap();
        if to != drag.to {
            drag.to = to;
            return self.full();
        }
        self.move_float()
    }

    /// Where the dragged item would go if dropped at (x, y).
    fn target(&self, x: f32, y: f32) -> Option<To> {
        let drag = self.drag.as_ref()?;
        if let Some((f, fpage)) = self.folder {
            let (_, g) = self.folder_geom();
            let n = self.folder_items(f, fpage).len();
            let (Slot::Before(k) | Slot::Onto(k)) = slot(&g, FOLDER_ROWS, x, y, n, false);
            return Some(To::InFolder { f, idx: fpage * FOLDER_COLS * FOLDER_ROWS + k });
        }
        if y < SEARCH_Y + SEARCH_H {
            return None; // up at the search field: nowhere
        }
        let g = self.main_geom();
        let n = self.main_items().len();
        let own = match drag.from {
            From::Main { page, idx } if page == self.page => Some(idx),
            _ => None,
        };
        Some(match slot(&g, PAGE / g.cols, x, y, n, matches!(drag.item, Item::App(_))) {
            Slot::Onto(k) if Some(k) != own => To::Onto { page: self.page, idx: k },
            Slot::Onto(k) | Slot::Before(k) => To::Before { page: self.page, idx: k },
        })
    }

    fn drop_drag(&mut self) -> Outcome {
        let Some(drag) = self.drag.take() else { return Outcome::Nothing };
        if let Some(to) = drag.to {
            let mut l = self.data.layout();
            let before: Vec<(String, Vec<usize>)> = l.folders.iter().map(|f| (f.id.clone(), f.apps.clone())).collect();
            let pages = l.pages.clone();
            let made = appedit::move_item(&mut l, &self.data.apps, drag.from, to);
            let after: Vec<(String, Vec<usize>)> = l.folders.iter().map(|f| (f.id.clone(), f.apps.clone())).collect();
            if before != after || pages != l.pages {
                let removed = before.iter().filter(|(id, _)| l.folders.iter().all(|f| &f.id != id)).map(|(id, _)| id.clone()).collect();
                if let Some(f) = made {
                    self.named.insert(l.folders[f].id.clone());
                }
                self.apply(l, removed);
                // A new folder opens, its name ready to be typed over.
                if let Some(f) = made {
                    self.folder = Some((f, 0));
                    self.editing = Some(Editing { what: Name::Folder(f), text: self.data.folders[f].name.clone() });
                }
            }
        }
        if let Some((f, _)) = self.folder {
            if f >= self.data.folders.len() {
                self.folder = None;
            }
        }
        self.page = self.page.min(self.main_pages() - 1);
        self.hover = None;
        self.full()
    }

    fn start_edit(&mut self, what: Name) -> Outcome {
        let text = match what {
            Name::Folder(f) => self.data.folders[f].name.clone(),
            Name::Page(p) => self.data.titles.get(p).cloned().unwrap_or_default(),
        };
        self.editing = Some(Editing { what, text });
        self.full()
    }

    fn commit_edit(&mut self) {
        let Some(e) = self.editing.take() else { return };
        let text = appedit::clean(&e.text);
        let mut l = self.data.layout();
        match e.what {
            Name::Folder(f) => {
                if text.is_empty() || f >= l.folders.len() || l.folders[f].name == text {
                    return; // a folder keeps a name
                }
                l.folders[f].name = text;
                self.named.insert(l.folders[f].id.clone());
            }
            Name::Page(p) => {
                if p >= l.titles.len() || l.titles[p] == text {
                    return;
                }
                l.titles[p] = text;
            }
        }
        self.apply(l, Vec::new());
    }

    /// Shows the new arrangement and saves it.
    fn apply(&mut self, l: appedit::Layout, removed: Vec<String>) {
        appedit::save(l.clone(), self.data.apps.clone(), self.named.clone(), removed, GSettings);
        self.data = Arc::new(self.data.with_layout(l));
        self.edited = true;
    }

    /// A rectangle in buffer pixels, inside the frame.
    fn px_rect(&self, r: Rect) -> Option<IntRect> {
        let s = self.scale() as f32;
        let (w, h) = ((self.width * self.scale()) as i32, (self.height * self.scale()) as i32);
        IntRect::from_ltrb(
            ((r.left() * s).floor() as i32).clamp(0, w),
            ((r.top() * s).floor() as i32).clamp(0, h),
            ((r.right() * s).ceil() as i32).clamp(0, w),
            ((r.bottom() * s).ceil() as i32).clamp(0, h),
        )
    }

    /// The dragged item under the pointer.
    fn draw_float(&mut self, frame: &mut Pixmap) {
        let Some(d) = &self.drag else { return };
        let (cw, ch) = match self.folder {
            Some(_) => {
                let (_, g) = self.folder_geom();
                (g.cell_w, g.cell_h)
            }
            None => {
                let g = self.main_geom();
                (g.cell_w, g.cell_h)
            }
        };
        let Some(r) = Rect::from_xywh(d.x - cw / 2., d.y - ch / 2., cw, ch) else { return };
        let item = d.item;
        // Drawn on its own, then see-through: what's under it (the gap, the app it would make a
        // folder with) still shows.
        let s = self.scale() as f32;
        let (pw, ph) = ((cw * s).ceil() as u32, (ch * s).ceil() as u32);
        if let Some(mut own) = Pixmap::new(pw.max(1), ph.max(1)) {
            self.draw_item(&mut own, Rect::from_xywh(0., 0., cw, ch).unwrap(), item, false);
            let paint = PixmapPaint { opacity: 0.8, ..PixmapPaint::default() };
            frame.draw_pixmap((r.left() * s).round() as i32, (r.top() * s).round() as i32, own.as_ref(), &paint, Transform::identity(), None);
        }
        let px = self.px_rect(r);
        if let Some(px) = px {
            self.damage.push(px);
        }
        self.drag.as_mut().unwrap().drawn = px;
    }

    /// Moves the dragged item: what was under it back, then it in its new place.
    fn move_float(&mut self) -> Outcome {
        let Some(mut frame) = self.frame.take() else { return Outcome::Nothing };
        if let Some(Drag { under: Some(under), drawn: Some(r), .. }) = &self.drag {
            copy_rect(under, &mut frame, *r);
            self.damage.push(*r);
        }
        self.draw_float(&mut frame);
        self.frame = Some(frame);
        Outcome::Redraw
    }

    /// A page title or folder name, centred in `r`; while it's typed, in a field with a caret.
    fn draw_title(&mut self, pm: &mut Pixmap, r: Rect, edit: Option<String>, title: &str, hint: Option<&str>, size: f32) {
        let s = self.scale() as f32;
        let t = Transform::from_scale(s, s);
        if edit.is_some() {
            pm.fill_path(&rounded_rect(r, r.height() / 2.), &paint(theme::tint(30)), FillRule::Winding, t, None);
        }
        let (text_, color) = match (&edit, hint) {
            (Some(e), _) => (e.clone(), theme::text()),
            (None, _) if !title.is_empty() => (title.to_owned(), theme::text()),
            (None, Some(h)) => (h.to_owned(), theme::text_dim()),
            (None, None) => return,
        };
        let line = if text_.is_empty() { None } else { self.text(&text_, size, color, true) };
        let (lw, lh) = line.as_ref().map_or((0., size * 1.3), |l| (l.width, l.height));
        let lx = (r.left() + (r.width() - lw) / 2.).round();
        if let Some(l) = &line {
            blit(pm, &l.pixmap, lx, r.top() + (r.height() - lh) / 2., s);
        }
        if edit.is_some() {
            if let Some(caret) = Rect::from_xywh(lx + lw + 2., r.top() + 8., 1.5, r.height() - 16.) {
                pm.fill_rect(caret, &paint(theme::tint(220)), t, None);
            }
        }
    }

    fn hit(&self, x: f64, y: f64) -> Option<usize> {
        self.cells.iter().position(|(r, _)| inside(r, x as f32, y as f32))
    }

    // ---- drawing ----

    /// Redraws everything (on open, and when the view changes).
    pub fn full(&mut self) -> Outcome {
        self.slide = None;
        let t0 = Instant::now();
        if self.width == 0 || self.height == 0 {
            return Outcome::Nothing;
        }
        let s = self.scale() as f32;
        let (w, h) = (self.width as f32, self.height as f32);
        let (pw, ph) = (self.width * self.scale(), self.height * self.scale());
        if self.base.as_ref().is_none_or(|b| b.width() != pw || b.height() != ph) {
            self.base = Pixmap::new(pw, ph);
            self.frame = Pixmap::new(pw, ph);
        }
        let (Some(mut base), Some(mut frame)) = (self.base.take(), self.frame.take()) else {
            return Outcome::Nothing;
        };
        let t = Transform::from_scale(s, s);
        base.fill(theme::backdrop(215));

        // Search field.
        let sx = ((w - SEARCH_W) / 2.).round();
        if let Some(field) = Rect::from_xywh(sx, SEARCH_Y, SEARCH_W, SEARCH_H) {
            let p = paint(theme::tint(30));
            base.fill_path(&rounded_rect(field, SEARCH_H / 2.), &p, FillRule::Winding, t, None);
        }
        let (text_, color) = if self.searching() {
            (self.query.clone(), theme::text())
        } else {
            ("Type to search apps".to_owned(), theme::text_dim())
        };
        if let Some(line) = self.text(&text_, 15., color, false) {
            let tx = sx + 20.;
            blit(&mut base, &line.pixmap, tx, SEARCH_Y + (SEARCH_H - line.height) / 2., s);
            let cx = if self.searching() { tx + line.width + 2. } else { tx };
            if let Some(caret) = Rect::from_xywh(cx, SEARCH_Y + 10., 1.5, SEARCH_H - 20.) {
                base.fill_rect(caret, &paint(theme::tint(220)), t, None);
            }
        }

        // The page's title (it slides with the page).
        if !self.searching() {
            let edit = match &self.editing {
                Some(Editing { what: Name::Page(p), text }) if *p == self.page => Some(text.clone()),
                _ => None,
            };
            let title = self.data.titles.get(self.page).cloned().unwrap_or_default();
            let hint = (self.page < self.data.pages.len() && (self.title_hover || self.drag.is_some()))
                .then_some("Name this page");
            let r = self.page_title_rect();
            self.draw_title(&mut base, r, edit, &title, hint, 16.);
        }

        let main = self.main_geom();
        let main_items = self.main_items();
        if self.searching() && self.results.is_empty() {
            if let Some(l) = self.text("No apps found", 15., theme::text_dim(), false) {
                blit(&mut base, &l.pixmap, (w - l.width) / 2., main.y + 20., s);
            }
        }
        let main_dots = dots(&mut base, self.main_pages(), self.page, w / 2., h - DOTS_FROM_BOTTOM, s);

        self.cells.clear();
        self.panel = None;
        match self.folder {
            None => {
                self.dots = main_dots;
                self.cells = main_items.iter().enumerate().map(|(k, item)| (main.cell(k), *item)).collect();
            }
            Some((f, fpage)) => {
                // The main grid stays visible, dimmed, behind the folder.
                for (k, item) in main_items.iter().enumerate() {
                    self.draw_item(&mut base, main.cell(k), *item, false);
                }
                base.fill_rect(Rect::from_xywh(0., 0., w, h).unwrap(), &paint(rgba(DIM)), t, None);
                let (panel, g) = self.folder_geom();
                base.fill_path(&rounded_rect(panel, 28.), &paint(theme::raised(0.03, 250)), FillRule::Winding, t, None);
                let edit = match &self.editing {
                    Some(Editing { what: Name::Folder(g), text }) if *g == f => Some(text.clone()),
                    _ => None,
                };
                let name = self.data.folders[f].name.clone();
                self.draw_title(&mut base, Self::folder_title_rect(panel), edit, &name, None, 18.);
                let (cx, cy) = (panel.left() + panel.width() / 2., panel.bottom() - 24.);
                self.dots = dots(&mut base, self.folder_pages(f), fpage, cx, cy, s);
                self.panel = Some(panel);
                self.cells =
                    self.folder_items(f, fpage).into_iter().enumerate().map(|(k, item)| (g.cell(k), item)).collect();
            }
        }
        frame.data_mut().copy_from_slice(base.data());
        // While dragging: its own place is empty, and where it would go shows.
        let per = FOLDER_COLS * FOLDER_ROWS;
        let (hidden, to) = match &self.drag {
            Some(d) => (
                match (d.from, self.folder) {
                    (From::Main { page, idx }, None) if page == self.page => Some(idx),
                    (From::Folder { f, idx }, Some((g, fp))) if f == g && idx / per == fp => Some(idx % per),
                    _ => None,
                },
                d.to,
            ),
            None => (None, None),
        };
        let onto = match (to, self.folder) {
            (Some(To::Onto { page, idx }), None) if page == self.page => Some(idx),
            _ => None,
        };
        for k in 0..self.cells.len() {
            let (rect, item) = self.cells[k];
            if hidden == Some(k) {
                continue;
            }
            if onto == Some(k) {
                if let Some(r) = Rect::from_xywh(rect.left() + 2., rect.top(), rect.width() - 4., rect.height()) {
                    frame.fill_path(&rounded_rect(r, 22.), &paint(theme::tint(70)), FillRule::Winding, t, None);
                }
            }
            self.draw_item(&mut frame, rect, item, self.lit(k) || onto == Some(k));
        }
        // A bar in the gap it would go into.
        let gap = match (to, self.folder) {
            (Some(To::Before { page, idx }), None) if page == self.page => Some((main, idx, PAGE)),
            (Some(To::InFolder { f, idx }), Some((g, fp))) if f == g && idx / per == fp => {
                Some((self.folder_geom().1, idx % per, per))
            }
            _ => None,
        };
        if let Some((g, idx, cells)) = gap {
            let x = if idx >= cells { g.cell(cells - 1).right() } else { g.cell(idx).left() };
            let c = g.cell(idx.min(cells - 1));
            if let Some(bar) = Rect::from_xywh(x - 2., c.top() + 14., 4., (c.height() - 40.).max(20.)) {
                frame.fill_path(&rounded_rect(bar, 2.), &paint(theme::tint(220)), FillRule::Winding, t, None);
            }
        }
        if let Some(d) = &mut self.drag {
            d.under = Some(frame.clone());
        }
        self.draw_float(&mut frame);
        self.base = Some(base);
        self.frame = Some(frame);
        self.damage.clear();
        self.damage.push(IntRect::from_xywh(0, 0, pw, ph).unwrap());
        tracing::debug!("app grid: full draw {:?}", t0.elapsed());
        Outcome::Redraw
    }

    /// `text::render`, remembered for this grid (the field and titles are redrawn often).
    fn text(&mut self, text: &str, size: f32, rgba: [u8; 4], bold: bool) -> Option<Line> {
        let scale = self.data.scale as f32;
        let key = format!("{text}|{size}|{bold}|{rgba:?}");
        if self.texts.len() > 64 {
            self.texts.clear(); // a long search session
        }
        self.texts.entry(key).or_insert_with(|| text::render(text, size, rgba, bold, scale)).clone()
    }

    fn lit(&self, k: usize) -> bool {
        self.hover == Some(k) || ((self.keyboard || self.searching()) && self.selected == k)
    }

    /// Repaints some cells of the view on top (hover / selection changes).
    fn repaint(&mut self, cells: &[usize]) -> Outcome {
        let (Some(base), Some(mut frame)) = (self.base.as_ref(), self.frame.take()) else {
            return Outcome::Nothing;
        };
        let s = self.data.scale as f32;
        let mut any = false;
        for &k in cells {
            let Some(&(r, item)) = self.cells.get(k) else { continue };
            let Some(ir) = IntRect::from_xywh(
                (r.left() * s).floor() as i32,
                (r.top() * s).floor() as i32,
                (r.width() * s).ceil() as u32,
                (r.height() * s).ceil() as u32,
            ) else {
                continue;
            };
            copy_rect(base, &mut frame, ir);
            self.draw_item(&mut frame, r, item, self.lit(k));
            self.damage.push(ir);
            any = true;
        }
        self.frame = Some(frame);
        if any {
            Outcome::Redraw
        } else {
            Outcome::Nothing
        }
    }

    fn draw_item(&self, pm: &mut Pixmap, cell: Rect, item: Item, lit: bool) {
        let s = self.data.scale as f32;
        let t = Transform::from_scale(s, s);
        if lit {
            if let Some(r) = Rect::from_xywh(cell.left() + 6., cell.top() + 4., cell.width() - 12., cell.height() - 8.) {
                let p = paint(theme::tint(40));
                pm.fill_path(&rounded_rect(r, 18.), &p, FillRule::Winding, t, None);
            }
        }
        let size = ICON.min(cell.height() - 48.).min(cell.width() - 28.).max(24.);
        let ix = cell.left() + (cell.width() - size) / 2.;
        let iy = cell.top() + ((cell.height() - size - 26.) / 2.).max(6.);
        let d = &*self.data;
        match item {
            Item::App(i) => {
                if let Some(icon) = d.icons.get(&d.apps[i].id) {
                    draw_icon(pm, icon, ix, iy, size, s);
                }
            }
            Item::Folder(f) => {
                let tile = Rect::from_xywh(ix, iy, size, size).unwrap();
                let p = paint(theme::tint(34));
                pm.fill_path(&rounded_rect(tile, size * 0.22), &p, FillRule::Winding, t, None);
                // 3×3 preview of the folder's apps, like GNOME's.
                let pad = size * 0.12;
                let mini = (size - 2. * pad) / 3.;
                for (n, &a) in d.folders[f].apps.iter().take(9).enumerate() {
                    if let Some(icon) = d.icons.get(&d.apps[a].id) {
                        let (r, c) = ((n / 3) as f32, (n % 3) as f32);
                        let (x, y) = (ix + pad + c * mini + mini * 0.08, iy + pad + r * mini + mini * 0.08);
                        draw_icon(pm, icon, x, y, mini * 0.84, s);
                    }
                }
            }
        }
        let line = match item {
            Item::App(i) => d.app_label(i),
            Item::Folder(f) => d.folder_label(f),
        };
        if let Some(l) = line {
            let lx = cell.left() + ((cell.width() - l.width) / 2.).max(4.);
            let y = iy + size + 10.;
            // Clip to the cell: a long name must not spill into the next one.
            let max_w = ((cell.width() - 8.) * s) as u32;
            if l.pixmap.width() <= max_w {
                blit(pm, &l.pixmap, lx, y, s);
            } else if let Some(clip) = IntRect::from_xywh(0, 0, max_w, l.pixmap.height()).and_then(|r| l.pixmap.clone_rect(r))
            {
                blit(pm, &clip, lx, y, s);
            }
        }
    }
}

/// One page moving out of `area` and the next one in, side by side.
pub struct Slide {
    from: Pixmap,
    /// The new page with `area` as it is now.
    out: Pixmap,
    area: IntRect,
    forward: bool,
    start: Instant,
}

impl Slide {
    /// `gone`: how many pixels of the old page have left.
    fn draw(&mut self, to: &Pixmap, gone: usize) {
        let stride = to.width() as usize * 4;
        let (x, w) = (self.area.x() as usize * 4, self.area.width() as usize * 4);
        let gone = (gone * 4).min(w);
        let (old, new, out) = (self.from.data(), to.data(), self.out.data_mut());
        for y in self.area.y() as usize..(self.area.y() as usize + self.area.height() as usize) {
            let row = y * stride + x;
            let (old, new, out) = (&old[row..row + w], &new[row..row + w], &mut out[row..row + w]);
            if self.forward {
                out[..w - gone].copy_from_slice(&old[gone..]);
                out[w - gone..].copy_from_slice(&new[..gone]);
            } else {
                out[gone..].copy_from_slice(&old[..w - gone]);
                out[..gone].copy_from_slice(&new[w - gone..]);
            }
        }
    }
}

fn inside(r: &Rect, x: f32, y: f32) -> bool {
    x >= r.left() && x < r.right() && y >= r.top() && y < r.bottom()
}

fn rgba(c: [u8; 4]) -> Color {
    Color::from_rgba8(c[0], c[1], c[2], c[3])
}

/// Page dots centred on (cx, cy); returns their click targets.
fn dots(pm: &mut Pixmap, pages: usize, current: usize, cx: f32, cy: f32, s: f32) -> Vec<(Rect, usize)> {
    if pages <= 1 {
        return Vec::new();
    }
    let t = Transform::from_scale(s, s);
    let gap = 22.;
    let x0 = cx - gap * (pages - 1) as f32 / 2.;
    let mut out = Vec::new();
    for p in 0..pages {
        let x = x0 + gap * p as f32;
        let (r, a) = if p == current { (4.5, 235) } else { (3.5, 110) };
        if let Some(c) = tiny_skia::PathBuilder::from_circle(x, cy, r) {
            pm.fill_path(&c, &paint(theme::tint(a)), FillRule::Winding, t, None);
        }
        out.push((Rect::from_xywh(x - gap / 2., cy - 14., gap, 28.).unwrap(), p));
    }
    out
}

fn draw_icon(pm: &mut Pixmap, icon: &Pixmap, x: f32, y: f32, size: f32, s: f32) {
    let k = size * s / icon.width() as f32;
    if (k - 1.).abs() < 0.01 {
        blit(pm, icon, x, y, s);
        return;
    }
    let paint = PixmapPaint {
        quality: FilterQuality::Bilinear,
        ..PixmapPaint::default()
    };
    let t = Transform::from_row(k, 0., 0., k, (x * s).round(), (y * s).round());
    pm.draw_pixmap(0, 0, icon.as_ref(), &paint, t, None);
}

fn blit(pm: &mut Pixmap, src: &Pixmap, x: f32, y: f32, s: f32) {
    let (x, y) = ((x * s).round() as i32, (y * s).round() as i32);
    pm.draw_pixmap(x, y, src.as_ref(), &PixmapPaint::default(), Transform::identity(), None);
}

/// Copies a rectangle of pixels (same position) from `src` to `dst` (same size).
fn copy_rect(src: &Pixmap, dst: &mut Pixmap, r: IntRect) {
    let w = src.width() as i32;
    let (x0, y0) = (r.x().max(0), r.y().max(0));
    let x1 = (r.x() + r.width() as i32).min(w);
    let y1 = (r.y() + r.height() as i32).min(src.height() as i32);
    if x1 <= x0 || y1 <= y0 {
        return;
    }
    let stride = w as usize * 4;
    let (a, b) = (x0 as usize * 4, x1 as usize * 4);
    let s = src.data();
    let d = dst.data_mut();
    for y in y0 as usize..y1 as usize {
        let row = y * stride;
        d[row + a..row + b].copy_from_slice(&s[row + a..row + b]);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn app(id: &str, name: &str, exec: &str, cats: &[&str]) -> App {
        App {
            id: id.into(),
            name: name.into(),
            icon: None,
            exec: exec.into(),
            categories: cats.iter().map(|c| c.to_string()).collect(),
        }
    }

    #[test]
    fn search_order() {
        let apps = [
            app("org.gnome.Nautilus", "Files", "nautilus", &[]),
            app("dev.forcedev.myterm", "FHI Terminal", "FHI", &[]),
            app("firefox-esr", "Firefox ESR", "firefox-esr", &[]),
            app("org.gnome.Terminal", "Terminal", "gnome-terminal", &[]),
        ];
        assert_eq!(filter(&apps, &[], "term"), [1, 3]);
        assert_eq!(filter(&apps, &[], "FI"), [0, 2]);
        assert_eq!(filter(&apps, &[], "nautilus"), [0]);
        // A folder's name finds its apps, after apps matching by their own name.
        let tools = [("System Tools".to_owned(), vec![3, 0])];
        assert_eq!(filter(&apps, &tools, "tool"), [0, 3]);
        assert_eq!(filter(&apps, &tools, "term"), [1, 3]);
    }

    /// Drives the grid like a person would and saves each frame as a picture in `$LNOME_SHOTS`:
    /// `LNOME_SHOTS=/tmp/x cargo test --release arranging_frames -- --ignored`.
    #[test]
    #[ignore]
    fn arranging_frames() {
        let dir = std::path::PathBuf::from(std::env::var("LNOME_SHOTS").expect("LNOME_SHOTS"));
        std::fs::create_dir_all(&dir).unwrap();
        let names = ["Files", "Firefox", "Terminal", "Calculator", "Settings", "Steam", "Prism Launcher", "Spotify", "Text Editor", "Disks"];
        let colors = [(230, 80, 60), (240, 150, 40), (60, 60, 60), (90, 160, 90), (120, 120, 200), (30, 60, 120), (70, 160, 70), (40, 200, 90), (220, 200, 60), (150, 150, 150)];
        let mut apps = Vec::new();
        let mut icons = HashMap::new();
        let mut labels = HashMap::new();
        for (i, n) in names.iter().enumerate() {
            let a = app(&format!("app{i}"), n, "", if i == 5 || i == 6 { &["Game"] } else { &[] });
            let mut pm = Pixmap::new(96, 96).unwrap();
            let (r, g, b) = colors[i];
            let tile = Rect::from_xywh(8., 8., 80., 80.).unwrap();
            pm.fill_path(&rounded_rect(tile, 20.), &paint(rgba([r, g, b, 255])), FillRule::Winding, Transform::identity(), None);
            icons.insert(a.id.clone(), pm);
            if let Some(l) = label(n, 1) {
                labels.insert(format!("a:{}:{}", a.id, a.name), l);
            }
            apps.push(a);
        }
        let pages = vec![(0..names.len()).map(Item::App).collect()];
        let data = Prepared { scale: 1, apps, folders: Vec::new(), pages, titles: vec![String::new()], icons: Arc::new(icons), labels };
        let mut v = View::new(Arc::new(data));
        v.width = 1280;
        v.height = 800;
        let shot = |v: &View, name: &str| v.frame().unwrap().save_png(dir.join(name)).unwrap();
        let center = |v: &View, k: usize| {
            let r = v.cells[k].0;
            ((r.left() + r.width() / 2.) as f64, (r.top() + r.height() / 2.) as f64)
        };
        v.full();
        shot(&v, "1-grid.png");
        // Hovering above the icons shows where a title goes; clicking there names the page.
        let t = v.page_title_rect();
        let (tx, ty) = ((t.left() + t.width() / 2.) as f64, (t.top() + 10.) as f64);
        v.pointer_motion(tx, ty);
        shot(&v, "2-title-hint.png");
        v.press(tx, ty);
        v.release(tx, ty);
        for c in ["G", "a", "m", "e", "s"] {
            v.key(Keysym::NoSymbol, Some(c));
        }
        shot(&v, "3-title-typing.png");
        v.key(Keysym::Return, None);
        assert_eq!(v.data.titles[0], "Games");
        // Steam (5) dragged to between Files and Firefox: a bar shows the gap.
        let (sx, sy) = center(&v, 5);
        v.press(sx, sy);
        let (a, _) = center(&v, 0);
        let (b, by) = center(&v, 1);
        v.pointer_motion((a + b) / 2., by);
        shot(&v, "4-drag-gap.png");
        // Onto Prism Launcher (6): it lights up, to make a folder.
        let (px, py) = center(&v, 6);
        v.pointer_motion(px + 3., py - 10.);
        shot(&v, "5-drag-onto.png");
        v.release(px, py);
        assert!(matches!(v.data.pages[0][5], Item::Folder(0)));
        assert_eq!(v.data.folders[0].name, "Games");
        assert_eq!(v.data.folders[0].apps, [6, 5]);
        shot(&v, "6-new-folder.png");
        for _ in 0..5 {
            v.key(Keysym::BackSpace, None);
        }
        for c in ["P", "l", "a", "y"] {
            v.key(Keysym::NoSymbol, Some(c));
        }
        v.key(Keysym::Return, None);
        assert_eq!(v.data.folders[0].name, "Play");
        shot(&v, "7-folder-named.png");
        // Steam dragged back out of the folder, to the end of the page.
        let (sx, sy) = center(&v, 1);
        v.press(sx, sy);
        v.pointer_motion(sx, 790.); // below the folder's panel: it closes, Steam still in hand
        let last = center(&v, v.cells.len() - 1);
        v.pointer_motion(last.0 + 60., last.1);
        shot(&v, "8-drag-out.png");
        v.release(0., 0.);
        assert_eq!(v.data.folders[0].apps, [6]);
        assert_eq!(v.data.pages[0].last(), Some(&Item::App(5)));
        v.key(Keysym::Escape, None);
        shot(&v, "9-after.png");
        // Search finds the page by its title and the folder by its name.
        v.key(Keysym::NoSymbol, Some("p"));
        v.key(Keysym::NoSymbol, Some("l"));
        assert!(v.results.contains(&6));
        shot(&v, "10-search.png");
    }

    #[test]
    fn drop_slots() {
        // 4 columns of 100 × 100 from (0, 0), 2 rows, 6 items.
        let g = Geom { cols: 4, cell_w: 100., cell_h: 100., x: 0., y: 0. };
        assert_eq!(slot(&g, 2, 10., 50., 6, true), Slot::Before(0));
        assert_eq!(slot(&g, 2, 90., 50., 6, true), Slot::Before(1));
        assert_eq!(slot(&g, 2, 150., 40., 6, true), Slot::Onto(1));
        assert_eq!(slot(&g, 2, 160., 40., 6, false), Slot::Before(2));
        assert_eq!(slot(&g, 2, 150., 140., 6, true), Slot::Onto(5));
        // Past the last item, or off the grid below it: the end.
        assert_eq!(slot(&g, 2, 350., 150., 6, true), Slot::Before(6));
        assert_eq!(slot(&g, 2, 350., 900., 6, true), Slot::Before(6));
        // Left of the grid: the row's first place.
        assert_eq!(slot(&g, 2, -40., 150., 6, true), Slot::Before(4));
    }

    struct Fake(HashMap<(String, String), String>);
    impl Settings for Fake {
        fn get(&self, schema: &str, key: &str) -> String {
            self.0.get(&(schema.to_owned(), key.to_owned())).cloned().unwrap_or_default()
        }
    }

    #[test]
    fn gnome_pages_and_folders() {
        let apps = [
            app("org.gnome.Calculator", "Calculator", "", &[]),
            app("org.gnome.baobab", "Disk Usage", "", &["X-GNOME-Utilities"]),
            app("org.gnome.Settings", "Settings", "", &[]),
            app("gnome-system-monitor", "System Monitor", "", &["X-GNOME-Utilities"]),
            app("zzz-new", "Zzz New", "", &[]),
            app("aaa-new", "Aaa New", "", &[]),
        ];
        let f = "org.gnome.desktop.app-folders.folder:/org/gnome/desktop/app-folders/folders/Utilities/";
        let kv = |s: &str, k: &str, v: &str| ((s.to_owned(), k.to_owned()), v.to_owned());
        let s = Fake(HashMap::from([
            kv("org.gnome.desktop.app-folders", "folder-children", "['Utilities', 'Empty']\n"),
            kv(f, "name", "'Utils'\n"),
            kv(f, "translate", "false\n"),
            kv(f, "apps", "@as []\n"),
            kv(f, "categories", "['X-GNOME-Utilities']\n"),
            kv(f, "excluded-apps", "['gnome-system-monitor.desktop']\n"),
            kv(
                "org.gnome.shell",
                "app-picker-layout",
                "[{'org.gnome.Settings.desktop': <{'position': <1>}>, 'org.gnome.Calculator.desktop': <{'position': <0>}>, \
                 'Utilities': <{'position': <2>}>, 'gone.desktop': <{'position': <3>}>}, \
                 {'gnome-system-monitor.desktop': <{'position': <0>}>}]\n",
            ),
        ]));
        let (folders, pages) = gnome_layout(&apps, &s);
        assert_eq!(folders.len(), 1); // "Empty" has no apps
        assert_eq!(folders[0].name, "Utils");
        assert_eq!(folders[0].apps, [1]); // System Monitor is excluded
        assert_eq!(pages[0], [Item::App(0), Item::App(2), Item::Folder(0)]);
        // GNOME's page 2, then the apps it hadn't placed, alphabetically, on the same last page.
        assert_eq!(pages[1], [Item::App(3), Item::App(5), Item::App(4)]);
        assert_eq!(pages.len(), 2);
    }
}
