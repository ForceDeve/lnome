//! Notifications: lnome-notifyd (C, `lnome-notifyd/`) keeps them; the shell shows them.
//!
//! - A short pop-up under the top bar for each new one. It waits while the pointer is on it,
//!   then shrinks back up into the bar: it's still in the list.
//! - A dot next to the clock, or its own pill with a bell (lnome Settings → Top Bar), while
//!   there are unread ones.
//! - The list: clicking the clock (or the bell) grows the pill into a panel, like quick
//!   settings, with every notification, Clear all and Do Not Disturb.
//!
//! The daemon sends its whole state as one JSON line after every change, over a Unix socket; a
//! thread reads it (and decodes pictures, e.g. screenshots, into thumbnails) and hands it over.

use std::cell::RefCell;
use std::collections::HashMap;
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::UnixStream;
use std::rc::Rc;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use smithay_client_toolkit::reexports::calloop::channel;
use smithay_client_toolkit::seat::keyboard::Keysym;
use smithay_client_toolkit::shell::wlr_layer::LayerSurface;
use smithay_client_toolkit::shell::xdg::popup::Popup;
use tiny_skia::{
    Color, FillRule, FilterQuality, IntRect, Mask, Pixmap, PixmapPaint, Rect, Stroke, Transform,
};
use tracing::{debug, info};

use crate::dock::{paint, rounded_rect};
use crate::icons::IconCache;
use crate::media;
use crate::status::Seg;
use crate::text;
use crate::style;
use crate::theme;


// Cards.
const PAD: f32 = 12.;
const IMG: f32 = 40.;
const RADIUS: f32 = 16.;
const HEAD_H: f32 = 16.;
const SUM_H: f32 = 20.;
const BODY_H: f32 = 18.;
const ACT_H: f32 = 30.;
const CLOSE: f32 = 22.;
const THUMB_PX: u32 = 96;

// Pop-ups: a fixed transparent surface under the bar; only the cards take input.
pub const TOAST_W: f32 = 380.;
const TOAST_MARGIN: f32 = 10.;
pub const TOAST_SURF_W: u32 = (TOAST_W + 2. * TOAST_MARGIN) as u32;
pub const TOAST_SURF_H: u32 = 480;
const TOAST_GAP: f32 = 8.;
const MAX_TOASTS: usize = 3;
const TOAST_IN: f32 = 0.22;
const TOAST_OUT: f32 = 0.32;

// The list panel.
const PANEL_W: f32 = 400.;
/// On both sides of what's playing.
const SIDE_GAP: f32 = 20.;
const PANEL_PAD: f32 = 12.;
const HEADER_H: f32 = 28.;
const TOP: f32 = HEADER_H + 12.;
const TITLE_H: f32 = 32.;
const LIST_MAX: f32 = 440.;
const EMPTY_H: f32 = 110.;
const BOTTOM_H: f32 = 34.;
const OPEN_SECS: f32 = 0.22;
const HOVER_SECS: f32 = 0.09;

// ---- the daemon's state -------------------------------------------------------------------------

#[derive(Clone, Debug, Default, PartialEq)]
pub struct Item {
    pub id: u32,
    pub rev: u64,
    pub app: String,
    pub icon: String,
    pub image: String,
    pub summary: String,
    pub body: String,
    pub urgency: u8,
    pub time: i64,
    pub unread: bool,
    /// Its app may not pop up: it only goes into the list.
    pub quiet: bool,
    /// It may show on the lock screen.
    pub lock: bool,
    pub actions: Vec<(String, String)>,
}

impl Item {
    fn default_action(&self) -> bool {
        self.actions.iter().any(|(k, _)| k == "default")
    }
}

pub struct Snapshot {
    pub dnd: bool,
    pub items: Vec<Item>,
    pub thumbs: HashMap<String, Arc<Pixmap>>,
}

/// `$LNOME_NOTIFY_SOCKET`, or `$XDG_RUNTIME_DIR/lnome-notify-$WAYLAND_DISPLAY.sock` (as the daemon).
fn socket_path() -> std::path::PathBuf {
    if let Some(p) = std::env::var_os("LNOME_NOTIFY_SOCKET").filter(|p| !p.is_empty()) {
        return p.into();
    }
    let dir = std::env::var_os("XDG_RUNTIME_DIR").unwrap_or_else(|| "/tmp".into());
    let display = std::env::var("WAYLAND_DISPLAY")
        .ok()
        .filter(|d| !d.is_empty())
        .unwrap_or_else(|| "wayland-0".into());
    std::path::Path::new(&dir).join(format!("lnome-notify-{display}.sock"))
}

/// The way to send commands to the daemon (while connected).
#[derive(Clone, Default)]
pub struct Link(Arc<Mutex<Option<UnixStream>>>);

impl Link {
    pub fn send(&self, cmd: &str) {
        let mut guard = self.0.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(s) = guard.as_mut() {
            if s.write_all(format!("{cmd}\n").as_bytes()).is_err() {
                *guard = None;
            }
        }
    }
}

/// Connects to the daemon (and again whenever it restarts). Each state arrives on `tx`;
/// `None` = the connection was lost.
pub fn spawn_client(tx: channel::Sender<Option<Snapshot>>) -> Link {
    let link = Link::default();
    let writer = link.clone();
    std::thread::Builder::new()
        .name("notifications".into())
        .spawn(move || {
            let mut thumbs: HashMap<String, Option<Arc<Pixmap>>> = HashMap::new();
            let mut logged = false;
            loop {
                match UnixStream::connect(socket_path()) {
                    Ok(stream) => {
                        info!("connected to lnome-notifyd");
                        logged = false;
                        *writer.0.lock().unwrap_or_else(|e| e.into_inner()) =
                            stream.try_clone().ok();
                        for line in BufReader::new(stream).lines() {
                            let Ok(line) = line else { break };
                            if let Some(snap) = parse(&line, &mut thumbs) {
                                if tx.send(Some(snap)).is_err() {
                                    return;
                                }
                            }
                        }
                        *writer.0.lock().unwrap_or_else(|e| e.into_inner()) = None;
                        if tx.send(None).is_err() {
                            return;
                        }
                    }
                    Err(err) if !logged => {
                        debug!("lnome-notifyd not reachable ({err}); retrying");
                        logged = true;
                    }
                    Err(_) => {}
                }
                std::thread::sleep(Duration::from_secs(2));
            }
        })
        .expect("spawn notifications thread");
    link
}

