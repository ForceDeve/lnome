//! What's playing: the top bar's pill in the left corner, the panel it grows into, and the right side
//! of the notification menu (lnome Settings → Now Playing).
//!
//! `lnome-media` (C, `lnome-media/`) talks to the players and listens to the sound for the visualiser.
//! It runs only while the pill or the menu's section is on, and listens only while a visualiser is on
//! the screen and something plays. The third place for it, a widget on the desktop, isn't the shell's:
//! `lnome-widgets`.

use std::io::{BufRead, BufReader, Write};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use smithay_client_toolkit::reexports::calloop::channel;
use smithay_client_toolkit::shell::xdg::popup::Popup;
use tiny_skia::{
    Color, FillRule, FilterQuality, Mask, PathBuilder, Pixmap, PixmapMut, PixmapPaint, Rect, Stroke, Transform,
};
use tracing::{info, warn};

use crate::dock::{paint, rounded_rect};
use crate::icons::IconCache;
use crate::style;
use crate::text;
use crate::theme;

/// The visualiser's bars (the pill's small one shows 8, the loudest of each 4).
const BARS: usize = 32;
/// Width of the notification menu's section and of the pill's panel.
pub const SIDE_W: f32 = 276.;
const PANEL_W: f32 = 372.;
const PAD: f32 = 14.;
const ART: f32 = 104.;
const SIDE_ART: f32 = 148.;
const OPEN_SECS: f32 = 0.24;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Look {
    Bars,
    Mirror,
    Dots,
    Wave,
    Off,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Tint {
    Cover,
    Accent,
    Text,
}

/// `[nowplaying]` in settings.ini.
#[derive(Debug, Clone, PartialEq)]
pub struct Config {
    pub pill: bool,
    pub pill_artist: bool,
    pub pill_width: f32,
    pub pill_bars: bool,
    pub pill_paused: bool,
    pub menu: bool,
    pub look: Look,
    pub tint: Tint,
    pub fps: u32,
}

impl Config {
    pub fn parse(kv: &std::collections::HashMap<String, String>) -> Self {
        let get = |k: &str| kv.get(&format!("nowplaying.{k}")).map(String::as_str);
        let b = |k: &str, def: bool| get(k).map_or(def, |v| v == "true");
        Self {
            pill: b("pill", false),
            pill_artist: b("pill-artist", false),
            pill_width: get("pill-width").and_then(|v| v.parse::<f32>().ok()).map_or(180., |v| v.clamp(60., 500.)),
            pill_bars: b("pill-visualiser", false),
            pill_paused: b("pill-paused", true),
            menu: b("menu", false),
            look: match get("visualiser") {
                Some("mirror") => Look::Mirror,
                Some("dots") => Look::Dots,
                Some("wave") => Look::Wave,
                Some("off") => Look::Off,
                _ => Look::Bars,
            },
            tint: match get("visualiser-colour") {
                Some("accent") => Tint::Accent,
                Some("text") => Tint::Text,
                _ => Tint::Cover,
            },
            fps: if get("visualiser-fps") == Some("60") { 60 } else { 30 },
        }
    }
}

// ---- lnome-media ---------------------------------------------------------------------------------

#[derive(Debug, Clone)]
pub struct Track {
    pub app: String,
    pub title: String,
    pub artist: String,
    pub album: String,
    pub art: Option<Arc<Pixmap>>,
    art_path: String,
    pub color: Option<[u8; 3]>,
    pub playing: bool,
    /// Seconds; 0: unknown.
    length: f64,
    position: f64,
    rate: f64,
    at: Instant,
    can_toggle: bool,
    can_next: bool,
    can_prev: bool,
    can_seek: bool,
    shuffle: Option<bool>,
    repeat: Option<u8>,
    players: u32,
}

impl Track {
    fn now(&self) -> f64 {
        let moved = if self.playing { self.at.elapsed().as_secs_f64() * self.rate } else { 0. };
        let p = (self.position + moved).max(0.);
        if self.length > 0. {
            p.min(self.length)
        } else {
            p
        }
    }
}

pub enum Event {
    Track(Option<Track>),
    Bars(Vec<f32>),
}

fn parse(line: &str, last: &Option<Track>) -> Option<Track> {
    let v: serde_json::Value = serde_json::from_str(line).ok()?;
    let s = |k: &str| v[k].as_str().unwrap_or_default().to_owned();
    let title = s("title");
    if title.is_empty() {
        return None;
    }
    let b = |k: &str| v[k].as_bool().unwrap_or(false);
    let n = |k: &str| v[k].as_i64().unwrap_or(-1);
    let art_path = s("art");
    let art = match last {
        Some(t) if t.art_path == art_path => t.art.clone(),
        _ if art_path.is_empty() => None,
        _ => Pixmap::load_png(&art_path).ok().map(Arc::new),
    };
    Some(Track {
        app: s("app"),
        title,
        artist: s("artist"),
        album: s("album"),
        art,
        art_path,
        color: v["color"].as_array().filter(|c| c.len() == 3).map(|c| {
            let at = |i: usize| c[i].as_u64().unwrap_or(0).min(255) as u8;
            [at(0), at(1), at(2)]
        }),
        playing: b("playing"),
        length: n("length").max(0) as f64 / 1e6,
        position: n("position").max(0) as f64 / 1e6,
        rate: n("rate").max(0) as f64 / 100.,
        at: Instant::now(),
        can_toggle: b("toggle"),
        can_next: b("next"),
        can_prev: b("prev"),
        can_seek: b("seek"),
        shuffle: (n("shuffle") >= 0).then(|| n("shuffle") == 1),
        repeat: (n("loop") >= 0).then(|| n("loop") as u8),
        players: n("players").max(0) as u32,
    })
}

/// The running lnome-media; dropping this ends it (its input closes).
struct Helper {
    input: Arc<Mutex<Option<ChildStdin>>>,
    stop: Arc<AtomicBool>,
    /// What it was last told of the visualiser, told again if it had to be started anew.
    bars: Arc<Mutex<String>>,
}

impl Helper {
    fn start(tx: channel::Sender<Event>) -> Self {
        let me = Self {
            input: Arc::default(),
            stop: Arc::default(),
            bars: Arc::new(Mutex::new("bars 0 0\n".to_owned())),
        };
        let (input, stop, bars) = (me.input.clone(), me.stop.clone(), me.bars.clone());
        let run = move || {
            let mut failed = 0;
            while !stop.load(Ordering::SeqCst) && failed < 5 {
                let started = Instant::now();
                match spawn() {
                    Ok(mut child) => {
                        {
                            let mut slot = input.lock().unwrap_or_else(|e| e.into_inner());
                            *slot = child.stdin.take();
                            if stop.load(Ordering::SeqCst) {
                                *slot = None;
                            } else if let Some(i) = slot.as_mut() {
                                let _ = i.write_all(bars.lock().unwrap_or_else(|e| e.into_inner()).as_bytes());
                            }
                        }
                        read(&mut child, &tx);
                        let _ = child.wait();
                    }
                    Err(err) => warn!("lnome-media: {err}"),
                }
                if stop.load(Ordering::SeqCst) {
                    break;
                }
                let _ = tx.send(Event::Track(None));
                failed = if started.elapsed() > Duration::from_secs(60) { 1 } else { failed + 1 };
                std::thread::sleep(Duration::from_secs(2));
            }
        };
        if let Err(err) = std::thread::Builder::new().name("media".into()).spawn(run) {
            warn!("media thread: {err}");
        }
        me
    }

    fn send(&self, line: &str) {
        if let Some(i) = self.input.lock().unwrap_or_else(|e| e.into_inner()).as_mut() {
            let _ = i.write_all(line.as_bytes());
        }
    }
}

impl Drop for Helper {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::SeqCst);
        *self.input.lock().unwrap_or_else(|e| e.into_inner()) = None;
    }
}

