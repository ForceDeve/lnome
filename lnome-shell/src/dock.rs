//! The dock: which apps it shows, what clicks do, and how it is drawn.
//!
//! It's laid out and drawn as if at the left edge: x is away from the screen's edge, y along it.
//! `Side` turns points and pixels to where it really is; only the icons mustn't be turned.

use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;
use std::process::Command;

use niri_ipc::{Action, Event, Window};
use tiny_skia::{Color, FillRule, Paint, PathBuilder, Pixmap, PixmapPaint, Rect, Transform};
use tracing::{info, warn};

use crate::apps::{exec_to_shell, AppDb};
use crate::icons::IconCache;
use crate::ipc;
use crate::style;
use crate::theme;

// Geometry, in logical pixels.
pub const EDGE_GAP: u32 = 8; // between the screen edge and the panel
const PANEL_PAD: u32 = 6; // between the panel border and the cells
const ICON_RATIO: f32 = 0.75; // icon size relative to its cell
pub(crate) const RADIUS: f32 = 18.;

/// The screen edge it's on.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Side {
    Left,
    Right,
    Bottom,
}

impl Side {
    pub fn from_id(id: &str) -> Self {
        match id {
            "right" => Self::Right,
            "bottom" => Self::Bottom,
            _ => Self::Left,
        }
    }

    /// A surface's (thickness, length), from its width and height.
    fn across_along(self, (w, h): (u32, u32)) -> (u32, u32) {
        if self == Self::Bottom { (h, w) } else { (w, h) }
    }

    /// A point of the surface as it would be at the left edge.
    pub fn to_left(self, (w, h): (u32, u32), x: f64, y: f64) -> (f64, f64) {
        match self {
            Self::Left => (x, y),
            Self::Right => (w as f64 - x, y),
            Self::Bottom => (h as f64 - y, x),
        }
    }

    /// A rectangle at the left edge, where it really is.
    pub fn place(self, (w, h): (u32, u32), r: Rect) -> Rect {
        let (w, h) = (w as f32, h as f32);
        match self {
            Self::Left => Some(r),
            Self::Right => Rect::from_xywh(w - r.right(), r.top(), r.width(), r.height()),
            Self::Bottom => Rect::from_xywh(r.top(), h - r.right(), r.height(), r.width()),
        }
        .unwrap_or(r)
    }

    /// A picture drawn at the left edge, turned to this one.
    fn turn(self, left: Pixmap) -> Pixmap {
        if self == Self::Left {
            return left;
        }
        let (tw, th) = (left.width() as usize, left.height() as usize);
        let (w, h) = if self == Self::Bottom { (th, tw) } else { (tw, th) };
        let Some(mut out) = Pixmap::new(w as u32, h as u32) else { return left };
        let (from, to) = (left.pixels(), out.pixels_mut());
        for y in 0..th {
            for x in 0..tw {
                let at = match self {
                    Self::Bottom => (tw - 1 - x) * w + y,
                    _ => y * w + (tw - 1 - x),
                };
                to[at] = from[y * tw + x];
            }
        }
        out
    }
}

#[derive(Debug, Clone)]
pub enum MenuAction {
    Focus(u64),
    Launch(String),
    TogglePin(String),
    Close(Vec<u64>),
}

#[derive(Debug)]
pub struct Item {
    /// Desktop file ID, or `app:<app_id>` / `win:<id>` for windows without a desktop entry.
    pub key: String,
    pub icon: Option<String>,
    pub exec: Option<String>,
    pub pinned: bool,
    /// Window IDs, sorted.
    pub windows: Vec<u64>,
    pub focused: bool,
}

pub struct Dock {
    pinned: Vec<String>,
    pinned_path: PathBuf,
    windows: HashMap<u64, Window>,
    focused: Option<u64>,
    pub items: Vec<Item>,
    apps: AppDb,
    icons: IconCache,
    /// Dots for open windows (lnome Settings → Dock → Running indicators).
    pub show_dots: bool,
    pub side: Side,
    /// How big the icons are when there's room for all of them.
    pub icon_size: u32,
    /// Where the pointer is over the dock (materials that follow it), as if at the left edge.
    pub pointer: Option<(f32, f32)>,
}

/// Where the panel and its cells are, for drawing and hit-testing.
pub struct Layout {
    pub panel: Rect,
    pub cell: f32,
    pub first_cell_y: f32,
}