fn parse(line: &str, thumbs: &mut HashMap<String, Option<Arc<Pixmap>>>) -> Option<Snapshot> {
    let v: serde_json::Value = serde_json::from_str(line).ok()?;
    if v["t"] != "state" {
        return None;
    }
    let s = |x: &serde_json::Value| x.as_str().unwrap_or("").to_owned();
    let items: Vec<Item> = v["items"]
        .as_array()?
        .iter()
        .map(|i| Item {
            id: i["id"].as_u64().unwrap_or(0) as u32,
            rev: i["rev"].as_u64().unwrap_or(0),
            app: s(&i["app"]),
            icon: s(&i["icon"]),
            image: s(&i["image"]),
            summary: s(&i["summary"]),
            body: s(&i["body"]),
            urgency: i["urgency"].as_u64().unwrap_or(1).min(2) as u8,
            time: i["time"].as_i64().unwrap_or(0),
            unread: i["unread"].as_bool().unwrap_or(false),
            quiet: i["quiet"].as_bool().unwrap_or(false),
            lock: i["lock"].as_bool().unwrap_or(true),
            actions: i["actions"]
                .as_array()
                .map(|a| {
                    a.iter()
                        .filter_map(|p| {
                            Some((p[0].as_str()?.to_owned(), p[1].as_str()?.to_owned()))
                        })
                        .collect()
                })
                .unwrap_or_default(),
        })
        .collect();
    // Thumbnails here, off the main thread (a screenshot is a big PNG).
    thumbs.retain(|path, _| items.iter().any(|i| &i.image == path));
    for i in &items {
        if !i.image.is_empty() && !thumbs.contains_key(&i.image) {
            let t = load_thumb(&i.image).map(Arc::new);
            thumbs.insert(i.image.clone(), t);
        }
    }
    Some(Snapshot {
        dnd: v["dnd"].as_bool().unwrap_or(false),
        thumbs: thumbs
            .iter()
            .filter_map(|(k, v)| Some((k.clone(), v.clone()?)))
            .collect(),
        items,
    })
}

/// A centre-cropped square thumbnail.
fn load_thumb(path: &str) -> Option<Pixmap> {
    let img = crate::lock::load_image(std::path::Path::new(path))?;
    // Box-shrink first: one bicubic pass from a big screenshot down to 96 px would alias.
    let img = shrink(img, THUMB_PX * 2);
    let (w, h) = (img.width() as f32, img.height() as f32);
    let mut out = Pixmap::new(THUMB_PX, THUMB_PX)?;
    let paint = PixmapPaint {
        quality: FilterQuality::Bicubic,
        ..Default::default()
    };
    let t = THUMB_PX as f32;
    // Nearly square (a photo, an avatar): fill, cropping the edges. Wider or taller (a
    // screenshot): the whole picture, centred on a dark square.
    let tr = if w.max(h) / w.min(h) < 1.3 {
        let k = t / w.min(h);
        Transform::from_row(k, 0., 0., k, (t - w * k) / 2., (t - h * k) / 2.)
    } else {
        out.fill(Color::from_rgba8(20, 20, 24, 255));
        let k = t / w.max(h);
        Transform::from_row(k, 0., 0., k, (t - w * k) / 2., (t - h * k) / 2.)
    };
    out.draw_pixmap(0, 0, img.as_ref(), &paint, tr, None);
    Some(out)
}

/// Averages `f`×`f` blocks so the longer side is at most about `max` px.
fn shrink(img: Pixmap, max: u32) -> Pixmap {
    let f = (img.width().max(img.height()) / max).max(1);
    if f == 1 {
        return img;
    }
    let (w, h) = (img.width() / f, img.height() / f);
    let Some(mut out) = Pixmap::new(w.max(1), h.max(1)) else {
        return img;
    };
    let src = img.data();
    let stride = img.width() as usize * 4;
    let n = (f * f) as u32;
    for y in 0..h as usize {
        for x in 0..w as usize {
            let mut acc = [0u32; 4];
            for dy in 0..f as usize {
                let row = (y * f as usize + dy) * stride;
                for dx in 0..f as usize {
                    let i = row + (x * f as usize + dx) * 4;
                    for c in 0..4 {
                        acc[c] += src[i + c] as u32;
                    }
                }
            }
            let o = (y * w as usize + x) * 4;
            for c in 0..4 {
                out.data_mut()[o + c] = (acc[c] / n) as u8;
            }
        }
    }
    out
}

/// What the shell knows of the daemon's state.
pub struct Notes {
    pub items: Vec<Item>,
    /// `None` while lnome-notifyd isn't running.
    pub dnd: Option<bool>,
    last_rev: u64,
    synced: bool,
    thumbs: HashMap<String, Arc<Pixmap>>,
    cards: RefCell<HashMap<(u32, u64, u32, u32, usize), Rc<Card>>>,
    link: Link,
}

impl Notes {
    pub fn new(link: Link) -> Self {
        Self {
            items: Vec::new(),
            dnd: None,
            last_rev: 0,
            synced: false,
            thumbs: HashMap::new(),
            cards: RefCell::default(),
            link,
        }
    }

    /// Takes a new state; returns the notifications that are new since the last one (none for
    /// the first state after connecting: those were already shown).
    pub fn apply(&mut self, snap: Option<Snapshot>) -> Vec<u32> {
        let Some(snap) = snap else {
            self.dnd = None;
            self.synced = false;
            return Vec::new();
        };
        let new = if self.synced {
            snap.items
                .iter()
                .filter(|i| i.rev > self.last_rev)
                .map(|i| i.id)
                .collect()
        } else {
            Vec::new()
        };
        self.last_rev = snap
            .items
            .iter()
            .map(|i| i.rev)
            .max()
            .unwrap_or(0)
            .max(self.last_rev);
        self.synced = true;
        self.dnd = Some(snap.dnd);
        self.thumbs = snap.thumbs;
        self.items = snap.items;
        self.cards
            .borrow_mut()
            .retain(|k, _| self.items.iter().any(|i| i.id == k.0 && i.rev == k.1));
        new
    }

    pub fn send(&self, cmd: &str) {
        debug!("notifications: {cmd}");
        self.link.send(cmd);
    }

    pub fn item(&self, id: u32) -> Option<&Item> {
        self.items.iter().find(|i| i.id == id)
    }

    pub fn badge(&self) -> Badge {
        Badge {
            live: self.dnd.is_some(),
            unread: self.items.iter().filter(|i| i.unread).count(),
            total: self.items.len(),
            dnd: self.dnd == Some(true),
        }
    }

    /// The card's layout (text wrapped), cached.
    fn card(&self, item: &Item, w: f32, s: f32, body_lines: usize) -> Rc<Card> {
        let key = (item.id, item.rev, w.to_bits(), s.to_bits(), body_lines);
        self.cards
            .borrow_mut()
            .entry(key)
            .or_insert_with(|| Rc::new(layout(item, w, s, body_lines)))
            .clone()
    }
}

/// For the top bar.
#[derive(Debug, Default, Clone, Copy, PartialEq)]
pub struct Badge {
    /// lnome-notifyd is running.
    pub live: bool,
    pub unread: usize,
    pub total: usize,
    pub dnd: bool,
}

/// What the shell should do after an input event.
pub enum NoteAct {
    None,
    Redraw,
    /// Send a command to the daemon.
    Send(String),
    /// Send a command, then close the list.
    SendClose(String),
    Close,
    /// A button of the player on the right, and where along it.
    Media(media::Btn, f32),
}

// ---- cards ---------------------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum CardHit {
    Card(u32),
    Close(u32),
    Action(u32, usize),
}

struct Card {
    summary: Vec<String>,
    body: Vec<String>,
    actions: Vec<(String, String)>,
    h: f32,
}

fn text_w(w: f32) -> f32 {
    w - 2. * PAD - IMG - 12.
}