/// One of lnome's own programs: next to this one.
pub fn own_program(name: &str) -> std::path::PathBuf {
    std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.join(name)))
        .filter(|p| p.is_file())
        .unwrap_or_else(|| name.into())
}

fn spawn() -> std::io::Result<Child> {
    let program = std::env::var_os("LNOME_MEDIA").map_or_else(|| own_program("lnome-media"), Into::into);
    Command::new(program).stdin(Stdio::piped()).stdout(Stdio::piped()).spawn()
}

fn read(child: &mut Child, tx: &channel::Sender<Event>) {
    let Some(out) = child.stdout.take() else { return };
    let mut last = None;
    for line in BufReader::new(out).lines().map_while(Result::ok) {
        let event = if let Some(hex) = line.strip_prefix('=') {
            let digit = |b: u8| (b as char).to_digit(16).unwrap_or(0);
            Event::Bars(hex.as_bytes().chunks_exact(2).map(|c| (digit(c[0]) * 16 + digit(c[1])) as f32 / 255.).collect())
        } else {
            last = parse(&line, &last);
            Event::Track(last.clone())
        };
        if tx.send(event).is_err() {
            break;
        }
    }
}

// ---- the state -----------------------------------------------------------------------------------

/// Buttons of the player, wherever it's shown.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Btn {
    Toggle,
    Prev,
    Next,
    Shuffle,
    Repeat,
    Seek,
    /// The cover: the player's window.
    Raise,
    /// The player's name, when there are several: the next one.
    Player,
}

pub struct Media {
    tx: channel::Sender<Event>,
    helper: Option<Helper>,
    pub cfg: Config,
    pub track: Option<Track>,
    pub bars: Vec<f32>,
    /// The visualiser's frames a second now (0: off).
    fps: u32,
    pub panel: Panel,
}