impl Dock {
    pub fn new() -> Self {
        let apps = AppDb::load();
        let pinned_path = config_dir().join("dock-pinned");
        let pinned = load_or_import_pinned(&pinned_path, &apps);
        info!("pinned apps: {pinned:?}");
        let mut dock = Self {
            pinned,
            pinned_path,
            windows: HashMap::new(),
            focused: None,
            items: Vec::new(),
            apps,
            icons: IconCache::new(),
            show_dots: true,
            side: Side::Left,
            icon_size: 48,
            pointer: None,
        };
        dock.rebuild();
        dock
    }

    /// Applies a compositor event. Returns whether the dock changed.
    pub fn on_event(&mut self, event: Event) -> bool {
        match event {
            Event::WindowsChanged { windows } => {
                self.focused = windows.iter().find(|w| w.is_focused).map(|w| w.id);
                self.windows = windows.into_iter().map(|w| (w.id, w)).collect();
            }
            Event::WindowOpenedOrChanged { window } => {
                if window.is_focused {
                    self.focused = Some(window.id);
                }
                self.windows.insert(window.id, window);
            }
            Event::WindowClosed { id } => {
                self.windows.remove(&id);
                if self.focused == Some(id) {
                    self.focused = None;
                }
            }
            Event::WindowFocusChanged { id } => self.focused = id,
            _ => return false,
        }
        self.rebuild();
        true
    }

    fn rebuild(&mut self) {
        let mut items: Vec<Item> = Vec::new();
        for id in &self.pinned {
            let Some(entry) = self.apps.get(id) else { continue };
            items.push(Item {
                key: entry.id.clone(),
                icon: entry.icon.clone(),
                exec: entry.exec.clone(),
                pinned: true,
                windows: Vec::new(),
                focused: false,
            });
        }

        let mut ids: Vec<u64> = self.windows.keys().copied().collect();
        ids.sort_unstable();
        for id in ids {
            let win = &self.windows[&id];
            let (key, icon, exec) = match win.app_id.as_deref() {
                Some(app_id) => match self.apps.find_for_app_id(app_id) {
                    Some(e) => (e.id.clone(), e.icon.clone(), e.exec.clone()),
                    // No desktop entry: still try an icon named after the app_id.
                    None => (format!("app:{app_id}"), Some(app_id.to_owned()), None),
                },
                None => (format!("win:{id}"), None, None),
            };
            let pos = match items.iter().position(|i| i.key == key) {
                Some(pos) => pos,
                None => {
                    items.push(Item {
                        key,
                        icon,
                        exec,
                        pinned: false,
                        windows: Vec::new(),
                        focused: false,
                    });
                    items.len() - 1
                }
            };
            items[pos].windows.push(id);
            if self.focused == Some(id) {
                items[pos].focused = true;
            }
        }
        self.items = items;
    }

    fn max_cell(&self) -> u32 {
        (self.icon_size as f32 / ICON_RATIO).round() as u32
    }

    /// How far it reaches from the screen's edge.
    pub fn thickness(&self) -> u32 {
        EDGE_GAP + self.max_cell() + 2 * PANEL_PAD
    }

    /// `len`: how long the edge is.
    pub fn layout(&self, len: u32) -> Layout {
        // +1: the "Show Apps" button below the apps.
        let n = (self.items.len() + 1) as f32;
        let avail = len as f32 - 2. * EDGE_GAP as f32 - 2. * PANEL_PAD as f32;
        let cell = (avail / n).min(self.max_cell() as f32).max(16.);
        let panel_h = cell * n + 2. * PANEL_PAD as f32;
        let y = ((len as f32 - panel_h) / 2.).max(0.);
        let panel = Rect::from_xywh(EDGE_GAP as f32, y, cell + 2. * PANEL_PAD as f32, panel_h).unwrap();
        Layout {
            first_cell_y: y + PANEL_PAD as f32,
            cell,
            panel,
        }
    }

    /// Index of the item under a point (surface coordinates), if any.
    pub fn hit(&self, size: (u32, u32), x: f64, y: f64) -> Option<usize> {
        let l = self.layout(self.side.across_along(size).1);
        let (x, y) = self.side.to_left(size, x, y);
        if x < l.panel.left() as f64 || x > l.panel.right() as f64 {
            return None;
        }
        let i = ((y - l.first_cell_y as f64) / l.cell as f64).floor();
        // `items.len()` is the "Show Apps" button (see `is_apps_button`).
        (i >= 0. && (i as usize) <= self.items.len()).then_some(i as usize)
    }