fn layout(item: &Item, w: f32, s: f32, body_lines: usize) -> Card {
    let tw = text_w(w);
    let title = if item.summary.trim().is_empty() {
        &item.app
    } else {
        &item.summary
    };
    let summary = wrap(title, 14., true, tw, 2, s);
    let body = wrap(&item.body, 13., false, tw, body_lines, s);
    let actions: Vec<_> = item
        .actions
        .iter()
        .filter(|(k, _)| k != "default")
        .take(3)
        .cloned()
        .collect();
    let mut h = PAD + HEAD_H + 4. + summary.len() as f32 * SUM_H + body.len() as f32 * BODY_H;
    if !actions.is_empty() {
        h += 8. + ACT_H;
    }
    Card {
        summary,
        body,
        actions,
        h: (h + PAD).max(2. * PAD + IMG),
    }
}

fn text_width(t: &str, size: f32, bold: bool, s: f32) -> f32 {
    text::cached(t, size, style::ink(), bold, s).map_or(0., |l| l.width)
}

/// Greedy word wrap into at most `max_lines` lines; the last one ends in "…" if cut.
fn wrap(text: &str, size: f32, bold: bool, max_w: f32, max_lines: usize, s: f32) -> Vec<String> {
    let mut lines: Vec<String> = Vec::new();
    let mut cut = false;
    'paras: for para in text.lines().map(str::trim).filter(|p| !p.is_empty()) {
        let mut cur = String::new();
        for word in para.split_whitespace() {
            let cand = if cur.is_empty() {
                word.to_owned()
            } else {
                format!("{cur} {word}")
            };
            if cur.is_empty() || text_width(&cand, size, bold, s) <= max_w {
                cur = cand;
                continue;
            }
            lines.push(std::mem::replace(&mut cur, word.to_owned()));
            if lines.len() == max_lines {
                cut = true;
                break 'paras;
            }
        }
        if lines.len() == max_lines {
            cut = true;
            break;
        }
        lines.push(cur);
    }
    if let Some(last) = lines.last_mut().filter(|_| cut) {
        last.push('…');
    }
    // Lines (or single long words) still too wide: shorten them.
    for line in &mut lines {
        while text_width(line, size, bold, s) > max_w && line.chars().count() > 1 {
            let mut chars: Vec<char> = line.chars().collect();
            let had = chars.last() == Some(&'…');
            chars.truncate(chars.len() - if had { 2 } else { 1 });
            *line = chars.into_iter().collect::<String>().trim_end().to_owned() + "…";
        }
    }
    lines
}

/// "now", "5 min", "2 h", or the date.
fn ago(time: i64) -> String {
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_or(0, |d| d.as_secs() as i64);
    let d = (now - time).max(0);
    match d {
        0..=59 => "now".into(),
        60..=3599 => format!("{} min", d / 60),
        3600..=86_399 => format!("{} h", d / 3600),
        _ => format!("{} d", d / 86_400),
    }
}

/// Draws one card in `r`; returns its clickable parts.
#[allow(clippy::too_many_arguments)]
fn draw_card(
    pm: &mut Pixmap,
    s: f32,
    icons: &mut IconCache,
    notes: &Notes,
    item: &Item,
    card: &Card,
    r: Rect,
    hover: Option<CardHit>,
    bg: Option<Color>,
) -> Vec<(Rect, CardHit)> {
    let t = Transform::from_scale(s, s);
    let id = item.id;
    let card_hover = matches!(hover, Some(CardHit::Card(i) | CardHit::Close(i) | CardHit::Action(i, _)) if i == id);
    let path = rounded_rect(r, RADIUS);
    match bg {
        Some(bg) => pm.fill_path(&path, &paint(bg), FillRule::Winding, t, None),
        // A pop-up on its own (from the bar): in the bar style.
        None => style::popup(pm, t, r, r, RADIUS),
    }
    if card_hover {
        pm.fill_path(
            &path,
            &paint(style::ink_tint(10)),
            FillRule::Winding,
            t,
            None,
        );
    }
    let border = if item.urgency == 2 {
        theme::red(200)
    } else {
        style::ink_tint(16)
    };
    pm.stroke_path(
        &path,
        &paint(border),
        &Stroke {
            width: 1.,
            ..Default::default()
        },
        t,
        None,
    );
    let mut hits = vec![(r, CardHit::Card(id))];

    // Picture (a screenshot, a contact's photo) or the app's icon.
    let ix = r.left() + PAD;
    let iy = r.top() + PAD;
    if let Some(thumb) = notes.thumbs.get(&item.image) {
        if let Some(mut mask) = Mask::new(pm.width(), pm.height()) {
            mask.fill_path(
                &rounded_rect(Rect::from_xywh(ix, iy, IMG, IMG).unwrap(), 9.),
                FillRule::Winding,
                true,
                t,
            );
            let k = IMG * s / THUMB_PX as f32;
            let paint = PixmapPaint {
                quality: FilterQuality::Bicubic,
                ..Default::default()
            };
            pm.draw_pixmap(
                0,
                0,
                thumb.as_ref().as_ref(),
                &paint,
                Transform::from_row(k, 0., 0., k, ix * s, iy * s),
                Some(&mask),
            );
        }
    } else {
        let px = (IMG * s).round() as u32;
        // No icon given: the app's name is often its icon's too ("Firefox" → firefox).
        let name = if item.icon.is_empty() {
            item.app.to_lowercase()
        } else {
            item.icon.clone()
        };
        let symbolic = name.ends_with("-symbolic");
        let mut drawn = false;
        if !name.is_empty() && !symbolic {
            if let Some(ic) = icons.get(&name, px) {
                blit(pm, ic, ix, iy, s, 1.);
                drawn = true;
            }
        }
        if !drawn {
            // A symbolic icon (or the bell) on a soft circle.
            if let Some(c) =
                tiny_skia::PathBuilder::from_circle(ix + IMG / 2., iy + IMG / 2., IMG / 2.)
            {
                pm.fill_path(
                    &c,
                    &paint(style::ink_tint(26)),
                    FillRule::Winding,
                    t,
                    None,
                );
            }
            let px = (20. * s).round() as u32;
            let own = symbolic
                .then(|| icons.get_symbolic(&name, px).cloned())
                .flatten();
            let ic = own.or_else(|| {
                icons
                    .get_symbolic("preferences-system-notifications-symbolic", px)
                    .cloned()
            });
            if let Some(ic) = ic {
                blit(pm, &ic, ix + 10., iy + 10., s, 0.9);
            }
        }
    }

    // Text.
    let tx = ix + IMG + 12.;
    let tw = text_w(r.width());
    let mut y = r.top() + PAD;
    let app = if item.app.is_empty() {
        "Notification".to_owned()
    } else {
        item.app.clone()
    };
    let head = format!("{app}  ·  {}", ago(item.time));
    text_at(pm, &head, 12., style::ink_dim(), false, tx, y, tw - CLOSE, s);
    y += HEAD_H + 4.;
    for line in &card.summary {
        text_at(pm, line, 14., style::ink(), true, tx, y, tw, s);
        y += SUM_H;
    }
    for line in &card.body {
        text_at(pm, line, 13., style::ink_soft(), false, tx, y, tw, s);
        y += BODY_H;
    }
    if !card.actions.is_empty() {
        y += 8.;
        let n = card.actions.len() as f32;
        let bw = (tw - 6. * (n - 1.)) / n;
        for (i, (_, label)) in card.actions.iter().enumerate() {
            let br = Rect::from_xywh(tx + i as f32 * (bw + 6.), y, bw, ACT_H).unwrap();
            let hov = hover == Some(CardHit::Action(id, i));
            let c = style::ink_tint(if hov { 46 } else { 24 });
            pm.fill_path(
                &rounded_rect(br, ACT_H / 2.),
                &paint(c),
                FillRule::Winding,
                t,
                None,
            );
            if let Some(l) = text::cached(label, 13., style::ink(), false, s) {
                let lw = l.width.min(bw - 12.);
                text_at(
                    pm,
                    label,
                    13.,
                    style::ink(),
                    false,
                    br.left() + (bw - lw) / 2.,
                    y + (ACT_H - l.height) / 2.,
                    bw - 12.,
                    s,
                );
            }
            hits.push((br, CardHit::Action(id, i)));
        }
    }

    // Close button, while the pointer is on the card.
    if card_hover {
        let cr = Rect::from_xywh(r.right() - 8. - CLOSE, r.top() + 8., CLOSE, CLOSE).unwrap();
        let a = if hover == Some(CardHit::Close(id)) {
            60
        } else {
            30
        };
        if let Some(c) = tiny_skia::PathBuilder::from_circle(
            cr.left() + CLOSE / 2.,
            cr.top() + CLOSE / 2.,
            CLOSE / 2.,
        ) {
            pm.fill_path(
                &c,
                &paint(style::ink_tint(a)),
                FillRule::Winding,
                t,
                None,
            );
        }
        if let Some(ic) = icons.get_symbolic("window-close-symbolic", (14. * s).round() as u32) {
            blit(pm, ic, cr.left() + 4., cr.top() + 4., s, 1.);
        }
        hits.push((cr, CardHit::Close(id)));
    }
    hits
}