impl Media {
    pub fn new(tx: channel::Sender<Event>, cfg: Config) -> Self {
        Self {
            tx,
            helper: None,
            cfg,
            track: None,
            bars: vec![0.; BARS],
            fps: 0,
            panel: Panel::new(),
        }
    }

    /// Runs lnome-media if it's needed (`on`), stops it if not.
    pub fn run(&mut self, on: bool) {
        if on && self.helper.is_none() {
            info!("now playing: on");
            self.helper = Some(Helper::start(self.tx.clone()));
        } else if !on && self.helper.take().is_some() {
            info!("now playing: off");
            self.track = None;
            self.fps = 0;
        }
    }

    pub fn running(&self) -> bool {
        self.helper.is_some()
    }

    /// The visualiser on or off. Off, nothing listens to the sound.
    pub fn set_bars(&mut self, on: bool) {
        let fps = if on && self.cfg.look != Look::Off { self.cfg.fps } else { 0 };
        let Some(helper) = &self.helper else { return };
        if fps != self.fps {
            self.fps = fps;
            let line = format!("bars {fps} {}\n", if fps > 0 { BARS } else { 0 });
            line.clone_into(&mut helper.bars.lock().unwrap_or_else(|e| e.into_inner()));
            helper.send(&line);
            if fps == 0 {
                self.bars.fill(0.);
            }
        }
    }

    pub fn playing(&self) -> bool {
        self.track.as_ref().is_some_and(|t| t.playing)
    }

    /// `at`: where along it (0..1), for `Seek`.
    pub fn press(&mut self, btn: Btn, at: f32) {
        let (Some(helper), Some(track)) = (&self.helper, &mut self.track) else { return };
        helper.send(&match btn {
            Btn::Toggle => "toggle\n".to_owned(),
            Btn::Prev => "prev\n".to_owned(),
            Btn::Next => "next\n".to_owned(),
            Btn::Shuffle => "shuffle\n".to_owned(),
            Btn::Repeat => "loop\n".to_owned(),
            Btn::Raise => "raise\n".to_owned(),
            Btn::Player => "player\n".to_owned(),
            Btn::Seek => {
                track.position = track.length * at.clamp(0., 1.) as f64;
                track.at = Instant::now();
                format!("seek {}\n", (track.position * 1e6) as i64)
            }
        });
    }

    pub fn color(&self) -> [u8; 4] {
        let ink = style::ink();
        let [r, g, b] = match self.cfg.tint {
            Tint::Text => return ink,
            Tint::Accent => theme::get().accent,
            Tint::Cover => self.track.as_ref().and_then(|t| t.color).unwrap_or(theme::get().accent),
        };
        // On light pills a darker shade of it.
        let dark_ink = ink[0] as u32 + (ink[1] as u32) + (ink[2] as u32) < 380;
        let k = if dark_ink { 0.62 } else { 1. };
        [(r as f32 * k) as u8, (g as f32 * k) as u8, (b as f32 * k) as u8, 255]
    }

    /// What the top bar's pill shows; `None`: no pill.
    pub fn pill(&self) -> Option<&Track> {
        self.track.as_ref().filter(|t| self.cfg.pill && (t.playing || self.cfg.pill_paused || self.panel.open.is_some()))
    }
}

// ---- drawing -------------------------------------------------------------------------------------

/// `t` in at most `max_w`, with an ellipsis if it's longer.
pub fn fit(t: &str, size: f32, rgba: [u8; 4], bold: bool, s: f32, max_w: f32) -> Option<std::rc::Rc<text::Line>> {
    // Titles come from anywhere: no line breaks, and not the whole of a very long one.
    let t: String = t.chars().take(200).map(|c| if c.is_control() { ' ' } else { c }).collect();
    let whole = text::cached(&t, size, rgba, bold, s)?;
    if whole.width <= max_w {
        return Some(whole);
    }
    let chars: Vec<char> = t.chars().collect();
    let mut n = ((chars.len() as f32 * max_w / whole.width) as usize).clamp(1, chars.len());
    loop {
        let cut = format!("{}…", chars[..n].iter().collect::<String>().trim_end());
        let line = text::cached(&cut, size, rgba, bold, s)?;
        if line.width <= max_w || n <= 1 {
            return Some(line);
        }
        n -= 1 + n / 24;
    }
}

fn blit(pm: &mut Pixmap, src: &Pixmap, x: f32, y: f32, s: f32, opacity: f32) {
    let p = PixmapPaint { opacity, ..Default::default() };
    pm.draw_pixmap((x * s).round() as i32, (y * s).round() as i32, src.as_ref(), &p, Transform::identity(), None);
}