    /// Left click: launch the app, focus it, or cycle through its windows.
    pub fn activate(&self, index: usize) {
        let Some(item) = self.items.get(index) else { return };
        if item.windows.is_empty() {
            self.launch(index);
            return;
        }
        let target = match self.focused.and_then(|f| item.windows.iter().position(|&w| w == f)) {
            // Already focused: go to the app's next window.
            Some(pos) => item.windows[(pos + 1) % item.windows.len()],
            // Otherwise: the app's most recently used window.
            None => *item
                .windows
                .iter()
                .max_by_key(|id| {
                    self.windows[id].focus_timestamp.as_ref().map(|t| (t.secs, t.nanos))
                })
                .unwrap(),
        };
        if Some(target) != self.focused {
            ipc::action(Action::FocusWindow { id: target });
        }
    }

    /// Middle click (or click on a closed app): start a new instance.
    pub fn launch(&self, index: usize) {
        let Some(exec) = self.items.get(index).and_then(|i| i.exec.as_deref()) else { return };
        let command = exec_to_shell(exec);
        info!("launching: {command}");
        ipc::action(Action::SpawnSh { command });
    }

    /// Pins or unpins a desktop entry (saved to the dock-pinned file).
    fn toggle_pin(&mut self, key: &str) {
        if self.pinned.iter().any(|p| p == key) {
            self.pinned.retain(|p| p != key);
        } else {
            self.pinned.push(key.to_owned());
        }
        if let Err(err) = save_pinned(&self.pinned_path, &self.pinned) {
            warn!("could not save {:?}: {err}", self.pinned_path);
        }
        self.rebuild();
    }

    /// Right-click menu entries for an item. Each action carries what it needs, so the menu stays
    /// valid even if windows open or close while it is shown.
    pub fn menu_entries(&self, index: usize) -> Vec<(String, MenuAction)> {
        let Some(item) = self.items.get(index) else { return Vec::new() };
        let mut entries = Vec::new();
        if item.windows.len() > 1 {
            for &id in &item.windows {
                let title = self.windows[&id].title.clone().unwrap_or_else(|| "Window".into());
                let mut title: String = title.chars().take(48).collect();
                if Some(id) == self.focused {
                    title = format!("• {title}");
                }
                entries.push((title, MenuAction::Focus(id)));
            }
        }
        if let Some(exec) = &item.exec {
            entries.push(("New Window".into(), MenuAction::Launch(exec_to_shell(exec))));
        }
        if !item.key.contains(':') {
            let label = if item.pinned { "Unpin from Dock" } else { "Pin to Dock" };
            entries.push((label.into(), MenuAction::TogglePin(item.key.clone())));
        }
        match item.windows.len() {
            0 => {}
            1 => entries.push(("Close".into(), MenuAction::Close(item.windows.clone()))),
            n => entries.push((format!("Close {n} Windows"), MenuAction::Close(item.windows.clone()))),
        }
        entries
    }

    pub fn perform(&mut self, action: MenuAction) {
        match action {
            MenuAction::Focus(id) => ipc::action(Action::FocusWindow { id }),
            MenuAction::Launch(command) => {
                info!("launching: {command}");
                ipc::action(Action::SpawnSh { command });
            }
            MenuAction::TogglePin(key) => self.toggle_pin(&key),
            MenuAction::Close(ids) => {
                for id in ids {
                    ipc::action(Action::CloseWindow { id: Some(id) });
                }
            }
        }
    }

    /// Where an item's cell is, in surface coordinates (for placing its menu).
    pub fn cell_rect(&self, size: (u32, u32), index: usize) -> Rect {
        let l = self.layout(self.side.across_along(size).1);
        let y = l.first_cell_y + index as f32 * l.cell;
        self.side.place(size, Rect::from_xywh(l.panel.left(), y, l.panel.width(), l.cell).unwrap())
    }

    /// Where the pointer counts as on the dock (while it's out), or brings it out: from the very
    /// edge, so the gap doesn't count as leaving.
    pub fn input_rect(&self, size: (u32, u32), out: bool, trigger: f32) -> Rect {
        let (_, len) = self.side.across_along(size);
        let l = self.layout(len);
        let r = if out {
            Rect::from_xywh(0., l.panel.top(), l.panel.right(), l.panel.height())
        } else {
            Rect::from_xywh(0., 0., trigger, len as f32)
        };
        self.side.place(size, r.unwrap())
    }

