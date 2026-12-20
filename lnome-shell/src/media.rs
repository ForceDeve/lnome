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
    /// Around the cover (in the pill: bars).
    Ring,
    Off,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Tint {
    Cover,
    Accent,
    Text,
}

/// How the cover is shown.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Cover {
    Square,
    Round,
    /// A record with the cover in the middle, turning.
    Record,
    None,
}

/// Names too long for their place.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Long {
    Cut,
    /// They slide under the pointer (and in what's opened).
    Hover,
    Always,
}

/// What the wheel does over the pill.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Wheel {
    Volume,
    System,
    Song,
    Nothing,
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
    pub pill_cover: Cover,
    pub wheel: Wheel,
    pub long: Long,
    pub cover: Cover,
    /// The panel: the cover above the rest, not beside it.
    pub tall: bool,
    /// The player's volume in it.
    pub volume: bool,
    pub browsers: bool,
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
                Some("ring") => Look::Ring,
                Some("off") => Look::Off,
                _ => Look::Bars,
            },
            tint: match get("visualiser-colour") {
                Some("accent") => Tint::Accent,
                Some("text") => Tint::Text,
                _ => Tint::Cover,
            },
            fps: if get("visualiser-fps") == Some("60") { 60 } else { 30 },
            pill_cover: match get("pill-cover") {
                Some("record") => Cover::Record,
                Some("none") => Cover::None,
                _ => Cover::Square,
            },
            wheel: match get("pill-wheel") {
                Some("system") => Wheel::System,
                Some("song") => Wheel::Song,
                Some("nothing") => Wheel::Nothing,
                _ => Wheel::Volume,
            },
            long: match get("long-names") {
                Some("cut") => Long::Cut,
                Some("always") => Long::Always,
                _ => Long::Hover,
            },
            cover: if get("cover") == Some("record") { Cover::Record } else { Cover::Square },
            tall: get("layout") == Some("tall"),
            volume: b("volume", true),
            browsers: b("browsers", true),
        }
    }

    /// The opened player's cover; the ring goes around a round one.
    fn open_cover(&self) -> Cover {
        if self.look == Look::Ring && self.cover == Cover::Square {
            Cover::Round
        } else {
            self.cover
        }
    }

    /// Whether the visualiser has a place of its own under the names.
    fn has_bars(&self) -> bool {
        !matches!(self.look, Look::Off | Look::Ring)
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
    /// The player's own, 0..1, once known.
    pub volume: Option<f32>,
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
    /// The player has no volume to change.
    NoVolume,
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
        volume: (n("volume") >= 0).then(|| n("volume").min(100) as f32 / 100.),
    })
}

/// The running lnome-media; dropping this ends it (its input closes).
struct Helper {
    input: Arc<Mutex<Option<ChildStdin>>>,
    stop: Arc<AtomicBool>,
    /// What it was last told of the visualiser, told again if it had to be started anew.
    bars: Arc<Mutex<String>>,
    browsers: Arc<AtomicBool>,
}

impl Helper {
    fn start(tx: channel::Sender<Event>, browsers: bool) -> Self {
        let me = Self {
            input: Arc::default(),
            stop: Arc::default(),
            bars: Arc::new(Mutex::new("bars 0 0\n".to_owned())),
            browsers: Arc::new(AtomicBool::new(browsers)),
        };
        let (input, stop, bars, browsers) = (me.input.clone(), me.stop.clone(), me.bars.clone(), me.browsers.clone());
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
                                let _ = i.write_all(browsers_line(browsers.load(Ordering::SeqCst)).as_bytes());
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

fn browsers_line(on: bool) -> &'static str {
    if on {
        "browsers 1\n"
    } else {
        "browsers 0\n"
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
        } else if line == "!" {
            Event::NoVolume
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
    Volume,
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
    /// How far the record has turned, in degrees, and when that was.
    angle: f32,
    turned_at: Option<Instant>,
    /// Since when long names slide.
    slide_from: Instant,
    /// The volume last sent, and when: a drag tells every few ms.
    volume_sent: Option<(u32, Instant)>,
    /// The song whose player's volume was asked for.
    level_of: Option<(String, String, bool)>,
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
            angle: 0.,
            turned_at: None,
            slide_from: Instant::now(),
            volume_sent: None,
            level_of: None,
        }
    }