// ---- pop-ups -------------------------------------------------------------------------------------

struct Toast {
    id: u32,
    /// 0..1 while appearing.
    appear: f32,
    /// 0..1 while leaving (into the bar).
    leave: Option<f32>,
    /// Time left before it leaves (counts down only while not hovered; `None` = critical, stays).
    left: Option<Duration>,
    /// Animated top (logical px).
    y: f32,
}

pub struct Toasts {
    pub layer: Option<LayerSurface>,
    pub configured: bool,
    pub frame_pending: bool,
    pub dirty: bool,
    list: Vec<Toast>,
    hover: Option<CardHit>,
    pressed: Option<CardHit>,
    hits: Vec<(Rect, CardHit)>,
    last_tick: Option<Instant>,
    /// Card heights by id, for the stacking.
    heights: HashMap<u32, f32>,
}

impl Toasts {
    pub fn new() -> Self {
        Self {
            layer: None,
            configured: false,
            frame_pending: false,
            dirty: false,
            list: Vec::new(),
            hover: None,
            pressed: None,
            hits: Vec::new(),
            last_tick: None,
            heights: HashMap::new(),
        }
    }

    pub fn is_empty(&self) -> bool {
        self.list.is_empty()
    }

    /// A new (or updated) notification: pops up on top.
    pub fn push(&mut self, id: u32, secs: u64, critical: bool) {
        let left = (!critical).then(|| Duration::from_secs(secs));
        if let Some(t) = self
            .list
            .iter_mut()
            .find(|t| t.id == id && t.leave.is_none())
        {
            t.left = left;
            return;
        }
        self.list.insert(
            0,
            Toast {
                id,
                appear: 0.,
                leave: None,
                left,
                y: 0.,
            },
        );
        // Too many: the oldest go.
        let mut shown = 0;
        for t in &mut self.list {
            if t.leave.is_none() {
                shown += 1;
                if shown > MAX_TOASTS {
                    t.leave = Some(0.);
                }
            }
        }
        self.last_tick.get_or_insert_with(Instant::now);
    }

    /// Dismissed elsewhere (or opened): leave right away.
    pub fn sync(&mut self, notes: &Notes) {
        for t in &mut self.list {
            if t.leave.is_none() && notes.item(t.id).is_none() {
                t.leave = Some(0.);
            }
        }
    }

    /// All of them go (the list was opened, or Do Not Disturb turned on).
    pub fn leave_all(&mut self) {
        for t in &mut self.list {
            t.leave.get_or_insert(0.);
        }
    }

    pub fn animating(&self) -> bool {
        self.list.iter().any(|t| t.appear < 1. || t.leave.is_some())
            || self
                .targets()
                .iter()
                .zip(&self.list)
                .any(|(y, t)| (t.y - y).abs() > 0.3)
    }

    /// When the next one is due to leave (if nothing is moving).
    pub fn next_wake(&self) -> Option<Duration> {
        if self.hover.is_some() {
            return None;
        }
        self.list
            .iter()
            .filter(|t| t.leave.is_none())
            .filter_map(|t| t.left)
            .min()
    }

    fn targets(&self) -> Vec<f32> {
        let mut y = 0.;
        self.list
            .iter()
            .map(|t| {
                let here = y;
                if t.leave.is_none() {
                    y += self.heights.get(&t.id).copied().unwrap_or(96.) + TOAST_GAP;
                }
                here
            })
            .collect()
    }

    /// Advances to now. Returns true when the last one is gone.
    pub fn tick(&mut self, heights: HashMap<u32, f32>) -> bool {
        let now = Instant::now();
        let dt = self.last_tick.map_or(0., |t| (now - t).as_secs_f32());
        self.last_tick = Some(now);
        let step = dt.min(0.05);
        let paused = self.hover.is_some();
        for t in &mut self.list {
            t.appear = (t.appear + step / TOAST_IN).min(1.);
            if let Some(l) = &mut t.leave {
                *l = (*l + step / TOAST_OUT).min(1.);
            } else if let Some(left) = &mut t.left {
                if !paused {
                    *left = left.saturating_sub(Duration::from_secs_f32(dt));
                    if left.is_zero() {
                        t.leave = Some(0.);
                    }
                }
            }
        }
        self.list.retain(|t| t.leave.is_none_or(|l| l < 1.));
        self.heights = heights;
        let targets = self.targets();
        for (t, target) in self.list.iter_mut().zip(targets) {
            t.y = if t.appear < 0.05 {
                target
            } else {
                smooth(t.y, target, step, 0.06)
            };
        }
        if self.list.is_empty() {
            self.last_tick = None;
            self.hover = None;
            return true;
        }
        false
    }

    /// Card heights for this scale (the stacking needs them before drawing).
    pub fn heights(&self, notes: &Notes, scale: u32) -> HashMap<u32, f32> {
        let s = scale as f32;
        self.list
            .iter()
            .filter_map(|t| Some((t.id, notes.card(notes.item(t.id)?, TOAST_W, s, 3).h)))
            .collect()
    }