    /// Draws the panel (physical pixels), `offset` logical pixels out of view.
    pub fn draw(&mut self, scale: u32, size: (u32, u32), offset: f32, hover: Option<usize>) -> Option<Pixmap> {
        let s = scale as f32;
        let (thick, len) = self.side.across_along(size);
        let mut left = Pixmap::new(thick * scale, len * scale)?;
        let pm = &mut left;
        let l = self.layout(len);
        let t = Transform::from_scale(s, s).pre_translate(-offset, 0.);

        // Panel: shape and material from lnome Settings → Bar Style (style.rs).
        if style::get().shape == style::Shape::Fade {
            // The whole edge, fading out by the surface's other side (no hard cut).
            if let Some(area) = Rect::from_xywh(0., 0., thick as f32, len as f32) {
                style::band(pm, t, area, style::Kind::Dock, self.pointer, &[l.panel]);
            }
        } else {
            style::surface(pm, t, l.panel, style::Kind::Dock, false, self.pointer);
        }

        let icon_px = ((l.cell * ICON_RATIO) * s).round() as u32;
        let mut icons = Vec::new(); // drawn last, upright
        for (i, item) in self.items.iter().enumerate() {
            let y = l.first_cell_y + i as f32 * l.cell;
            let cell = Rect::from_xywh(l.panel.left() + PANEL_PAD as f32, y, l.cell, l.cell).unwrap();

            let highlight = match (hover == Some(i), item.focused) {
                (true, _) => Some(56),
                (false, true) => Some(38),
                _ => None,
            };
            if let Some(a) = highlight {
                let r = cell.width() * 0.22;
                let bg = rounded_rect(inset(cell, 2.), r);
                pm.fill_path(&bg, &paint(theme::tint(a)), FillRule::Winding, t, None);
            }

            // Icon, centred in the cell, drawn at device resolution.
            let icon = item
                .icon
                .as_deref()
                .and_then(|n| self.icons.get(n, icon_px))
                .cloned()
                .or_else(|| self.icons.get("application-x-executable", icon_px).cloned());
            let ix = (l.panel.left() + PANEL_PAD as f32 + (l.cell - l.cell * ICON_RATIO) / 2. - offset) * s;
            let iy = (y + (l.cell - l.cell * ICON_RATIO) / 2.) * s;
            match icon {
                Some(icon) => icons.push((ix.round() as i32, iy.round() as i32, icon)),
                None => {
                    let r = Rect::from_xywh(ix / s, iy / s, l.cell * ICON_RATIO, l.cell * ICON_RATIO).unwrap();
                    let p = rounded_rect(r, 8.);
                    let ts = Transform::from_scale(s, s);
                    pm.fill_path(&p, &paint(theme::raised(0.3, 255)), FillRule::Winding, ts, None);
                }
            }

            // One dot per open window (max 3), on the screen-edge side of the cell.
            let dots = if self.show_dots { item.windows.len().min(3) } else { 0 };
            let dot_x = l.panel.left() + PANEL_PAD as f32 / 2.;
            let cy = y + l.cell / 2.;
            for d in 0..dots {
                let dy = (d as f32 - (dots as f32 - 1.) / 2.) * 7.;
                let color = if item.focused {
                    theme::tint(255)
                } else {
                    theme::tint(150)
                };
                if let Some(c) = PathBuilder::from_circle(dot_x, cy + dy, 2.) {
                    pm.fill_path(&c, &paint(color), FillRule::Winding, t, None);
                }
            }
        }

        // "Show Apps": a 3×3 grid of dots, like GNOME's.
        let i = self.items.len();
        let y = l.first_cell_y + i as f32 * l.cell;
        let cell = Rect::from_xywh(l.panel.left() + PANEL_PAD as f32, y, l.cell, l.cell).unwrap();
        if hover == Some(i) {
            let bg = rounded_rect(inset(cell, 2.), cell.width() * 0.22);
            pm.fill_path(&bg, &paint(theme::tint(56)), FillRule::Winding, t, None);
        }
        let step = l.cell * 0.16;
        let (cx, cy) = (cell.left() + l.cell / 2., cell.top() + l.cell / 2.);
        for dx in [-1., 0., 1.] {
            for dy in [-1., 0., 1.] {
                if let Some(c) = PathBuilder::from_circle(cx + dx * step, cy + dy * step, l.cell * 0.045) {
                    pm.fill_path(&c, &paint(theme::tint(230)), FillRule::Winding, t, None);
                }
            }
        }

        let mut pm = self.side.turn(left);
        let (w, h) = (pm.width() as i32, pm.height() as i32);
        for (x, y, icon) in icons {
            let (x, y) = match self.side {
                Side::Left => (x, y),
                Side::Right => (w - x - icon.width() as i32, y),
                Side::Bottom => (y, h - x - icon.height() as i32),
            };
            pm.draw_pixmap(x, y, icon.as_ref(), &PixmapPaint::default(), Transform::identity(), None);
        }
        Some(pm)
    }

    pub fn is_apps_button(&self, index: usize) -> bool {
        index == self.items.len()
    }
}