/// The cover, or a note on a plain square, with rounded corners.
pub fn draw_art(pm: &mut Pixmap, track: &Track, icons: &mut IconCache, s: f32, r: Rect, radius: f32, opacity: f32) {
    let t = Transform::from_scale(s, s);
    let path = rounded_rect(r, radius);
    match &track.art {
        Some(art) => {
            let Some(mut mask) = Mask::new(pm.width(), pm.height()) else { return };
            mask.fill_path(&path, FillRule::Winding, true, t);
            let k = r.width() / art.width() as f32;
            let p = PixmapPaint { opacity, quality: FilterQuality::Bicubic, ..Default::default() };
            // Small ones from a picture averaged down first: bicubic alone would alias.
            let small = small_art(art, (r.width() * s) as u32);
            let (src, k) = match &small {
                Some(m) => (m.as_ref(), r.width() / m.width() as f32),
                None => (art.as_ref().as_ref(), k),
            };
            pm.draw_pixmap(0, 0, src, &p, Transform::from_row(k * s, 0., 0., k * s, r.left() * s, r.top() * s), Some(&mask));
        }
        None => {
            pm.fill_path(&path, &paint(style::ink_tint((30. * opacity) as u8)), FillRule::Winding, t, None);
            let size = (r.width() * 0.5).round();
            if let Some(ic) = icons.get_symbolic_tinted("audio-x-generic-symbolic", (size * s) as u32, style::ink()) {
                blit(pm, ic, r.left() + (r.width() - size) / 2., r.top() + (r.height() - size) / 2., s, 0.5 * opacity);
            }
        }
    }
}

thread_local! {
    static SMALL: std::cell::RefCell<Option<(usize, u32, Pixmap)>> = const { std::cell::RefCell::new(None) };
}

/// `art` averaged down to no less than `px` across; `None` if it's about that size already.
fn small_art(art: &Arc<Pixmap>, px: u32) -> Option<Pixmap> {
    let f = art.width() / px.max(1);
    if f < 2 {
        return None;
    }
    let id = Arc::as_ptr(art) as usize;
    SMALL.with(|c| {
        let mut c = c.borrow_mut();
        if let Some((i, g, pm)) = &*c {
            if (*i, *g) == (id, f) {
                return Some(pm.clone());
            }
        }
        let n = art.width() / f;
        let mut out = Pixmap::new(n, art.height() / f)?;
        let (src, stride) = (art.data(), art.width() as usize * 4);
        let f_ = f as usize;
        for (i, px) in out.data_mut().chunks_exact_mut(4).enumerate() {
            let (x, y) = (i % n as usize * f_, i / n as usize * f_);
            let mut acc = [0u32; 4];
            for dy in 0..f_ {
                for dx in 0..f_ {
                    let o = (y + dy) * stride + (x + dx) * 4;
                    for (a, v) in acc.iter_mut().zip(&src[o..o + 4]) {
                        *a += *v as u32;
                    }
                }
            }
            for (p, a) in px.iter_mut().zip(acc) {
                *p = (a / (f * f)) as u8;
            }
        }
        // Only the pill's: it's drawn again and again; the panels' sizes change while they open.
        if px < 64 {
            *c = Some((id, f, out.clone()));
        }
        Some(out)
    })
}

/// The visualiser in `r`. `n`: how many bars.
pub fn draw_bars(pm: &mut PixmapMut, s: f32, r: Rect, bars: &[f32], n: usize, look: Look, rgba: [u8; 4]) {
    if bars.is_empty() || n == 0 || look == Look::Off {
        return;
    }
    let t = Transform::from_scale(s, s);
    let color = |a: f32| paint(Color::from_rgba8(rgba[0], rgba[1], rgba[2], (rgba[3] as f32 * a) as u8));
    let value = |i: usize| {
        let (a, b) = (i * bars.len() / n, ((i + 1) * bars.len() / n).max(i * bars.len() / n + 1));
        bars[a..b.min(bars.len())].iter().copied().fold(0f32, f32::max)
    };
    let step = r.width() / n as f32;
    let w = (step * 0.62).max(1.);
    match look {
        Look::Bars | Look::Mirror => {
            let mut pb = PathBuilder::new();
            for i in 0..n {
                let h = (r.height() * value(i)).max(w.min(r.height()));
                let y = if look == Look::Bars { r.bottom() - h } else { r.top() + (r.height() - h) / 2. };
                if let Some(b) = Rect::from_xywh(r.left() + step * i as f32 + (step - w) / 2., y, w, h) {
                    pb.push_path(&rounded_rect(b, w / 2.));
                }
            }
            if let Some(p) = pb.finish() {
                pm.fill_path(&p, &color(0.92), FillRule::Winding, t, None);
            }
        }
        Look::Dots => {
            let rows = ((r.height() / step).floor() as usize).max(2);
            let cell = r.height() / rows as f32;
            let d = w.min(cell * 0.7);
            let (mut lit, mut dim) = (PathBuilder::new(), PathBuilder::new());
            for i in 0..n {
                let on = ((value(i) * rows as f32).round() as usize).max(1);
                for k in 0..rows {
                    let x = r.left() + step * (i as f32 + 0.5);
                    let y = r.bottom() - cell * (k as f32 + 0.5);
                    if k < on {
                        lit.push_circle(x, y, d / 2.);
                    } else {
                        dim.push_circle(x, y, d / 2.);
                    }
                }
            }
            if let Some(p) = dim.finish() {
                pm.fill_path(&p, &color(0.14), FillRule::Winding, t, None);
            }
            if let Some(p) = lit.finish() {
                pm.fill_path(&p, &color(0.95), FillRule::Winding, t, None);
            }
        }
        Look::Wave => {
            let mut line = PathBuilder::new();
            let at = |i: usize| {
                let v = value(i.min(n - 1));
                (r.left() + r.width() * i as f32 / (n - 1).max(1) as f32, r.bottom() - 1.5 - (r.height() - 3.) * v)
            };
            let (x0, y0) = at(0);
            line.move_to(x0, y0);
            for i in 1..n {
                let ((px, py), (x, y)) = (at(i - 1), at(i));
                let mx = (px + x) / 2.;
                line.cubic_to(mx, py, mx, y, x, y);
            }
            let Some(top) = line.finish() else { return };
            let mut area = PathBuilder::new();
            area.push_path(&top);
            area.line_to(r.right(), r.bottom());
            area.line_to(r.left(), r.bottom());
            area.close();
            if let Some(p) = area.finish() {
                pm.fill_path(&p, &color(0.28), FillRule::Winding, t, None);
            }
            let stroke = Stroke { width: 2., ..Default::default() };
            pm.stroke_path(&top, &color(0.95), &stroke, t, None);
        }
        Look::Off => {}
    }
}