    /// Draws the stack; returns the pixmap and the cards' outlines (the input region).
    pub fn draw(
        &mut self,
        notes: &Notes,
        icons: &mut IconCache,
        scale: u32,
    ) -> Option<(Pixmap, Vec<Rect>)> {
        let s = scale as f32;
        let mut pm = Pixmap::new(TOAST_SURF_W * scale, TOAST_SURF_H * scale)?;
        self.hits.clear();
        let mut region = Vec::new();
        // Oldest first, so newer ones are on top while they slide.
        for t in self.list.iter().rev() {
            let Some(item) = notes.item(t.id) else {
                continue;
            };
            let card = notes.card(item, TOAST_W, s, 3);
            let r = Rect::from_xywh(TOAST_MARGIN, TOAST_MARGIN + t.y, TOAST_W, card.h)?;
            let appear = ease_out_cubic(t.appear);
            let leave = t.leave.map_or(0., |l| ease_in_cubic(l));
            let alpha = appear * (1. - leave);
            if alpha <= 0.01 {
                continue;
            }
            // Into the bar: up and smaller, towards the top centre.
            let k = 1. - 0.35 * leave;
            let dy = -12. * (1. - appear) - (r.top() + card.h * 0.6) * leave;
            let mut cpm = Pixmap::new(TOAST_SURF_W * scale, ((card.h + 2.) * s).ceil() as u32)?;
            let local = Rect::from_xywh(TOAST_MARGIN, 1., TOAST_W, card.h)?;
            let hits = draw_card(
                &mut cpm,
                s,
                icons,
                notes,
                item,
                &card,
                local,
                self.hover,
                None,
            );
            let cx = TOAST_SURF_W as f32 / 2.;
            let tr = Transform::from_translate(-cx * s, 0.)
                .post_scale(k, k)
                .post_translate(cx * s, (r.top() - 1. + dy) * s);
            pm.draw_pixmap(
                0,
                0,
                cpm.as_ref(),
                &PixmapPaint {
                    opacity: alpha,
                    quality: FilterQuality::Bilinear,
                    ..Default::default()
                },
                tr,
                None,
            );
            if t.leave.is_none() && t.appear > 0.5 {
                for (hr, h) in hits {
                    self.hits.push((
                        Rect::from_xywh(
                            hr.left(),
                            hr.top() - 1. + r.top(),
                            hr.width(),
                            hr.height(),
                        )?,
                        h,
                    ));
                }
                region.push(r);
            }
        }
        // Hits were pushed oldest first; the newest (drawn last, on top) must win.
        self.hits.reverse();
        Some((pm, region))
    }

    fn hit(&self, x: f64, y: f64) -> Option<CardHit> {
        let (x, y) = (x as f32, y as f32);
        // Within a card, buttons before the card itself.
        let card = self
            .hits
            .iter()
            .find(|(r, h)| matches!(h, CardHit::Card(_)) && contains(r, x, y))
            .map(|(_, h)| *h)?;
        let CardHit::Card(id) = card else { return None };
        self.hits
            .iter()
            .find(|(r, h)| {
                !matches!(h, CardHit::Card(_))
                    && matches!(h, CardHit::Close(i) | CardHit::Action(i, _) if *i == id)
                    && contains(r, x, y)
            })
            .map(|(_, h)| *h)
            .or(Some(card))
    }

    pub fn motion(&mut self, x: f64, y: f64) -> bool {
        // Hovering a card shows its close button; its hit area exists from the next draw on.
        let hover = self.hit(x, y);
        std::mem::replace(&mut self.hover, hover) != hover
    }

    pub fn leave_pointer(&mut self) -> bool {
        self.pressed = None;
        self.hover.take().is_some()
    }

    pub fn press(&mut self, x: f64, y: f64) {
        self.pressed = self.hit(x, y);
    }

    pub fn release(&mut self, x: f64, y: f64, notes: &Notes) -> NoteAct {
        let hit = self.hit(x, y);
        if hit.is_none() || hit != self.pressed.take() {
            return NoteAct::None;
        }
        match hit {
            Some(CardHit::Close(id)) => NoteAct::Send(format!("dismiss {id}")),
            Some(CardHit::Action(id, i)) => {
                let key = notes
                    .item(id)
                    .and_then(|it| it.actions.iter().filter(|(k, _)| k != "default").nth(i))
                    .map(|(k, _)| k.clone());
                key.map_or(NoteAct::None, |k| NoteAct::Send(format!("action {id} {k}")))
            }
            Some(CardHit::Card(id)) => {
                if notes.item(id).is_some_and(Item::default_action) {
                    NoteAct::Send(format!("action {id} default"))
                } else {
                    // Into the list right away.
                    if let Some(t) = self.list.iter_mut().find(|t| t.id == id) {
                        t.leave.get_or_insert(0.);
                    }
                    self.hover = None;
                    NoteAct::Redraw
                }
            }
            None => NoteAct::None,
        }
    }
}

// ---- the list ------------------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
enum Hit {
    Card(CardHit),
    Clear,
    Dnd,
    Media(media::Btn),
}

pub struct CenterOpen {
    pub popup: Popup,
    pub configured: bool,
    pub frame_pending: bool,
    pub dirty: bool,
    /// The pill it grows out of: its width, and which one (the clock or the bell).
    pill_w: f32,
    pub which: Seg,
    /// What's playing is on its right side (media.rs), and whether the visualiser had a place to
    /// draw in: that's drawn over `still`, the last frame without it.
    pub wide: bool,
    pub moving: media::Moving,
    pub still: Option<Pixmap>,
    /// It's on screen, in the pill's place.
    pub drawn: bool,
}

pub struct Center {
    pub open: Option<CenterOpen>,
    epoch: u64,
    open_p: f32,
    open_target: f32,
    scroll: f32,
    max_scroll: f32,
    hover: Option<Hit>,
    hover_amt: HashMap<Hit, f32>,
    pressed: Option<Hit>,
    hits: Vec<(Rect, Hit)>,
    /// The list's visible part (hits outside it are clipped).
    viewport: Rect,
    last_tick: Option<Instant>,
    dnd_shown: f32,
}

impl Center {
    pub fn new() -> Self {
        Self {
            open: None,
            epoch: 0,
            open_p: 0.,
            open_target: 0.,
            scroll: 0.,
            max_scroll: 0.,
            hover: None,
            hover_amt: HashMap::new(),
            pressed: None,
            hits: Vec::new(),
            viewport: Rect::from_xywh(0., 0., 1., 1.).unwrap(),
            last_tick: None,
            dnd_shown: 0.,
        }
    }

    pub fn is_open(&self) -> bool {
        self.open.is_some()
    }

    pub fn is_shown(&self) -> bool {
        self.open.is_some() && self.open_target > 0.
    }

    pub fn epoch(&self) -> u64 {
        self.epoch
    }

    pub fn popup_size(pill_w: f32, wide: bool) -> (i32, i32) {
        let h = TOP + TITLE_H + LIST_MAX + 10. + BOTTOM_H + PANEL_PAD;
        let w = PANEL_W + if wide { SIDE_GAP + media::SIDE_W + SIDE_GAP } else { 0. };
        (w.max(pill_w).ceil() as i32, h.ceil() as i32)
    }

