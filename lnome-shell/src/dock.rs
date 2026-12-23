//! The dock: which apps it shows, what clicks do, and how it is drawn.
//!
//! It's laid out and drawn as if at the left edge: x is away from the screen's edge, y along it.
//! `Side` turns points and pixels to where it really is; only the icons mustn't be turned.

use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;
use std::process::Command;
use std::time::{Duration, Instant};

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
/// The icon under the pointer grows this much; its neighbours a third of it.
const GROW: f32 = 0.2;
const PRESS: Duration = Duration::from_millis(170);
/// How long an app started from the dock may take to show a window before the dot stops blinking.
const LAUNCH_WAIT: Duration = Duration::from_secs(10);
const APPS_KEY: &str = "\0apps";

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
    /// How far each icon has grown toward the pointer, 0..1, by item key (`APPS_KEY`: Show Apps).
    lift: HashMap<String, f32>,
    last_anim: Option<Instant>,
    /// The icon just clicked, and when: it dips for a moment.
    press: Option<(String, Instant)>,
    /// Apps started from the dock whose window isn't there yet: their dot blinks.
    launching: HashMap<String, Instant>,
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
            lift: HashMap::new(),
            last_anim: None,
            press: None,
            launching: HashMap::new(),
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
        // Started ones that have a window now: done.
        self.launching.retain(|k, t| t.elapsed() < LAUNCH_WAIT && !items.iter().any(|i| &i.key == k && !i.windows.is_empty()));
        self.items = items;
    }

    fn max_cell(&self) -> u32 {
        (self.icon_size as f32 / ICON_RATIO).round() as u32
    }

    /// How far it reaches from the screen's edge.
    /// Apps were installed or removed: their names and icons read again.
    pub fn reload_apps(&mut self) {
        self.apps = AppDb::load();
        self.rebuild();
    }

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

    fn key(&self, index: usize) -> &str {
        self.items.get(index).map_or(APPS_KEY, |i| i.key.as_str())
    }

    /// One step of the icons' animations toward `hover`. Returns whether there's more to come.
    pub fn animate(&mut self, hover: Option<usize>) -> bool {
        let now = Instant::now();
        let dt = self.last_anim.map_or(0., |t| (now - t).as_secs_f32().min(0.1));
        self.last_anim = Some(now);
        let k = 1. - (-dt / 0.055).exp(); // eases out, the same at any frame rate
        let mut moving = false;
        for i in 0..=self.items.len() {
            let target = match hover.map(|h| h.abs_diff(i)) {
                Some(0) => 1.,
                Some(1) => 0.35,
                _ => 0.,
            };
            let key = self.key(i).to_owned();
            let v = self.lift.entry(key).or_insert(0.);
            *v += (target - *v) * k;
            if (target - *v).abs() < 0.005 {
                *v = target;
            }
            moving |= *v != target;
        }
        self.press = self.press.take().filter(|(_, t)| t.elapsed() < PRESS);
        if self.launching.values().any(|t| t.elapsed() >= LAUNCH_WAIT) {
            self.launching.retain(|_, t| t.elapsed() < LAUNCH_WAIT);
            moving = true; // a last frame without the blink
        }
        moving || self.press.is_some() || !self.launching.is_empty()
    }

    /// A click went down on item `index`.
    pub fn pressed(&mut self, index: usize) {
        self.press = Some((self.key(index).to_owned(), Instant::now()));
    }

    /// How big an item's icon is drawn, 1 = its cell's size.
    fn scale_of(&self, index: usize) -> f32 {
        let key = self.key(index);
        let lift = self.lift.get(key).copied().unwrap_or(0.);
        let dip = self.press.as_ref().filter(|(k, _)| k == key).map_or(0., |(_, t)| {
            (t.elapsed().as_secs_f32() / PRESS.as_secs_f32()).min(1.) * std::f32::consts::PI
        });
        1. + GROW * lift - 0.14 * dip.sin()
    }

    /// Left click: launch the app, focus it, or cycle through its windows.
    pub fn activate(&mut self, index: usize) {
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
    pub fn launch(&mut self, index: usize) {
        let Some(item) = self.items.get(index) else { return };
        let Some(exec) = item.exec.as_deref() else { return };
        let command = exec_to_shell(exec);
        if item.windows.is_empty() {
            self.launching.insert(item.key.clone(), Instant::now());
        }
        info!("launching: {command}");
        ipc::action(Action::SpawnSh { command });
    }

    pub fn is_pinned(&self, key: &str) -> bool {
        self.pinned.iter().any(|p| p == key)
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

    /// Where each window's icon is, for niri to shrink it into when minimized (`SetWindowIcons`).
    pub fn window_places(&self, size: (u32, u32)) -> String {
        let mut out = Vec::new();
        for (i, item) in self.items.iter().enumerate() {
            let r = self.cell_rect(size, i);
            let place = format!("{},{},{},{}", r.left().round(), r.top().round(), r.width().round(), r.height().round());
            out.extend(item.windows.iter().map(|id| format!("{id}:{place}")));
        }
        out.join(";")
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
        let big_px = (icon_px as f32 * (1. + GROW)).round() as u32; // what the grown ones are drawn from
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
            let scale = self.scale_of(i);
            let px = if scale == 1. { icon_px } else { big_px };
            let icon = item
                .icon
                .as_deref()
                .and_then(|n| self.icons.get(n, px))
                .cloned()
                .or_else(|| self.icons.get("application-x-executable", px).cloned());
            let size = icon_px as f32 * scale;
            // Grown ones also step out from the screen edge a little.
            let out = self.lift.get(&item.key).copied().unwrap_or(0.) * l.cell * 0.06;
            let ix = (l.panel.left() + PANEL_PAD as f32 + l.cell / 2. + out - offset) * s - size / 2.;
            let iy = (y + l.cell / 2.) * s - size / 2.;
            match icon {
                Some(icon) => icons.push((ix, iy, size, icon)),
                None => {
                    let r = Rect::from_xywh(ix / s, iy / s, l.cell * ICON_RATIO, l.cell * ICON_RATIO).unwrap();
                    let p = rounded_rect(r, 8.);
                    let ts = Transform::from_scale(s, s);
                    pm.fill_path(&p, &paint(theme::raised(0.3, 255)), FillRule::Winding, ts, None);
                }
            }

            // One dot per open window (max 3), on the screen-edge side of the cell.
            // Starting (from the dock): one dot that blinks until its window is there.
            let starting = self.launching.get(&item.key).map(|t| t.elapsed().as_secs_f32());
            let dots = if starting.is_some() { 1 } else if self.show_dots { item.windows.len().min(3) } else { 0 };
            let dot_x = l.panel.left() + PANEL_PAD as f32 / 2.;
            let cy = y + l.cell / 2.;
            for d in 0..dots {
                let dy = (d as f32 - (dots as f32 - 1.) / 2.) * 7.;
                let color = match starting {
                    Some(t) => theme::tint((150. + 105. * (t * std::f32::consts::TAU * 1.4).cos().abs()) as u8),
                    None if item.focused => theme::tint(255),
                    None => theme::tint(150),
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
        let grow = self.scale_of(i);
        let step = l.cell * 0.16 * grow;
        let (cx, cy) = (cell.left() + l.cell / 2., cell.top() + l.cell / 2.);
        for dx in [-1., 0., 1.] {
            for dy in [-1., 0., 1.] {
                if let Some(c) = PathBuilder::from_circle(cx + dx * step, cy + dy * step, l.cell * 0.045 * grow) {
                    pm.fill_path(&c, &paint(theme::tint(230)), FillRule::Winding, t, None);
                }
            }
        }

        let mut pm = self.side.turn(left);
        let (w, h) = (pm.width() as i32, pm.height() as i32);
        let (w, h) = (w as f32, h as f32);
        for (x, y, size, icon) in icons {
            let (x, y) = match self.side {
                Side::Left => (x, y),
                Side::Right => (w - x - size, y),
                Side::Bottom => (y, h - x - size),
            };
            if icon.width() as f32 == size {
                pm.draw_pixmap(x.round() as i32, y.round() as i32, icon.as_ref(), &PixmapPaint::default(), Transform::identity(), None);
            } else {
                let k = size / icon.width() as f32;
                let paint = PixmapPaint { quality: tiny_skia::FilterQuality::Bicubic, ..PixmapPaint::default() };
                pm.draw_pixmap(0, 0, icon.as_ref(), &paint, Transform::from_row(k, 0., 0., k, x, y), None);
            }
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