/// Where things of a drawn player are.
#[derive(Default)]
pub struct Drawn {
    pub hits: Vec<(Rect, Btn)>,
    /// The visualiser's place (drawn by `draw_bars`, on its own, every frame).
    pub bars: Option<Rect>,
}

fn clock(secs: f64) -> String {
    let t = secs.max(0.) as u64;
    if t >= 3600 {
        format!("{}:{:02}:{:02}", t / 3600, t / 60 % 60, t % 60)
    } else {
        format!("{}:{:02}", t / 60, t % 60)
    }
}

/// Height of the notification menu's section.
pub fn side_height(look: Look) -> f32 {
    SIDE_ART + 12. + 22. + 19. + 8. + if look == Look::Off { 0. } else { 46. } + 30. + 48. + 4.
}

fn panel_height(look: Look) -> f32 {
    PAD + ART + 12. + if look == Look::Off { 0. } else { 52. } + 30. + 48. + 8.
}

impl Media {
    /// The player in the notification menu: the cover over the rest.
    pub fn draw_side(&self, pm: &mut Pixmap, icons: &mut IconCache, s: f32, r: Rect, hover: Option<Btn>) -> Drawn {
        let mut d = Drawn::default();
        let Some(t) = &self.track else {
            if let Some(l) = text::cached("Nothing is playing", 14., style::ink_dim(), false, s) {
                blit(pm, &l.pixmap, r.left() + (r.width() - l.width) / 2., r.top() + r.height() / 2. - 10., s, 1.);
            }
            return d;
        };
        let w = r.width();
        let mut y = r.top();
        let art = Rect::from_xywh(r.left() + (w - SIDE_ART) / 2., y, SIDE_ART, SIDE_ART).unwrap();
        draw_art(pm, t, icons, s, art, 14., 1.);
        d.hits.push((art, Btn::Raise));
        y += SIDE_ART + 12.;
        if let Some(l) = fit(&t.title, 15., style::ink(), true, s, w) {
            blit(pm, &l.pixmap, r.left() + (w - l.width) / 2., y, s, 1.);
        }
        y += 22.;
        let by = if t.artist.is_empty() { &t.app } else { &t.artist };
        if let Some(l) = fit(by, 13., style::ink_soft(), false, s, w) {
            blit(pm, &l.pixmap, r.left() + (w - l.width) / 2., y, s, 1.);
        }
        y += 19. + 8.;
        if self.cfg.look != Look::Off {
            d.bars = Rect::from_xywh(r.left() + 6., y, w - 12., 38.);
            y += 46.;
        }
        self.controls(pm, icons, s, t, (r.left(), y, w), hover, &mut d);
        d
    }