    /// Runs lnome-media if it's needed (`on`), stops it if not.
    pub fn run(&mut self, on: bool) {
        if on && self.helper.is_none() {
            info!("now playing: on");
            self.helper = Some(Helper::start(self.tx.clone(), self.cfg.browsers));
        } else if !on && self.helper.take().is_some() {
            info!("now playing: off");
            self.track = None;
            self.fps = 0;
        }
        if let Some(h) = &self.helper {
            if h.browsers.swap(self.cfg.browsers, Ordering::SeqCst) != self.cfg.browsers {
                h.send(browsers_line(self.cfg.browsers));
            }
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
            Btn::Volume => {
                let to = (at.clamp(0., 1.) * 100.).round() as u32;
                track.volume = Some(to as f32 / 100.);
                self.volume_sent = Some((to, Instant::now()));
                format!("volume ={to}\n")
            }
        });
    }

    /// The volume slider, while it's dragged.
    pub fn drag_volume(&mut self, at: f32) {
        let to = (at.clamp(0., 1.) * 100.).round() as u32;
        match self.volume_sent {
            Some((v, _)) if v == to => {}
            Some((_, t)) if t.elapsed() < Duration::from_millis(40) => {
                if let Some(track) = &mut self.track {
                    track.volume = Some(to as f32 / 100.); // told at the next move, or when let go
                }
            }
            _ => self.press(Btn::Volume, at),
        }
    }

    /// The player's volume a step up or down.
    pub fn nudge_volume(&self, up: bool) {
        if let Some(h) = &self.helper {
            h.send(if up { "volume +5\n" } else { "volume -5\n" });
        }
    }

    /// Finds out the player's volume if it isn't known: something that shows it is open.
    pub fn want_level(&mut self) {
        let (Some(h), Some(t)) = (&self.helper, &self.track) else { return };
        let song = (t.app.clone(), t.title.clone(), t.playing);
        if self.cfg.volume && t.volume.is_none() && self.level_of.as_ref() != Some(&song) {
            h.send("level\n");
            self.level_of = Some(song);
        }
    }

    /// A new song, or its state. Returns whether the volume is another.
    pub fn set_track(&mut self, track: Option<Track>) -> bool {
        let key = |t: &Option<Track>| t.as_ref().map(|t| (t.title.clone(), t.artist.clone()));
        if key(&self.track) != key(&track) {
            self.slide_from = Instant::now();
        }
        let volume = |t: &Option<Track>| t.as_ref().and_then(|t| t.volume);
        let other = volume(&self.track) != volume(&track);
        self.track = track;
        other
    }

    /// Long names start from their beginning.
    pub fn slide_again(&mut self) {
        self.slide_from = Instant::now();
    }

    /// Turns the record by the time since the last call.
    pub fn turn(&mut self) {
        let now = Instant::now();
        if let (Some(at), true) = (self.turned_at, self.playing()) {
            // Half of 33⅓ a minute: calmer.
            self.angle = (self.angle + (now - at).as_secs_f32().min(0.2) * 100.) % 360.;
        }
        self.turned_at = Some(now);
    }

    /// No longer turning; on from here next time.
    pub fn rest(&mut self) {
        self.turned_at = None;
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

/// Titles come from anywhere: no line breaks, and not the whole of a very long one.
fn plain(t: &str) -> String {
    t.chars().take(200).map(|c| if c.is_control() { ' ' } else { c }).collect()
}

/// `t` in at most `max_w`, with an ellipsis if it's longer.
pub fn fit(t: &str, size: f32, rgba: [u8; 4], bold: bool, s: f32, max_w: f32) -> Option<std::rc::Rc<text::Line>> {
    let t = plain(t);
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

/// All of `t`, in one line.
fn whole(t: &str, size: f32, rgba: [u8; 4], bold: bool, s: f32) -> Option<std::rc::Rc<text::Line>> {
    text::cached(&plain(t), size, rgba, bold, s)
}

fn disc(r: Rect, len: f32) -> Disc {
    Disc { x: r.left() + r.width() / 2., y: r.top() + r.height() / 2., r: r.width() / 2., len }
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
                Some(m) => (m.as_ref().as_ref(), r.width() / m.width() as f32),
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
    /// The last cover, averaged down by each factor that was needed.
    static SMALL: std::cell::RefCell<Option<(Arc<Pixmap>, Vec<(u32, std::rc::Rc<Pixmap>)>)>> =
        const { std::cell::RefCell::new(None) };
}

/// `art` averaged down to no less than `px` across; `None` if it's about that size already.
fn small_art(art: &Arc<Pixmap>, px: u32) -> Option<std::rc::Rc<Pixmap>> {
    let f = art.width() / px.max(1);
    if f < 2 {
        return None;
    }
    SMALL.with(|c| {
        let mut c = c.borrow_mut();
        if c.as_ref().is_none_or(|(a, _)| !Arc::ptr_eq(a, art)) {
            *c = Some((art.clone(), Vec::new()));
        }
        let made = &mut c.as_mut()?.1;
        if let Some((_, pm)) = made.iter().find(|(g, _)| *g == f) {
            return Some(pm.clone());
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
        let out = std::rc::Rc::new(out);
        made.push((f, out.clone()));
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
            let at = |i: usize| {
                let v = value(i.min(n - 1));
                (r.left() + r.width() * i as f32 / (n - 1).max(1) as f32, r.bottom() - 1.5 - (r.height() - 3.) * v)
            };
            // The same line twice: alone, and as the top of the area under it.
            let (mut line, mut area) = (PathBuilder::new(), PathBuilder::new());
            let (x0, y0) = at(0);
            for pb in [&mut line, &mut area] {
                pb.move_to(x0, y0);
                for i in 1..n {
                    let ((px, py), (x, y)) = (at(i - 1), at(i));
                    let mx = (px + x) / 2.;
                    pb.cubic_to(mx, py, mx, y, x, y);
                }
            }
            let Some(top) = line.finish() else { return };
            area.line_to(r.right(), r.bottom());
            area.line_to(r.left(), r.bottom());
            area.close();
            if let Some(p) = area.finish() {
                pm.fill_path(&p, &color(0.28), FillRule::Winding, t, None);
            }
            let stroke = Stroke { width: 2., ..Default::default() };
            pm.stroke_path(&top, &color(0.95), &stroke, t, None);
        }
        Look::Ring | Look::Off => {}
    }
}

/// The visualiser as a ring of spokes around `d`.
fn draw_ring(pm: &mut PixmapMut, s: f32, d: Disc, bars: &[f32], rgba: [u8; 4]) {
    if bars.is_empty() {
        return;
    }
    const N: usize = 72;
    let w = (d.r * std::f32::consts::TAU / N as f32 * 0.52).max(1.);
    let mut pb = PathBuilder::new();
    for i in 0..N {
        // The low notes at the bottom, up both sides alike.
        let side = if i <= N / 2 { i } else { N - i };
        let v = bars[(side * (bars.len() - 1)) / (N / 2)];
        let (sin, cos) = (i as f32 / N as f32 * std::f32::consts::TAU).sin_cos();
        let (a, b) = (d.r + 2. + w / 2., d.r + 2.5 + w / 2. + (d.len - 3. - w).max(0.) * v);
        pb.move_to(d.x - sin * a, d.y + cos * a);
        pb.line_to(d.x - sin * b, d.y + cos * b);
    }
    if let Some(p) = pb.finish() {
        let stroke = Stroke { width: w, line_cap: tiny_skia::LineCap::Round, ..Default::default() };
        pm.stroke_path(&p, &paint(Color::from_rgba8(rgba[0], rgba[1], rgba[2], 235)), &stroke, Transform::from_scale(s, s), None);
    }
}

/// A record in `r`, but for its middle.
fn draw_record(pm: &mut Pixmap, s: f32, r: Rect, opacity: f32) {
    let t = Transform::from_scale(s, s);
    let (cx, cy, rad) = (r.left() + r.width() / 2., r.top() + r.height() / 2., r.width() / 2.);
    let black = |v: u8, a: f32| paint(Color::from_rgba8(v, v, v, (a * opacity * 255.) as u8));
    if let Some(c) = PathBuilder::from_circle(cx, cy, rad) {
        pm.fill_path(&c, &black(17, 1.), FillRule::Winding, t, None);
    }
    if rad < 24. {
        return;
    }
    // The light on it, in two wedges.
    let mut pb = PathBuilder::new();
    for start in [-60f32, 120.] {
        pb.move_to(cx, cy);
        for i in 0..=8 {
            let (sin, cos) = (start + i as f32 * 30. / 8.).to_radians().sin_cos();
            pb.line_to(cx + cos * (rad - 1.), cy + sin * (rad - 1.));
        }
        pb.close();
    }
    if let Some(p) = pb.finish() {
        pm.fill_path(&p, &black(255, 0.06), FillRule::Winding, t, None);
    }
    let mut pb = PathBuilder::new();
    let mut g = rad * 0.54;
    while g < rad - 2. {
        pb.push_circle(cx, cy, g);
        g += 2.6;
    }
    if let Some(p) = pb.finish() {
        pm.stroke_path(&p, &black(255, 0.05), &Stroke { width: 0.8, ..Default::default() }, t, None);
    }
}

/// The middle of a record `d`, turned: the cover, with the hole in it.
fn draw_label(pm: &mut PixmapMut, s: f32, d: Disc, track: &Track, angle: f32, rgba: [u8; 4], opacity: f32) {
    let l = d.r * if d.r < 24. { 0.64 } else { 0.5 };
    let (cx, cy) = (d.x * s, d.y * s);
    let Some(path) = PathBuilder::from_circle(cx, cy, l * s) else { return };
    match &track.art {
        Some(art) => {
            let small = small_art(art, (2. * l * s) as u32);
            let src = small.as_ref().map_or(art.as_ref().as_ref(), |m| m.as_ref().as_ref());
            let k = 2. * l * s / src.width() as f32;
            let at = Transform::from_translate(src.width() as f32 / -2., src.height() as f32 / -2.)
                .post_scale(k, k)
                .post_concat(Transform::from_rotate(angle))
                .post_translate(cx, cy);
            let shader = tiny_skia::Pattern::new(src, tiny_skia::SpreadMode::Pad, FilterQuality::Bilinear, opacity, at);
            let p = tiny_skia::Paint { shader, anti_alias: true, ..Default::default() };
            pm.fill_path(&path, &p, FillRule::Winding, Transform::identity(), None);
        }
        None => {
            let c = Color::from_rgba8(rgba[0], rgba[1], rgba[2], (255. * opacity) as u8);
            pm.fill_path(&path, &paint(c), FillRule::Winding, Transform::identity(), None);
        }
    }
    if let Some(hole) = PathBuilder::from_circle(cx, cy, (l * 0.1).max(1.) * s) {
        pm.fill_path(&hole, &paint(Color::from_rgba8(17, 17, 19, (255. * opacity) as u8)), FillRule::Winding, Transform::identity(), None);
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Disc {
    x: f32,
    y: f32,
    r: f32,
    /// How far the ring's spokes reach out of it.
    len: f32,
}

/// A name longer than its place.
#[derive(Clone)]
pub struct Slide {
    r: Rect,
    line: std::rc::Rc<text::Line>,
    opacity: f32,
}

/// The gap between a sliding name's end and its beginning; px a second; how long it rests first.
const SLIDE_GAP: f32 = 44.;
const SLIDE_SPEED: f32 = 32.;
const SLIDE_REST: f32 = 1.6;

impl Slide {
    fn draw(&self, pm: &mut PixmapMut, s: f32, since: f32) {
        let turn = self.line.width + SLIDE_GAP;
        let off = ((since % (SLIDE_REST + turn / SLIDE_SPEED) - SLIDE_REST).max(0.) * SLIDE_SPEED * s).round() as usize;
        let turn = (turn * s).round() as usize;
        let src = &self.line.pixmap;
        let (sw, h) = (src.width() as usize, src.height() as usize);
        let Some(mut part) = Pixmap::new((self.r.width() * s).ceil() as u32, src.height()) else { return };
        let w = part.width() as usize;
        let fade = 12. * s;
        let (from, to) = (src.data(), part.data_mut());
        for x in 0..w {
            let at = (x + off) % turn;
            if at >= sw {
                continue;
            }
            let left = if off > 0 { (x as f32 + 1.) / fade } else { 1. };
            let k = (left.min((w - x) as f32 / fade).min(1.) * 256.) as u32;
            for y in 0..h {
                let (i, o) = ((y * sw + at) * 4, (y * w + x) * 4);
                for c in 0..4 {
                    to[o + c] = (from[i + c] as u32 * k >> 8) as u8;
                }
            }
        }
        let p = PixmapPaint { opacity: self.opacity, ..Default::default() };
        let (x, y) = ((self.r.left() * s).round() as i32, (self.r.top() * s).round() as i32);
        pm.draw_pixmap(x, y, part.as_ref(), &p, Transform::identity(), None);
    }
}

/// What moves in a drawn player. It's drawn over the still rest, on its own, every frame.
#[derive(Default, Clone)]
pub struct Moving {
    pub bars: Option<Rect>,
    /// How many of them; 0: all.
    pub few: usize,
    pub ring: Option<Disc>,
    /// A record: its middle turns.
    pub record: Option<Disc>,
    pub slides: Vec<Slide>,
}

impl Moving {
    pub fn is_empty(&self) -> bool {
        !self.has_sound() && self.record.is_none() && self.slides.is_empty()
    }

    /// Whether it needs the sound listened to.
    pub fn has_sound(&self) -> bool {
        self.bars.is_some() || self.ring.is_some()
    }

    /// Whether it moves by itself, without the sound.
    pub fn runs(&self, playing: bool) -> bool {
        !self.slides.is_empty() || (playing && self.record.is_some())
    }

    pub fn rects(&self) -> Vec<Rect> {
        let disc = |d: &Disc| {
            let r = d.r + d.len;
            Rect::from_xywh(d.x - r, d.y - r, 2. * r, 2. * r)
        };
        let discs = [&self.ring, &self.record].into_iter().flatten().filter_map(disc);
        self.bars.into_iter().chain(discs).chain(self.slides.iter().map(|s| s.r)).collect()
    }
}

/// Where things of a drawn player are.
#[derive(Default)]
pub struct Drawn {
    pub hits: Vec<(Rect, Btn)>,
    pub moving: Moving,
}

fn clock(secs: f64) -> String {
    let t = secs.max(0.) as u64;
    if t >= 3600 {
        format!("{}:{:02}:{:02}", t / 3600, t / 60 % 60, t % 60)
    } else {
        format!("{}:{:02}", t / 60, t % 60)
    }
}

const VOLUME_H: f32 = 28.;

/// Height of the notification menu's section (and of the tall panel's insides).
pub fn side_height(cfg: &Config) -> f32 {
    SIDE_ART + 12. + 22. + 19. + 8. + if cfg.has_bars() { 46. } else { 0. } + 30. + 48. + 4. + if cfg.volume { VOLUME_H } else { 0. }
}

fn panel_size(cfg: &Config) -> (f32, f32) {
    if cfg.tall {
        return (SIDE_W + 2. * PAD, PAD + side_height(cfg) + 6.);
    }
    let h = PAD + ART + 12. + if cfg.has_bars() { 52. } else { 0. } + 30. + 48. + 8. + if cfg.volume { VOLUME_H } else { 0. };
    (PANEL_W, h)
}

impl Media {
    /// The cover's place in an opened player, without what the ring takes.
    fn cover_in(&self, r: Rect) -> (Rect, Option<Disc>) {
        let ring = if self.cfg.look == Look::Ring { r.width() * 0.11 } else { 0. };
        let inner = Rect::from_xywh(r.left() + ring, r.top() + ring, r.width() - 2. * ring, r.height() - 2. * ring).unwrap_or(r);
        (inner, (ring > 0.).then(|| disc(inner, ring)))
    }

    /// The cover in `r`, but for a record's middle.
    #[allow(clippy::too_many_arguments)]
    pub fn draw_cover(pm: &mut Pixmap, t: &Track, icons: &mut IconCache, s: f32, r: Rect, how: Cover, radius: f32, opacity: f32) {
        match how {
            Cover::Square => draw_art(pm, t, icons, s, r, radius, opacity),
            Cover::Round => draw_art(pm, t, icons, s, r, r.width() / 2., opacity),
            Cover::Record => draw_record(pm, s, r, opacity),
            Cover::None => {}
        }
    }

    /// A name in `(x, y, w)`, sliding if it's too long for it.
    #[allow(clippy::too_many_arguments)]
    fn name(
        &self,
        pm: &mut Pixmap,
        moving: &mut Moving,
        t: &str,
        size: f32,
        rgba: [u8; 4],
        bold: bool,
        s: f32,
        (x, y, w): (f32, f32, f32),
        centred: bool,
    ) {
        if self.cfg.long != Long::Cut {
            if let Some((r, line)) = whole(t, size, rgba, bold, s)
                .filter(|l| l.width > w)
                .and_then(|l| Some((Rect::from_xywh(x, y, w, l.height)?, l)))
            {
                moving.slides.push(Slide { r, line, opacity: 1. });
                return;
            }
        }
        if let Some(l) = fit(t, size, rgba, bold, s, w) {
            blit(pm, &l.pixmap, if centred { x + (w - l.width) / 2. } else { x }, y, s, 1.);
        }
    }

    /// The player in the notification menu: the cover over the rest.
    pub fn draw_side(&self, pm: &mut Pixmap, icons: &mut IconCache, s: f32, r: Rect, hover: Option<Btn>) -> Drawn {
        let Some(t) = &self.track else {
            if let Some(l) = text::cached("Nothing is playing", 14., style::ink_dim(), false, s) {
                blit(pm, &l.pixmap, r.left() + (r.width() - l.width) / 2., r.top() + r.height() / 2. - 10., s, 1.);
            }
            return Drawn::default();
        };
        let art = Rect::from_xywh(r.left() + (r.width() - SIDE_ART) / 2., r.top(), SIDE_ART, SIDE_ART).unwrap();
        let how = self.cfg.open_cover();
        Self::draw_cover(pm, t, icons, s, self.cover_in(art).0, how, 14., 1.);
        self.draw_tall(pm, icons, s, t, r, art, hover)
    }

    /// All of the tall one but the cover, which is in `art`.
    #[allow(clippy::too_many_arguments)]
    fn draw_tall(&self, pm: &mut Pixmap, icons: &mut IconCache, s: f32, t: &Track, r: Rect, art: Rect, hover: Option<Btn>) -> Drawn {
        let mut d = Drawn::default();
        self.cover_moving(art, &mut d);
        let (x, w) = (r.left(), r.width());
        let mut y = r.top() + SIDE_ART + 12.;
        self.name(pm, &mut d.moving, &t.title, 15., style::ink(), true, s, (x, y, w), true);
        y += 22.;
        let by = if t.artist.is_empty() { &t.app } else { &t.artist };
        if t.players > 1 {
            // Several players: this one's name after the artist, a button to the next one.
            let rgba = if hover == Some(Btn::Player) { style::ink() } else { style::ink_dim() };
            let app = fit(&format!("{}  ›", t.app), 12., rgba, false, s, w * 0.45);
            let aw = app.as_ref().map_or(0., |l| l.width);
            let by = fit(by, 13., style::ink_soft(), false, s, w - aw - 28.);
            let bw = by.as_ref().map_or(0., |l| l.width);
            let left = x + (w - bw - aw - 26.) / 2.;
            if let Some(l) = &by {
                blit(pm, &l.pixmap, left, y, s, 1.);
            }
            if let Some(l) = &app {
                let chip = Rect::from_xywh(left + bw + 10., y - 2., aw + 16., 22.).unwrap();
                let a = if hover == Some(Btn::Player) { 44 } else { 22 };
                pm.fill_path(&rounded_rect(chip, 11.), &paint(style::ink_tint(a)), FillRule::Winding, Transform::from_scale(s, s), None);
                blit(pm, &l.pixmap, chip.left() + 8., y, s, 1.);
                d.hits.push((chip, Btn::Player));
            }
        } else {
            self.name(pm, &mut d.moving, by, 13., style::ink_soft(), false, s, (x, y, w), true);
        }
        y += 19. + 8.;
        if self.cfg.has_bars() {
            d.moving.bars = Rect::from_xywh(x + 6., y, w - 12., 38.);
            y += 46.;
        }
        self.controls(pm, icons, s, t, (x, y, w), hover, &mut d);
        d
    }

    /// What moves in the cover at `art`, and the button that it is.
    fn cover_moving(&self, art: Rect, d: &mut Drawn) {
        let (inner, ring) = self.cover_in(art);
        d.moving.ring = ring;
        d.moving.record = (self.cfg.open_cover() == Cover::Record).then(|| disc(inner, 0.));
        d.hits.push((art, Btn::Raise));
    }

    /// The pill's panel, without the cover (it grows out of the pill's).
    fn draw_panel(&self, pm: &mut Pixmap, icons: &mut IconCache, s: f32, t: &Track, hover: Option<Btn>) -> Drawn {
        let art = self.panel_art();
        if self.cfg.tall {
            let r = Rect::from_xywh(PAD, PAD, SIDE_W, side_height(&self.cfg)).unwrap();
            return self.draw_tall(pm, icons, s, t, r, art, hover);
        }
        let mut d = Drawn::default();
        let x = PAD + ART + 14.;
        let w = PANEL_W - x - PAD;
        let mut y = PAD + 6.;
        self.name(pm, &mut d.moving, &t.title, 17., style::ink(), true, s, (x, y, w), false);
        y += 27.;
        self.name(pm, &mut d.moving, &t.artist, 14., style::ink_soft(), false, s, (x, y, w), false);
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
        self.cover_moving(art, &mut d);
        y = PAD + ART + 12.;
        if self.cfg.has_bars() {
            d.moving.bars = Rect::from_xywh(PAD, y, PANEL_W - 2. * PAD, 42.);
            y += 52.;
        }
        self.controls(pm, icons, s, t, (PAD, y, PANEL_W - 2. * PAD), hover, &mut d);
        d
    }

    /// Where the cover is in the open panel.
    fn panel_art(&self) -> Rect {
        if self.cfg.tall {
            Rect::from_xywh(PAD + (SIDE_W - SIDE_ART) / 2., PAD, SIDE_ART, SIDE_ART).unwrap()
        } else {
            Rect::from_xywh(PAD, PAD, ART, ART).unwrap()
        }
    }

    /// The player's volume, under the buttons.
    #[allow(clippy::too_many_arguments)]
    fn volume(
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
        let v = t.volume.unwrap_or(0.);
        let icon = crate::osd::volume_icon((v * 100.).round() as u32, false);
        let known = t.volume.is_some();
        if let Some(ic) = icons.get_symbolic_tinted(icon, (15. * s).round() as u32, style::ink_soft()) {
            blit(pm, ic, x + 1., y + 1.5, s, if known { 1. } else { 0.35 });
        }
        let (lx, lw) = (x + 26., w - 26. - 4.);
        let on = known && hover == Some(Btn::Volume);
        let h = if on { 6. } else { 4. };
        let line = Rect::from_xywh(lx, y + 9. - h / 2., lw, h).unwrap();
        pm.fill_path(&rounded_rect(line, h / 2.), &paint(style::ink_tint(if known { 40 } else { 20 })), FillRule::Winding, tr, None);
        if !known {
            return;
        }
        if let Some(done) = Rect::from_xywh(lx, y + 9. - h / 2., (lw * v).max(h), h) {
            pm.fill_path(&rounded_rect(done, h / 2.), &paint(fill), FillRule::Winding, tr, None);
        }
        if let (true, Some(c)) = (on, PathBuilder::from_circle(lx + (lw * v).max(h / 2.), y + 9., 6.)) {
            pm.fill_path(&c, &paint(fill), FillRule::Winding, tr, None);
        }
        d.hits.push((Rect::from_xywh(lx, y - 1., lw, 20.).unwrap(), Btn::Volume));
    }

    /// Where the song is, and the buttons (78 px high), and the volume.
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
        if self.cfg.volume {
            self.volume(pm, icons, s, t, (x, y + 78., w), hover, d);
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
    /// The last frame without what moves, which is drawn over it.
    pub still: Option<Pixmap>,
    pub moving: Moving,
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

    pub fn size(pill_w: f32, cfg: &Config) -> (i32, i32) {
        let (w, h) = panel_size(cfg);
        (w.max(pill_w).ceil() as i32, h.ceil() as i32)
    }

    /// How far open it is.
    pub fn progress(&self) -> f32 {
        self.p
    }

    /// `from`: how far open it starts (opened again while it was closing).
    pub fn begin(&mut self, popup: Popup, pill_w: f32, from: f32) {
        self.epoch += 1;
        self.open =
            Some(PanelOpen { popup, configured: false, frame_pending: false, dirty: false, pill_w, still: None, moving: Moving::default() });
        (self.p, self.target) = (if crate::motion::get().menus { from } else { 1. }, 1.);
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
        let step = crate::motion::menu_step(dt, OPEN_SECS);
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

    /// Where along the volume the pointer is, while it's dragged (also beside it).
    pub fn dragging(&self, x: f64) -> Option<f32> {
        (self.pressed == Some(Btn::Volume)).then_some(())?;
        let (r, _) = self.hits.iter().find(|(_, b)| *b == Btn::Volume)?;
        Some(((x as f32 - r.left()) / r.width()).clamp(0., 1.))
    }

    pub fn release(&mut self, x: f64, y: f64) -> Option<(Btn, f32)> {
        let dragged = self.dragging(x);
        let pressed = self.pressed.take();
        if let Some(at) = dragged {
            return Some((Btn::Volume, at));
        }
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
        let (w, h) = Panel::size(pill_w, &self.cfg);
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
        let mut moving = Moving::default();
        if let Some(track) = &self.track {
            let body_moving = if alpha > 0. {
                let mut body = Pixmap::new(pm.width(), pm.height())?;
                let mut d = self.draw_panel(&mut body, icons, s, track, self.panel.hover);
                if e < 1. {
                    // Still growing: the names with the rest; the cover's parts with the cover, below.
                    let names = Moving { slides: std::mem::take(&mut d.moving.slides), ..Default::default() };
                    self.moving_into(&mut body.as_mut(), s, &names);
                }
                let mut mask = Mask::new(pm.width(), pm.height())?;
                mask.fill_path(&path, FillRule::Winding, true, t);
                let p = PixmapPaint { opacity: alpha, ..Default::default() };
                pm.draw_pixmap(0, 0, body.as_ref(), &p, Transform::identity(), Some(&mask));
                if self.panel.target > 0. && alpha > 0.3 {
                    self.panel.hits = d.hits;
                }
                d.moving
            } else {
                Moving::default()
            };
            if let Some(p) = pill.filter(|_| e < 0.5) {
                blit(&mut pm, &p, 0., 0., s, 1. - 2. * e);
            }
            // The pill's cover becomes the panel's, one fading into the other if they differ.
            let (from, to) = (self.cfg.pill_cover, self.cfg.open_cover());
            let inset = (PILL_H - PILL_ART) / 2.;
            let end = self.cover_in(self.panel_art()).0;
            let side = l(PILL_ART, end.width());
            let art = Rect::from_xywh(l(PILL_ART_X, end.left()), l(inset, end.top()), side, side)?;
            let k = if from == to { 1. } else { (2. * e).min(1.) };
            for (how, a) in [(from, 1. - k), (to, k)] {
                if a > 0. {
                    Self::draw_cover(&mut pm, track, icons, s, art, how, l(5., 12.), a);
                    if how == Cover::Record && e < 1. {
                        draw_label(&mut pm.as_mut(), s, disc(art, 0.), track, self.angle, self.color(), a);
                    }
                }
            }
            if e >= 1. {
                moving = body_moving;
            }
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
        open.moving = moving;
        open.still = (e >= 1.).then(|| pm.clone());
        Some((pm, outline))
    }

    /// Draws what moves, as it is now.
    pub fn moving_into(&self, pm: &mut PixmapMut, s: f32, m: &Moving) {
        let color = self.color();
        if let Some(r) = m.bars {
            let look = if self.cfg.look == Look::Ring { Look::Bars } else { self.cfg.look };
            draw_bars(pm, s, r, &self.bars, if m.few > 0 { m.few } else { BARS }, look, color);
        }
        if let Some(d) = m.ring {
            draw_ring(pm, s, d, &self.bars, color);
        }
        if let (Some(d), Some(t)) = (m.record, &self.track) {
            draw_label(pm, s, d, t, self.angle, color, 1.);
        }
        for slide in &m.slides {
            slide.draw(pm, s, self.slide_from.elapsed().as_secs_f32());
        }
    }
}

/// The pill's cover, if it's a record: where it turns.
pub fn pill_record(cfg: &Config, art: Rect) -> Option<Disc> {
    (cfg.pill_cover == Cover::Record).then(|| disc(art, 0.))
}

/// A name too long for the pill, sliding in the place its cut one would have.
pub fn pill_slide(name: &str, size: f32, s: f32, (x, y, w): (f32, f32, f32), opacity: f32) -> Option<Slide> {
    let line = whole(name, size, style::ink(), false, s).filter(|l| l.width > w + 0.5)?;
    Some(Slide { r: Rect::from_xywh(x, y, w, line.height)?, line, opacity })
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
    fn every_kind_draws() {
        let line = r#"{"app":"P","title":"A very long title that does not fit in any of the places there are for it","artist":"A","album":"B","art":"","playing":true,"length":60000000,"position":1000000,"rate":100,"toggle":true,"next":true,"prev":true,"seek":true,"shuffle":0,"loop":0,"players":2,"volume":40}"#;
        let mut icons = IconCache::new();
        for (cover, look, layout, long) in [
            ("cover", "bars", "wide", "cut"),
            ("record", "ring", "tall", "always"),
            ("record", "off", "wide", "hover"),
            ("cover", "ring", "wide", "hover"),
        ] {
            let kv = [("cover", cover), ("visualiser", look), ("layout", layout), ("long-names", long)]
                .map(|(k, v)| (format!("nowplaying.{k}"), v.to_owned()))
                .into();
            let mut m = Media::new(channel::channel().0, Config::parse(&kv));
            m.set_track(parse(line, &None));
            m.bars = (0..BARS).map(|i| i as f32 / BARS as f32).collect();
            let (w, h) = Panel::size(100., &m.cfg);
            let mut pm = Pixmap::new(w as u32, h as u32).unwrap();
            let t = m.track.clone().unwrap();
            let d = m.draw_panel(&mut pm, &mut icons, 1., &t, None);
            m.moving_into(&mut pm.as_mut(), 1., &d.moving);
            // Everything is inside, and the volume can be reached.
            assert!(d.hits.iter().all(|(r, _)| r.bottom() <= h as f32 && r.right() <= w as f32), "{cover} {look}");
            assert!(d.moving.rects().iter().all(|r| r.bottom() <= h as f32 && r.right() <= w as f32), "{cover} {look}");
            assert!(d.hits.iter().any(|(_, b)| *b == Btn::Volume));
            assert_eq!(d.moving.slides.is_empty(), long == "cut");
            assert_eq!(d.moving.record.is_some(), cover == "record");
            assert_eq!(d.moving.has_sound(), look != "off");
        }
    }

    #[test]
    fn long_titles_fit() {
        let l = fit(&"Wide words ".repeat(30), 13., [255; 4], false, 1., 180.).unwrap();
        assert!(l.width <= 180. && l.width > 120., "{}", l.width);
    }
}