    /// How far open it is.
    pub fn progress(&self) -> f32 {
        self.open_p
    }

    /// `from`: how far open it starts (opened again while it was closing).
    pub fn begin(&mut self, popup: Popup, pill_w: f32, which: Seg, dnd: bool, wide: bool, from: f32) {
        self.epoch += 1;
        self.open = Some(CenterOpen {
            popup,
            configured: false,
            frame_pending: false,
            dirty: false,
            pill_w,
            which,
            wide,
            moving: media::Moving::default(),
            still: None,
            drawn: false,
        });
        self.open_p = if crate::motion::get().menus { from } else { 1. };
        self.open_target = 1.;
        self.scroll = 0.;
        self.hover = None;
        self.hover_amt.clear();
        self.pressed = None;
        self.last_tick = None;
        self.dnd_shown = if dnd { 1. } else { 0. };
    }

    pub fn close(&mut self) {
        self.open_target = 0.;
        self.hover = None;
    }

    pub fn destroyed(&mut self) {
        self.open = None;
        self.open_p = 0.;
    }

    pub fn animating(&self, dnd: bool) -> bool {
        (self.open_p - self.open_target).abs() > f32::EPSILON
            || (self.dnd_shown - if dnd { 1. } else { 0. }).abs() > 0.001
            || self
                .hover_amt
                .iter()
                .any(|(h, v)| (*v - if Some(*h) == self.hover { 1. } else { 0. }).abs() > 0.001)
    }

    /// Returns true once it has finished collapsing.
    pub fn tick(&mut self, dnd: bool) -> bool {
        let now = Instant::now();
        let dt = self
            .last_tick
            .map_or(1. / 60., |t| (now - t).as_secs_f32())
            .clamp(0.001, 0.05);
        self.last_tick = Some(now);
        self.open_p = approach(self.open_p, self.open_target, crate::motion::menu_step(dt, OPEN_SECS));
        self.dnd_shown = approach(self.dnd_shown, if dnd { 1. } else { 0. }, dt / 0.15);
        let hover = self.hover;
        if let Some(h) = hover {
            self.hover_amt.entry(h).or_insert(0.);
        }
        for (h, v) in self.hover_amt.iter_mut() {
            *v = approach(*v, if Some(*h) == hover { 1. } else { 0. }, dt / HOVER_SECS);
        }
        self.hover_amt.retain(|h, v| *v > 0. || Some(*h) == hover);
        if !self.animating(dnd) {
            self.last_tick = None;
        }
        self.open_target == 0. && self.open_p == 0.
    }

    fn hov(&self, h: Hit) -> f32 {
        self.hover_amt.get(&h).copied().unwrap_or(0.)
    }

    /// Draws the panel; `header` is the pill's contents (it grows out of it, which stays put).
    /// Returns the pixmap and the panel's outline (for the input region).
    pub fn draw(
        &mut self,
        notes: &Notes,
        icons: &mut IconCache,
        scale: u32,
        header: Option<Pixmap>,
        player: &media::Media,
    ) -> Option<(Pixmap, Rect)> {
        let open = self.open.as_ref()?;
        let (pill_w, wide) = (open.pill_w, open.wide);
        let s = scale as f32;
        let (pw, ph) = Self::popup_size(pill_w, wide);
        let (pw, ph) = (pw as f32, ph as f32);
        // The notifications' part of it.
        let lw = if wide { PANEL_W } else { pw };
        let mut pm = Pixmap::new((pw * s) as u32, (ph * s) as u32)?;
        let t = Transform::from_scale(s, s);
        let e = ease_out_cubic(self.open_p);

        let mut full_h = self.body_height(notes, s, lw).min(ph);
        if wide {
            full_h = full_h.max(TOP + media::side_height(&player.cfg) + PANEL_PAD).min(ph);
        }
        let pill = Rect::from_xywh((pw - pill_w) / 2., 0., pill_w, HEADER_H)?;
        let full = Rect::from_xywh(0., 0., pw, full_h)?;
        let panel = lerp_rect(pill, full, e);
        let radius = HEADER_H / 2. + (22. - HEADER_H / 2.) * e;
        let path = rounded_rect(panel, radius);
        // In the bar style (lnome Settings → Bar Style), like the pill it grows out of.
        style::popup(&mut pm, t, full, panel, radius);
        self.hits.clear();
        let alpha = ((e - 0.35) / 0.65).clamp(0., 1.);
        let mut moving = media::Moving::default();
        if e >= 1. {
            self.draw_body(&mut pm, notes, icons, s, lw, full_h);
            if wide {
                moving = self.draw_player(&mut pm, icons, player, s, full_h);
            }
        } else if alpha > 0. {
            let mut body = Pixmap::new((pw * s) as u32, (ph * s) as u32)?;
            self.draw_body(&mut body, notes, icons, s, lw, full_h);
            if wide {
                let m = self.draw_player(&mut body, icons, player, s, full_h);
                player.moving_into(&mut body.as_mut(), s, &m);
            }
            if let Some(mut mask) = Mask::new(pm.width(), pm.height()) {
                mask.fill_path(&path, FillRule::Winding, true, t);
                let dy = ((1. - e) * -10. * s).round() as i32;
                pm.draw_pixmap(
                    0,
                    dy,
                    body.as_ref(),
                    &PixmapPaint {
                        opacity: alpha,
                        ..Default::default()
                    },
                    Transform::identity(),
                    Some(&mask),
                );
            }
        }
        if alpha > 0. {
            let stroke = Stroke {
                width: 1.,
                ..Default::default()
            };
            pm.stroke_path(
                &path,
                &paint(style::ink_tint((18. * alpha) as u8)),
                &stroke,
                t,
                None,
            );
        }
        if alpha < 0.3 || self.open_target == 0. {
            self.hits.clear();
        }
        if let Some(h) = header {
            let x = (pw - h.width() as f32 / s) / 2.;
            blit(&mut pm, &h, x, 0., s, 1.);
        }
        if let Some(open) = &mut self.open {
            open.still = (!moving.is_empty()).then(|| pm.clone());
            open.moving = moving;
        }
        Some((pm, panel))
    }

    /// The right side: what's playing. Returns what moves in it.
    fn draw_player(&mut self, pm: &mut Pixmap, icons: &mut IconCache, player: &media::Media, s: f32, full_h: f32) -> media::Moving {
        let Some(line) = Rect::from_xywh(PANEL_W, TOP + 4., 1., full_h - TOP - PANEL_PAD - 8.) else { return Default::default() };
        pm.fill_rect(line, &paint(style::ink_tint(26)), Transform::from_scale(s, s), None);
        // In the middle when the list is the taller one.
        let h = media::side_height(&player.cfg);
        let y = TOP + ((full_h - TOP - PANEL_PAD - h) / 2.).max(0.);
        let r = Rect::from_xywh(PANEL_W + SIDE_GAP, y, media::SIDE_W, h).unwrap();
        let hover = match self.hover {
            Some(Hit::Media(b)) => Some(b),
            _ => None,
        };
        let drawn = player.draw_side(pm, icons, s, r, hover);
        self.hits.extend(drawn.hits.into_iter().map(|(r, b)| (r, Hit::Media(b))));
        drawn.moving
    }