    /// The pill's panel, without the cover (it grows out of the pill's).
    fn draw_panel(&self, pm: &mut Pixmap, icons: &mut IconCache, s: f32, t: &Track, hover: Option<Btn>) -> Drawn {
        let mut d = Drawn::default();
        let x = PAD + ART + 14.;
        let w = PANEL_W - x - PAD;
        let mut y = PAD + 6.;
        if let Some(l) = fit(&t.title, 17., style::ink(), true, s, w) {
            blit(pm, &l.pixmap, x, y, s, 1.);
        }
        y += 27.;
        if let Some(l) = fit(&t.artist, 14., style::ink_soft(), false, s, w) {
            blit(pm, &l.pixmap, x, y, s, 1.);
        }
        y += 21.;
        if let Some(l) = fit(&t.album, 13., style::ink_dim(), false, s, w) {
            blit(pm, &l.pixmap, x, y, s, 1.);
        }
        // The player's name, low; several: it's a button to the next one.
        let many = t.players > 1;
        let name = if many { format!("{}  ›", t.app) } else { t.app.clone() };
        let rgba = if many && hover == Some(Btn::Player) { style::ink() } else { style::ink_dim() };
        if let Some(l) = fit(&name, 12., rgba, false, s, w - 18.) {
            let ny = PAD + ART - 22.;
            if many {
                let r = Rect::from_xywh(x - 1., ny - 2., l.width + 18., 22.).unwrap();
                let a = if hover == Some(Btn::Player) { 44 } else { 22 };
                pm.fill_path(&rounded_rect(r, 11.), &paint(style::ink_tint(a)), FillRule::Winding, Transform::from_scale(s, s), None);
                d.hits.push((r, Btn::Player));
                blit(pm, &l.pixmap, x + 8., ny, s, 1.);
            } else {
                blit(pm, &l.pixmap, x, ny + 2., s, 1.);
            }
        }
        d.hits.push((Rect::from_xywh(PAD, PAD, ART, ART).unwrap(), Btn::Raise));
        y = PAD + ART + 12.;
        if self.cfg.look != Look::Off {
            d.bars = Rect::from_xywh(PAD, y, PANEL_W - 2. * PAD, 42.);
            y += 52.;
        }
        self.controls(pm, icons, s, t, (PAD, y, PANEL_W - 2. * PAD), hover, &mut d);
        d
    }

    /// Where the song is, and the buttons; 78 px high.
    #[allow(clippy::too_many_arguments)]
    fn controls(
        &self,
        pm: &mut Pixmap,
        icons: &mut IconCache,
        s: f32,
        t: &Track,
        (x, y, w): (f32, f32, f32),
        hover: Option<Btn>,
        d: &mut Drawn,
    ) {
        let tr = Transform::from_scale(s, s);
        let rgba = self.color();
        let fill = Color::from_rgba8(rgba[0], rgba[1], rgba[2], 255);
        let now = t.now();
        if t.length > 0. {
            let h = if hover == Some(Btn::Seek) { 6. } else { 4. };
            let ly = y + 5. - h / 2.;
            let k = (now / t.length) as f32;
            let track = Rect::from_xywh(x, ly, w, h).unwrap();
            pm.fill_path(&rounded_rect(track, h / 2.), &paint(style::ink_tint(40)), FillRule::Winding, tr, None);
            if let Some(done) = Rect::from_xywh(x, ly, (w * k).max(h), h) {
                pm.fill_path(&rounded_rect(done, h / 2.), &paint(fill), FillRule::Winding, tr, None);
            }
            if let (Btn::Seek, true, Some(c)) =
                (hover.unwrap_or(Btn::Raise), t.can_seek, PathBuilder::from_circle(x + (w * k).max(h / 2.), y + 5., 6.))
            {
                pm.fill_path(&c, &paint(fill), FillRule::Winding, tr, None);
            }
            if t.can_seek {
                d.hits.push((Rect::from_xywh(x, y - 4., w, 18.).unwrap(), Btn::Seek));
            }
            if let Some(l) = text::cached(&clock(t.length), 11., style::ink_dim(), false, s) {
                blit(pm, &l.pixmap, x + w - l.width, y + 12., s, 1.);
            }
        }
        if t.length > 0. || now > 0. {
            if let Some(l) = text::cached(&clock(now), 11., style::ink_dim(), false, s) {
                blit(pm, &l.pixmap, x, y + 12., s, 1.);
            }
        }
        let cy = y + 30. + 20.;
        let mid = x + w / 2.;
        let mut button = |pm: &mut Pixmap, btn: Btn, icon: &str, cx: f32, size: f32, on: bool, can: bool| {
            let round = size / 2. + 9.;
            let hovered = hover == Some(btn) && can;
            if btn == Btn::Toggle {
                let c = PathBuilder::from_circle(cx, cy, if hovered { 21. } else { 20. }).unwrap();
                pm.fill_path(&c, &paint(fill), FillRule::Winding, tr, None);
            } else if hovered {
                let c = PathBuilder::from_circle(cx, cy, round).unwrap();
                pm.fill_path(&c, &paint(style::ink_tint(34)), FillRule::Winding, tr, None);
            }
            let ink = if btn == Btn::Toggle {
                let lum = 0.3 * rgba[0] as f32 + 0.59 * rgba[1] as f32 + 0.11 * rgba[2] as f32;
                if lum > 140. {
                    [22, 22, 26, 255]
                } else {
                    [255, 255, 255, 255]
                }
            } else if on {
                rgba
            } else {
                style::ink()
            };
            if let Some(ic) = icons.get_symbolic_tinted(icon, (size * s).round() as u32, ink) {
                blit(pm, ic, cx - size / 2., cy - size / 2., s, if can { 1. } else { 0.3 });
            }
            if can {
                d.hits.push((Rect::from_xywh(cx - 19., cy - 19., 38., 38.).unwrap(), btn));
            }
        };
        let gap = (w / 5.4).min(58.);
        let play = if t.playing { "media-playback-pause-symbolic" } else { "media-playback-start-symbolic" };
        button(pm, Btn::Toggle, play, mid, 18., false, t.can_toggle);
        button(pm, Btn::Prev, "media-skip-backward-symbolic", mid - gap, 18., false, t.can_prev);
        button(pm, Btn::Next, "media-skip-forward-symbolic", mid + gap, 18., false, t.can_next);
        if let Some(on) = t.shuffle {
            button(pm, Btn::Shuffle, "lnome-shuffle-symbolic", mid - 2. * gap, 16., on, true);
        }
        if let Some(mode) = t.repeat {
            let icon = if mode == 1 { "lnome-repeat-one-symbolic" } else { "lnome-repeat-symbolic" };
            button(pm, Btn::Repeat, icon, mid + 2. * gap, 16., mode > 0, true);
        }
    }
}