pub(crate) fn paint(color: Color) -> Paint<'static> {
    let mut p = Paint::default();
    p.set_color(color);
    p.anti_alias = true;
    p
}

fn inset(r: Rect, d: f32) -> Rect {
    Rect::from_ltrb(r.left() + d, r.top() + d, r.right() - d, r.bottom() - d).unwrap_or(r)
}

pub(crate) fn rounded_rect(r: Rect, radius: f32) -> tiny_skia::Path {
    let rad = radius.min(r.width() / 2.).min(r.height() / 2.);
    let (l, t, rt, b) = (r.left(), r.top(), r.right(), r.bottom());
    // Circle approximation constant for cubic Béziers.
    let k = rad * 0.552_284_8;
    let mut pb = PathBuilder::new();
    pb.move_to(l + rad, t);
    pb.line_to(rt - rad, t);
    pb.cubic_to(rt - rad + k, t, rt, t + rad - k, rt, t + rad);
    pb.line_to(rt, b - rad);
    pb.cubic_to(rt, b - rad + k, rt - rad + k, b, rt - rad, b);
    pb.line_to(l + rad, b);
    pb.cubic_to(l + rad - k, b, l, b - rad + k, l, b - rad);
    pb.line_to(l, t + rad);
    pb.cubic_to(l, t + rad - k, l + rad - k, t, l + rad, t);
    pb.close();
    pb.finish().unwrap()
}

fn config_dir() -> PathBuf {
    let base = std::env::var_os("XDG_CONFIG_HOME")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(std::env::var_os("HOME").unwrap_or_default()).join(".config"));
    base.join("lnome")
}

/// Reads `~/.config/lnome/dock-pinned`; on first start, imports GNOME's dash favourites into it.
fn load_or_import_pinned(path: &PathBuf, apps: &AppDb) -> Vec<String> {
    if let Ok(text) = fs::read_to_string(path) {
        return text
            .lines()
            .map(str::trim)
            .filter(|l| !l.is_empty() && !l.starts_with('#'))
            .map(|l| l.strip_suffix(".desktop").unwrap_or(l).to_owned())
            .collect();
    }
    let pinned: Vec<String> = Command::new("gsettings")
        .args(["get", "org.gnome.shell", "favorite-apps"])
        .output()
        .ok()
        .map(|o| String::from_utf8_lossy(&o.stdout).into_owned())
        .unwrap_or_default()
        .split('\'')
        .skip(1)
        .step_by(2)
        .map(|s| s.strip_suffix(".desktop").unwrap_or(s).to_owned())
        .filter(|id| apps.get(id).is_some())
        .collect();
    info!("first start: imported {} pinned apps from GNOME's favourites", pinned.len());
    if let Err(err) = save_pinned(path, &pinned) {
        warn!("could not write {path:?}: {err}");
    }
    pinned
}

fn save_pinned(path: &PathBuf, pinned: &[String]) -> std::io::Result<()> {
    if let Some(dir) = path.parent() {
        fs::create_dir_all(dir)?;
    }
    let mut text = String::from(
        "# lnome dock: pinned apps, top to bottom, one desktop file ID per line.\n\
         # Right-click an app in the dock and choose Pin/Unpin to change it.\n",
    );
    for p in pinned {
        text.push_str(p);
        text.push('\n');
    }
    fs::write(path, text)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A rectangle placed at each edge holds exactly the points that turn back into it.
    #[test]
    fn sides_turn_back() {
        for (side, size) in [(Side::Left, (80, 600)), (Side::Right, (80, 600)), (Side::Bottom, (600, 80))] {
            let r = Rect::from_xywh(8., 100., 60., 40.).unwrap();
            let p = side.place(size, r);
            let (x, y) = ((p.left() + p.right()) / 2., (p.top() + p.bottom()) / 2.);
            let (x, y) = side.to_left(size, x as f64, y as f64);
            assert_eq!((x, y), (38., 120.), "{side:?}");
        }
    }

    /// The picture turns the same way as the points.
    #[test]
    fn pictures_turn_too() {
        for (side, (w, h)) in [(Side::Right, (8u32, 30u32)), (Side::Bottom, (30, 8))] {
            let mut pm = Pixmap::new(8, 30).unwrap();
            let one = Rect::from_xywh(2., 10., 1., 1.).unwrap();
            pm.fill_rect(one, &paint(Color::WHITE), Transform::identity(), None);
            let out = side.turn(pm);
            assert_eq!((out.width(), out.height()), (w, h));
            let p = side.place((w, h), one);
            assert!(out.pixel(p.left() as u32, p.top() as u32).unwrap().alpha() > 0, "{side:?}");
        }
    }
}