    fn cards_height(notes: &Notes, s: f32, w: f32) -> f32 {
        notes
            .items
            .iter()
            .map(|i| notes.card(i, w, s, 4).h + 8.)
            .sum::<f32>()
            - if notes.items.is_empty() { 0. } else { 8. }
    }

    fn body_height(&self, notes: &Notes, s: f32, pw: f32) -> f32 {
        let list = if notes.items.is_empty() {
            EMPTY_H
        } else {
            Self::cards_height(notes, s, pw - 2. * PANEL_PAD).min(LIST_MAX)
        };
        TOP + TITLE_H + list + 10. + BOTTOM_H + PANEL_PAD
    }

    fn draw_body(
        &mut self,
        pm: &mut Pixmap,
        notes: &Notes,
        icons: &mut IconCache,
        s: f32,
        pw: f32,
        full_h: f32,
    ) {
        let t = Transform::from_scale(s, s);
        let mut y = TOP;
        text_at(
            pm,
            "Notifications",
            15.,
            style::ink(),
            true,
            PANEL_PAD + 4.,
            y + 4.,
            200.,
            s,
        );
        if !notes.items.is_empty() {
            let n = notes.items.len().to_string();
            if let Some(l) = text::cached(&n, 13., style::ink_dim(), false, s) {
                blit(pm, &l.pixmap, pw - PANEL_PAD - 4. - l.width, y + 6., s, 1.);
            }
        }
        y += TITLE_H;

        let w = pw - 2. * PANEL_PAD;
        if notes.items.is_empty() {
            let px = (32. * s).round() as u32;
            if let Some(ic) = icons.get_symbolic("preferences-system-notifications-symbolic", px) {
                blit(pm, ic, (pw - 32.) / 2., y + 18., s, 0.45);
            }
            if let Some(l) = text::cached("No notifications", 14., style::ink_dim(), false, s) {
                blit(pm, &l.pixmap, (pw - l.width) / 2., y + 62., s, 1.);
            }
            self.max_scroll = 0.;
        } else {
            let content = Self::cards_height(notes, s, w);
            let list_h = content.min(LIST_MAX);
            self.max_scroll = (content - list_h).max(0.);
            self.scroll = self.scroll.clamp(0., self.max_scroll);
            self.viewport = Rect::from_xywh(PANEL_PAD, y, w, list_h).unwrap();
            // Into their own pixmap: cards scrolled out of the list are cut off at its edges.
            if let Some(mut lpm) = Pixmap::new((pw * s).ceil() as u32, (list_h * s).ceil() as u32) {
                let mut cy = -self.scroll;
                let hover = match self.hover {
                    Some(Hit::Card(h)) => Some(h),
                    _ => None,
                };
                for item in &notes.items {
                    let card = notes.card(item, w, s, 4);
                    if cy + card.h > 0. && cy < list_h {
                        let r = Rect::from_xywh(PANEL_PAD, cy, w, card.h).unwrap();
                        let hits = draw_card(
                            &mut lpm,
                            s,
                            icons,
                            notes,
                            item,
                            &card,
                            r,
                            hover,
                            // A box on the styled panel, in its ink (dark on the light metals).
                            Some(style::ink_tint(18)),
                        );
                        for (hr, h) in hits {
                            if let Some(vis) =
                                Rect::from_xywh(hr.left(), hr.top() + y, hr.width(), hr.height())
                                    .and_then(|r| intersect(r, self.viewport))
                            {
                                self.hits.push((vis, Hit::Card(h)));
                            }
                        }
                    }
                    cy += card.h + 8.;
                }
                blit(pm, &lpm, 0., y, s, 1.);
                if self.max_scroll > 0. {
                    // Scroll position.
                    let bar_h = (list_h * list_h / content).max(24.);
                    let by = y + (list_h - bar_h) * self.scroll / self.max_scroll;
                    let br = Rect::from_xywh(pw - 6., by, 3., bar_h).unwrap();
                    pm.fill_path(
                        &rounded_rect(br, 1.5),
                        &paint(style::ink_tint(60)),
                        FillRule::Winding,
                        t,
                        None,
                    );
                }
            }
        }
        y = full_h - PANEL_PAD - BOTTOM_H;

        // Do Not Disturb switch, Clear all.
        let row = Rect::from_xywh(PANEL_PAD, y, 200., BOTTOM_H).unwrap();
        let sw = Rect::from_xywh(PANEL_PAD + 4., y + (BOTTOM_H - 22.) / 2., 40., 22.).unwrap();
        let on = smoothstep(self.dnd_shown);
        let track = Color::from_rgba8(
            lerp_u8(80, theme::get().accent[0], on),
            lerp_u8(80, theme::get().accent[1], on),
            lerp_u8(90, theme::get().accent[2], on),
            255,
        );
        pm.fill_path(
            &rounded_rect(sw, 11.),
            &paint(track),
            FillRule::Winding,
            t,
            None,
        );
        if let Some(k) =
            tiny_skia::PathBuilder::from_circle(sw.left() + 11. + 18. * on, sw.top() + 11., 9.)
        {
            pm.fill_path(
                &k,
                &paint(Color::from_rgba8(250, 250, 252, 255)),
                FillRule::Winding,
                t,
                None,
            );
        }
        text_at(
            pm,
            "Do Not Disturb",
            13.,
            if self.hov(Hit::Dnd) > 0.5 {
                style::ink()
            } else {
                style::ink_soft()
            },
            false,
            sw.right() + 10.,
            y + 8.,
            140.,
            s,
        );
        self.hits.push((row, Hit::Dnd));

        let any = !notes.items.is_empty();
        if let Some(l) = text::cached("Clear all", 13., style::ink(), false, s) {
            let bw = l.width + 28.;
            let br = Rect::from_xywh(pw - PANEL_PAD - bw, y, bw, BOTTOM_H).unwrap();
            let a = if any {
                26. + 30. * self.hov(Hit::Clear)
            } else {
                12.
            };
            pm.fill_path(
                &rounded_rect(br, BOTTOM_H / 2.),
                &paint(style::ink_tint(a as u8)),
                FillRule::Winding,
                t,
                None,
            );
            blit(
                pm,
                &l.pixmap,
                br.left() + 14.,
                y + (BOTTOM_H - l.height) / 2.,
                s,
                if any { 1. } else { 0.4 },
            );
            if any {
                self.hits.push((br, Hit::Clear));
            }
        }
    }

    fn hit(&self, x: f64, y: f64) -> Option<Hit> {
        let (x, y) = (x as f32, y as f32);
        // Buttons inside a card first, then the card.
        self.hits
            .iter()
            .find(|(r, h)| !matches!(h, Hit::Card(CardHit::Card(_))) && contains(r, x, y))
            .or_else(|| self.hits.iter().find(|(r, _)| contains(r, x, y)))
            .map(|(_, h)| *h)
    }

    pub fn motion(&mut self, x: f64, y: f64) -> NoteAct {
        let hover = self.hit(x, y);
        if hover != self.hover {
            self.hover = hover;
            return NoteAct::Redraw;
        }
        NoteAct::None
    }