// ---- the pill's panel ----------------------------------------------------------------------------

pub struct PanelOpen {
    pub popup: Popup,
    pub configured: bool,
    pub frame_pending: bool,
    pub dirty: bool,
    pill_w: f32,
    /// The last frame without the visualiser, which is drawn over it (nothing else moves).
    pub still: Option<Pixmap>,
    pub bars: Option<Rect>,
}

/// The pill's height: the panel starts as the pill.
const PILL_H: f32 = 28.;
/// The cover in the pill: its size and distance from the pill's edge.
pub const PILL_ART: f32 = 20.;
pub const PILL_ART_X: f32 = 5.;

pub struct Panel {
    pub open: Option<PanelOpen>,
    epoch: u64,
    p: f32,
    target: f32,
    last_tick: Option<Instant>,
    hover: Option<Btn>,
    pressed: Option<Btn>,
    hits: Vec<(Rect, Btn)>,
}

impl Panel {
    fn new() -> Self {
        Self { open: None, epoch: 0, p: 0., target: 0., last_tick: None, hover: None, pressed: None, hits: Vec::new() }
    }

    pub fn size(pill_w: f32, look: Look) -> (i32, i32) {
        (PANEL_W.max(pill_w).ceil() as i32, panel_height(look).ceil() as i32)
    }

    pub fn begin(&mut self, popup: Popup, pill_w: f32) {
        self.epoch += 1;
        self.open =
            Some(PanelOpen { popup, configured: false, frame_pending: false, dirty: false, pill_w, still: None, bars: None });
        (self.p, self.target) = (0., 1.);
        self.last_tick = None;
        self.hover = None;
        self.pressed = None;
    }

    pub fn is_shown(&self) -> bool {
        self.open.is_some() && self.target > 0.
    }

    pub fn epoch(&self) -> u64 {
        self.epoch
    }

    pub fn close(&mut self) {
        self.target = 0.;
        self.hover = None;
    }

    pub fn destroyed(&mut self) {
        self.open = None;
        self.p = 0.;
    }

    pub fn animating(&self) -> bool {
        self.p != self.target
    }

    /// Returns true once it's back in the pill.
    pub fn tick(&mut self) -> bool {
        let now = Instant::now();
        let dt = self.last_tick.map_or(1. / 60., |t| (now - t).as_secs_f32()).clamp(0.001, 0.05);
        self.last_tick = Some(now);
        let step = dt / OPEN_SECS;
        self.p = if self.p < self.target { (self.p + step).min(self.target) } else { (self.p - step).max(self.target) };
        if !self.animating() {
            self.last_tick = None;
        }
        self.target == 0. && self.p == 0.
    }

    fn hit(&self, x: f64, y: f64) -> Option<(Btn, f32)> {
        hit(&self.hits, x, y)
    }

    /// Whether it needs drawing.
    pub fn motion(&mut self, x: f64, y: f64) -> bool {
        let hover = self.hit(x, y).map(|(b, _)| b);
        std::mem::replace(&mut self.hover, hover) != hover
    }

    pub fn leave(&mut self) -> bool {
        self.pressed = None;
        self.hover.take().is_some()
    }

    pub fn press(&mut self, x: f64, y: f64) {
        self.pressed = self.hit(x, y).map(|(b, _)| b);
    }

    pub fn release(&mut self, x: f64, y: f64) -> Option<(Btn, f32)> {
        let pressed = self.pressed.take();
        self.hit(x, y).filter(|(b, _)| Some(*b) == pressed)
    }
}

/// The button at a point, and how far along it that is.
pub fn hit(hits: &[(Rect, Btn)], x: f64, y: f64) -> Option<(Btn, f32)> {
    let (x, y) = (x as f32, y as f32);
    hits.iter()
        .find(|(r, _)| x >= r.left() && x <= r.right() && y >= r.top() && y <= r.bottom())
        .map(|(r, b)| (*b, (x - r.left()) / r.width()))
}

impl Media {
    /// One frame of the panel growing out of the pill (or standing), and its outline. `pill`: the
    /// pill's contents but for the cover.
    pub fn draw_open(&mut self, icons: &mut IconCache, scale: u32, pill: Option<Pixmap>) -> Option<(Pixmap, Rect)> {
        let pill_w = self.panel.open.as_ref()?.pill_w;
        let s = scale as f32;
        let (w, h) = Panel::size(pill_w, self.cfg.look);
        let (w, h) = (w as f32, h as f32);
        let mut pm = Pixmap::new((w * s) as u32, (h * s) as u32)?;
        let t = Transform::from_scale(s, s);
        let e = 1. - (1. - self.panel.p).powi(3);
        let l = |a: f32, b: f32| a + (b - a) * e;
        let full = Rect::from_xywh(0., 0., w, h)?;
        let outline = Rect::from_xywh(0., 0., l(pill_w, w), l(PILL_H, h))?;
        let radius = l(PILL_H / 2., 22.);
        let path = rounded_rect(outline, radius);
        style::popup(&mut pm, t, full, outline, radius);

        let alpha = ((e - 0.35) / 0.65).clamp(0., 1.);
        self.panel.hits.clear();
        let mut bars = None;
        if let Some(track) = &self.track {
            if alpha > 0. {
                let mut body = Pixmap::new(pm.width(), pm.height())?;
                let d = self.draw_panel(&mut body, icons, s, track, self.panel.hover);
                let mut mask = Mask::new(pm.width(), pm.height())?;
                mask.fill_path(&path, FillRule::Winding, true, t);
                let p = PixmapPaint { opacity: alpha, ..Default::default() };
                pm.draw_pixmap(0, 0, body.as_ref(), &p, Transform::identity(), Some(&mask));
                if self.panel.target > 0. && alpha > 0.3 {
                    self.panel.hits = d.hits;
                }
                if e >= 1. {
                    bars = d.bars;
                }
            }
            if let Some(p) = pill.filter(|_| e < 0.5) {
                blit(&mut pm, &p, 0., 0., s, 1. - 2. * e);
            }
            let inset = (PILL_H - PILL_ART) / 2.;
            let side = l(PILL_ART, ART);
            let art = Rect::from_xywh(l(PILL_ART_X, PAD), l(inset, PAD), side, side)?;
            draw_art(&mut pm, track, icons, s, art, l(5., 12.), 1.);
        } else if alpha > 0. {
            if let Some(line) = text::cached("Nothing is playing", 14., style::ink_dim(), false, s) {
                blit(&mut pm, &line.pixmap, (w - line.width) / 2., h / 2. - 10., s, alpha);
            }
        }
        if alpha > 0. {
            let stroke = Stroke { width: 1., ..Default::default() };
            pm.stroke_path(&path, &paint(style::ink_tint((18. * alpha) as u8)), &stroke, t, None);
        }
        let open = self.panel.open.as_mut()?;
        open.bars = bars;
        open.still = (e >= 1.).then(|| pm.clone());
        Some((pm, outline))
    }

    pub fn bars_into(&self, pm: &mut PixmapMut, s: f32, r: Rect) {
        draw_bars(pm, s, r, &self.bars, BARS, self.cfg.look, self.color());
    }

    /// The pill's.
    pub fn small_bars_into(&self, pm: &mut PixmapMut, s: f32, r: Rect) {
        draw_bars(pm, s, r, &self.bars, 8, self.cfg.look, self.color());
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_a_song() {
        let t = parse(
            r#"{"app":"P","title":"T \"q\"","artist":"A","album":"","art":"","color":[1,2,300],"playing":true,"length":60000000,"position":59900000,"rate":100,"toggle":true,"next":false,"prev":true,"seek":true,"shuffle":-1,"loop":2,"players":1}"#,
            &None,
        )
        .unwrap();
        assert_eq!((t.title.as_str(), t.length, t.shuffle, t.repeat), ("T \"q\"", 60., None, Some(2)));
        assert_eq!(t.color, Some([1, 2, 255]));
        assert!(t.now() >= 59.9 && t.now() <= 60.);
        assert!(parse("{}", &None).is_none());
        assert_eq!(clock(3725.), "1:02:05");
        assert_eq!(clock(65.9), "1:05");
    }

    #[test]
    fn long_titles_fit() {
        let l = fit(&"Wide words ".repeat(30), 13., [255; 4], false, 1., 180.).unwrap();
        assert!(l.width <= 180. && l.width > 120., "{}", l.width);
    }
}