    pub fn leave(&mut self) -> NoteAct {
        self.pressed = None;
        if self.hover.take().is_some() {
            NoteAct::Redraw
        } else {
            NoteAct::None
        }
    }

    pub fn press(&mut self, x: f64, y: f64) -> NoteAct {
        self.pressed = self.hit(x, y);
        NoteAct::None
    }

    pub fn release(&mut self, x: f64, y: f64, notes: &Notes) -> NoteAct {
        let hit = self.hit(x, y);
        if hit.is_none() || hit != self.pressed.take() {
            return NoteAct::None;
        }
        match hit {
            Some(Hit::Clear) => NoteAct::Send("clear".into()),
            Some(Hit::Dnd) => NoteAct::Send(format!(
                "dnd {}",
                if notes.dnd == Some(true) { 0 } else { 1 }
            )),
            Some(Hit::Card(CardHit::Close(id))) => NoteAct::Send(format!("dismiss {id}")),
            Some(Hit::Card(CardHit::Action(id, i))) => {
                let key = notes
                    .item(id)
                    .and_then(|it| it.actions.iter().filter(|(k, _)| k != "default").nth(i))
                    .map(|(k, _)| k.clone());
                key.map_or(NoteAct::None, |k| {
                    NoteAct::SendClose(format!("action {id} {k}"))
                })
            }
            Some(Hit::Card(CardHit::Card(id))) => {
                if notes.item(id).is_some_and(Item::default_action) {
                    NoteAct::SendClose(format!("action {id} default"))
                } else {
                    NoteAct::Send(format!("dismiss {id}"))
                }
            }
            Some(Hit::Media(btn)) => {
                let at = self.hits.iter().find(|(_, h)| *h == Hit::Media(btn)).map_or(0., |(r, _)| (x as f32 - r.left()) / r.width());
                NoteAct::Media(btn, at)
            }
            None => NoteAct::None,
        }
    }

    pub fn scroll(&mut self, discrete: i32, absolute: f64) -> NoteAct {
        let d = if discrete != 0 {
            discrete as f32 * 60.
        } else {
            absolute as f32
        };
        let new = (self.scroll + d).clamp(0., self.max_scroll);
        if (new - self.scroll).abs() > 0.01 {
            self.scroll = new;
            return NoteAct::Redraw;
        }
        NoteAct::None
    }

    pub fn key(&mut self, sym: Keysym) -> NoteAct {
        if sym == Keysym::Escape {
            NoteAct::Close
        } else {
            NoteAct::None
        }
    }
}

// ---- helpers -------------------------------------------------------------------------------------

fn contains(r: &Rect, x: f32, y: f32) -> bool {
    x >= r.left() && x <= r.right() && y >= r.top() && y <= r.bottom()
}

fn intersect(a: Rect, b: Rect) -> Option<Rect> {
    Rect::from_ltrb(
        a.left().max(b.left()),
        a.top().max(b.top()),
        a.right().min(b.right()),
        a.bottom().min(b.bottom()),
    )
}

fn lerp_rect(a: Rect, b: Rect, t: f32) -> Rect {
    let l = |x: f32, y: f32| x + (y - x) * t;
    Rect::from_ltrb(
        l(a.left(), b.left()),
        l(a.top(), b.top()),
        l(a.right(), b.right()),
        l(a.bottom(), b.bottom()),
    )
    .unwrap_or(b)
}

fn lerp_u8(a: u8, b: u8, t: f32) -> u8 {
    (a as f32 + (b as f32 - a as f32) * t).round() as u8
}

fn approach(v: f32, target: f32, step: f32) -> f32 {
    if v < target {
        (v + step).min(target)
    } else {
        (v - step).max(target)
    }
}

fn smooth(v: f32, target: f32, dt: f32, tau: f32) -> f32 {
    let n = v + (target - v) * (1. - (-dt / tau).exp());
    if (n - target).abs() < 0.3 {
        target
    } else {
        n
    }
}

fn ease_out_cubic(p: f32) -> f32 {
    1. - (1. - p).powi(3)
}

fn ease_in_cubic(p: f32) -> f32 {
    p * p * p
}

fn smoothstep(x: f32) -> f32 {
    let x = x.clamp(0., 1.);
    x * x * (3. - 2. * x)
}

fn blit(pm: &mut Pixmap, src: &Pixmap, x: f32, y: f32, s: f32, opacity: f32) {
    pm.draw_pixmap(
        (x * s).round() as i32,
        (y * s).round() as i32,
        src.as_ref(),
        &PixmapPaint {
            opacity,
            ..Default::default()
        },
        Transform::identity(),
        None,
    );
}

/// Text clipped to `max_w`.
#[allow(clippy::too_many_arguments)]
fn text_at(
    pm: &mut Pixmap,
    txt: &str,
    size: f32,
    rgba: [u8; 4],
    bold: bool,
    x: f32,
    y: f32,
    max_w: f32,
    s: f32,
) {
    let Some(l) = text::cached(txt, size, rgba, bold, s) else {
        return;
    };
    let max = (max_w.max(1.) * s) as u32;
    if l.pixmap.width() <= max {
        blit(pm, &l.pixmap, x, y, s, 1.);
    } else if let Some(c) =
        IntRect::from_xywh(0, 0, max, l.pixmap.height()).and_then(|r| l.pixmap.clone_rect(r))
    {
        blit(pm, &c, x, y, s, 1.);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_state() {
        let mut thumbs = HashMap::new();
        let snap = parse(
            r#"{"t":"state","dnd":true,"rev":3,"items":[{"id":2,"rev":3,"app":"Mail","icon":"mail-unread","image":"","summary":"Hi","body":"a\nb","urgency":2,"time":5,"unread":true,"actions":[["default","Open"],["x","X"]]}]}"#,
            &mut thumbs,
        )
        .unwrap();
        assert!(snap.dnd);
        assert_eq!(snap.items[0].id, 2);
        assert_eq!(snap.items[0].body, "a\nb");
        assert_eq!(snap.items[0].actions.len(), 2);
        assert!(snap.items[0].default_action());
        assert!(parse(r#"{"t":"other"}"#, &mut thumbs).is_none());
    }

    #[test]
    fn new_ones_only_after_the_first_state() {
        let mut n = Notes::new(Link::default());
        let item = |id, rev| Item { quiet: false, lock: true,
            id,
            rev,
            app: String::new(),
            icon: String::new(),
            image: String::new(),
            summary: String::new(),
            body: String::new(),
            urgency: 1,
            time: 0,
            unread: true,
            actions: vec![],
        };
        let snap = |items: Vec<Item>| {
            Some(Snapshot {
                dnd: false,
                items,
                thumbs: HashMap::new(),
            })
        };
        assert!(n.apply(snap(vec![item(1, 1)])).is_empty());
        assert_eq!(n.apply(snap(vec![item(2, 2), item(1, 1)])), vec![2]);
        assert_eq!(n.apply(snap(vec![item(2, 3), item(1, 1)])), vec![2]); // replaced
        assert!(n.apply(snap(vec![item(1, 1)])).is_empty());
        n.apply(None);
        assert_eq!(n.dnd, None);
    }
}
