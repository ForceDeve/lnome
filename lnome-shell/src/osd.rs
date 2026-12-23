//! The small pop-up for what just changed: volume, brightness, Caps Lock, the charger… One at a
//! time, it never takes the pointer or the keyboard, and leaves by itself. Which of them show and
//! what they look like is lnome Settings → Pop-ups (`[popups]` in settings.ini).
//!
//! lnome-dialogs and scripts show one with `lnome-shell --osd KIND ICON TEXT`.

use std::collections::HashMap;
use std::time::{Duration, Instant};

use smithay_client_toolkit::shell::wlr_layer::{Anchor, Layer, LayerSurface};
use tiny_skia::{Color, FillRule, Paint, Pixmap, PixmapPaint, Rect, Transform};

use crate::dock::rounded_rect;
use crate::icons::IconCache;
use crate::{style, text, theme};

/// Free space around the pop-up in its surface: the slide and some shapes' edges.
const PAD: f32 = 12.;
const FADE_IN: f32 = 0.12;
const FADE_OUT: f32 = 0.22;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    Volume,
    Microphone,
    Output,
    Brightness,
    KeyboardLight,
    /// The power mode (Fn+Q on Legions).
    PowerMode,
    CapsLock,
    NumLock,
    Layout,
    Charger,
    Bluetooth,
    Network,
    Media,
    Usb,
    /// From a script.
    Custom,
}

/// Kind, its settings key (and name on the control socket), on by default.
const KINDS: &[(Kind, &str, bool)] = &[
    (Kind::Volume, "volume", true),
    (Kind::Microphone, "microphone", true),
    (Kind::Output, "output", true),
    (Kind::Brightness, "brightness", true),
    (Kind::KeyboardLight, "keyboard-light", true),
    (Kind::PowerMode, "power-mode", true),
    (Kind::CapsLock, "caps-lock", true),
    (Kind::NumLock, "num-lock", true),
    (Kind::Layout, "layout", true),
    (Kind::Charger, "charger", true),
    (Kind::Bluetooth, "bluetooth", true),
    (Kind::Network, "network", false),
    (Kind::Media, "media", false),
];

impl Kind {
    pub fn from_id(id: &str) -> Option<Self> {
        match id {
            "usb" => Some(Kind::Usb),
            "custom" => Some(Kind::Custom),
            _ => KINDS.iter().find(|(_, k, _)| *k == id).map(|(k, _, _)| *k),
        }
    }

    /// The answer to a key press; the rest are news, which Do Not Disturb keeps away.
    fn is_feedback(self) -> bool {
        use Kind::*;
        matches!(self, Volume | Microphone | Brightness | KeyboardLight | PowerMode | CapsLock | NumLock | Layout | Usb | Custom)
    }

    /// What it looks like, for the preview when it's turned on in lnome Settings.
    pub fn sample(self) -> Msg {
        match self {
            Kind::Volume => Msg::level(self, "audio-volume-medium-symbolic", 0.6),
            Kind::Microphone => Msg::text(self, "microphone-sensitivity-muted-symbolic", "Microphone off"),
            Kind::Output => Msg::text(self, "audio-headphones-symbolic", "Headphones"),
            Kind::Brightness => Msg::level(self, "display-brightness-symbolic", 0.7),
            Kind::KeyboardLight => Msg::level(self, "keyboard-brightness-symbolic", 0.5),
            Kind::PowerMode => power_mode("performance"),
            Kind::CapsLock => caps_lock(true),
            Kind::NumLock => num_lock(true),
            Kind::Layout => Msg::text(self, "input-keyboard-symbolic", "English (US)"),
            Kind::Charger => Msg::text(self, "ac-adapter-symbolic", "Plugged in, 80%"),
            Kind::Bluetooth => Msg::text(self, "bluetooth-active-symbolic", "Headphones connected"),
            Kind::Network => Msg::text(self, "network-wireless-symbolic", "Connected to Home"),
            Kind::Media => Msg::text(self, "audio-x-generic-symbolic", "Song title, Artist"),
            Kind::Usb => Msg::text(self, "drive-removable-media-symbolic", "USB stick plugged in"),
            Kind::Custom => Msg::text(self, "dialog-information-symbolic", "Hello"),
        }
    }
}

pub fn caps_lock(on: bool) -> Msg {
    Msg::text(Kind::CapsLock, "lnome-caps-lock-symbolic", if on { "Caps Lock on" } else { "Caps Lock off" })
}

pub fn num_lock(on: bool) -> Msg {
    Msg::text(Kind::NumLock, "lnome-num-lock-symbolic", if on { "Num Lock on" } else { "Num Lock off" })
}

/// A platform profile, as the kernel names it, the way people know it.
pub fn power_mode(profile: &str) -> Msg {
    let (icon, name) = match profile {
        "low-power" | "quiet" | "cool" => ("power-profile-power-saver-symbolic", "Power Saver"),
        "performance" => ("power-profile-performance-symbolic", "Performance"),
        "max-power" => ("power-profile-performance-symbolic", "Extreme Performance"),
        "custom" => ("power-profile-balanced-symbolic", "Custom Power Mode"),
        _ => ("power-profile-balanced-symbolic", "Balanced"),
    };
    Msg::text(Kind::PowerMode, icon, name)
}

pub fn volume_icon(percent: u32, muted: bool) -> &'static str {
    match (muted, percent) {
        (true, _) | (_, 0) => "audio-volume-muted-symbolic",
        (_, 1..=33) => "audio-volume-low-symbolic",
        (_, 34..=66) => "audio-volume-medium-symbolic",
        _ => "audio-volume-high-symbolic",
    }
}

#[derive(Debug, Clone, PartialEq)]
pub struct Msg {
    pub kind: Kind,
    pub icon: String,
    pub text: String,
    /// 0 to 1, or more (a volume over 100 %).
    pub level: Option<f32>,
    /// The level counts for nothing right now: muted.
    pub off: bool,
}

impl Msg {
    pub fn level(kind: Kind, icon: &str, level: f32) -> Self {
        Self { kind, icon: icon.to_owned(), text: String::new(), level: Some(level), off: false }
    }

    pub fn text(kind: Kind, icon: &str, text: &str) -> Self {
        let mut text: String = text.chars().filter(|c| !c.is_control()).collect();
        if text.chars().count() > 48 {
            text = text.chars().take(47).chain(['…']).collect();
        }
        Self { kind, icon: icon.to_owned(), text, level: None, off: false }
    }

    /// From the control socket: `KIND ICON TEXT…`.
    pub fn parse(line: &str) -> Option<Self> {
        let mut parts = line.trim().splitn(3, ' ');
        let kind = Kind::from_id(parts.next()?)?;
        let icon = parts.next()?;
        Some(Self::text(kind, icon, parts.next().unwrap_or("").trim()))
    }
}

// ---- settings -----------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Design {
    Bar,
    Compact,
    Tall,
    Square,
    Line,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Back {
    Style,
    Plain,
    None,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Anim {
    Fade,
    Slide,
    None,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Colour {
    Accent,
    Text,
    Own([u8; 4]),
}

#[derive(Debug, Clone, PartialEq)]
pub struct Config {
    pub enabled: bool,
    kinds: Vec<Kind>,
    pub design: Design,
    /// -1 left / top, 0 middle, 1 right / bottom.
    pub across: i8,
    pub down: i8,
    pub distance: i32,
    pub size: f32,
    pub time: Duration,
    pub opacity: f32,
    pub number: bool,
    pub segments: bool,
    pub colour: Colour,
    pub back: Back,
    pub anim: Anim,
    pub over_fullscreen: bool,
    /// The news ones also in Do Not Disturb.
    pub in_dnd: bool,
}

impl Config {
    pub fn parse(kv: &HashMap<String, String>) -> Self {
        let get = |k: &str| kv.get(&format!("popups.{k}")).map_or("", |v| v.as_str());
        let b = |k: &str, def: bool| match get(k) {
            "" => def,
            v => v == "true",
        };
        let n = |k: &str, def: i32, min: i32, max: i32| get(k).parse().ok().filter(|v| (min..=max).contains(v)).unwrap_or(def);
        let mut kinds: Vec<Kind> = KINDS.iter().filter(|(_, k, def)| b(k, *def)).map(|(k, _, _)| *k).collect();
        // Plugged in (if it's to be a small one), and ready to be unplugged: lnome-dialogs knows.
        kinds.push(Kind::Usb);
        kinds.push(Kind::Custom);
        let (across, down) = match get("position") {
            "top" => (0, -1),
            "top-left" => (-1, -1),
            "top-right" => (1, -1),
            "left" => (-1, 0),
            "right" => (1, 0),
            "centre" => (0, 0),
            "bottom-left" => (-1, 1),
            "bottom-right" => (1, 1),
            _ => (0, 1),
        };
        Self {
            enabled: b("enabled", true),
            kinds,
            design: match get("design") {
                "compact" => Design::Compact,
                "tall" => Design::Tall,
                "square" => Design::Square,
                "line" => Design::Line,
                _ => Design::Bar,
            },
            across,
            down,
            distance: n("distance", 40, 0, 400),
            size: n("size", 100, 60, 200) as f32 / 100.,
            time: Duration::from_millis(n("time", 1200, 300, 10000) as u64),
            opacity: n("opacity", 95, 20, 100) as f32 / 100.,
            number: b("number", true),
            segments: get("bar") == "segments",
            colour: match get("colour") {
                "text" => Colour::Text,
                "own" => hex(get("own-colour")).map_or(Colour::Accent, Colour::Own),
                _ => Colour::Accent,
            },
            back: match get("background") {
                "plain" => Back::Plain,
                "none" => Back::None,
                _ => Back::Style,
            },
            anim: match get("animation") {
                "slide" => Anim::Slide,
                "none" => Anim::None,
                _ => Anim::Fade,
            },
            over_fullscreen: b("over-fullscreen", true),
            in_dnd: b("in-dnd", false),
        }
    }

    pub fn wants(&self, kind: Kind, dnd: bool) -> bool {
        self.enabled && self.kinds.contains(&kind) && (!dnd || self.in_dnd || kind.is_feedback())
    }

    /// After a change in lnome Settings from `old` to this: what to show as a preview.
    pub fn preview(&self, old: &Config) -> Option<Msg> {
        if !self.enabled || self == old {
            return None;
        }
        if let Some(new) = self.kinds.iter().find(|k| !old.kinds.contains(k)) {
            return Some(new.sample());
        }
        let only_kinds = Config { kinds: self.kinds.clone(), ..old.clone() } == *self;
        (!only_kinds || !old.enabled).then(|| Kind::Volume.sample())
    }

    fn vertical_line(&self) -> bool {
        self.down == 0 && self.across != 0
    }

    pub fn layer(&self) -> Layer {
        // niri draws full-screen windows over the Top layer.
        if self.over_fullscreen {
            Layer::Overlay
        } else {
            Layer::Top
        }
    }

    /// Puts the surface in its place. `strip`: the top bar's height, when windows go under it.
    pub fn place(&self, layer: &LayerSurface, strip: i32) {
        let mut anchor = Anchor::empty();
        let d = self.distance - PAD as i32;
        let (mut top, mut right, mut bottom, mut left) = (0, 0, 0, 0);
        match self.down {
            -1 => {
                anchor |= Anchor::TOP;
                top = d + strip;
            }
            1 => {
                anchor |= Anchor::BOTTOM;
                bottom = d;
            }
            _ => {}
        }
        match self.across {
            -1 => {
                anchor |= Anchor::LEFT;
                left = d;
            }
            1 => {
                anchor |= Anchor::RIGHT;
                right = d;
            }
            _ => {}
        }
        layer.set_anchor(anchor);
        layer.set_margin(top, right, bottom, left);
    }
}

fn hex(s: &str) -> Option<[u8; 4]> {
    let s = s.strip_prefix('#')?;
    if !s.is_ascii() || (s.len() != 6 && s.len() != 8) {
        return None;
    }
    let mut out = [255; 4];
    for (i, o) in out.iter_mut().enumerate().take(s.len() / 2) {
        *o = u8::from_str_radix(&s[2 * i..2 * i + 2], 16).ok()?;
    }
    Some(out)
}

// ---- the pop-up ---------------------------------------------------------------------------

pub struct Osd {
    pub layer: Option<LayerSurface>,
    /// The surface has its size and may be drawn.
    pub configured: bool,
    /// Logical size asked for.
    pub size: (u32, u32),
    /// Which layer `layer` is on.
    pub on: Option<Layer>,
    msg: Option<Msg>,
    until: Instant,
    /// 0 gone, 1 there.
    shown: f32,
    /// The level on its way to `msg.level`.
    level: f32,
    last: Option<Instant>,
    icons: Option<IconCache>,
}

impl Osd {
    pub fn new() -> Self {
        Self {
            layer: None,
            configured: false,
            size: (0, 0),
            on: None,
            msg: None,
            until: Instant::now(),
            shown: 0.,
            level: 0.,
            last: None,
            icons: None,
        }
    }

    pub fn show(&mut self, cfg: &Config, msg: Msg) {
        // The level glides only from this same thing's last one.
        let glide = self.msg.as_ref().is_some_and(|m| m.kind == msg.kind && m.level.is_some()) && cfg.anim != Anim::None;
        if !glide {
            self.level = msg.level.unwrap_or(0.);
        }
        self.msg = Some(msg);
        self.until = Instant::now() + cfg.time;
        self.last = None;
    }

    pub fn hide(&mut self) {
        self.msg = None;
        self.shown = 0.;
        self.last = None;
        self.layer = None;
        self.configured = false;
        self.on = None;
    }

    /// Moves the animation along. When to come back: `None` when it's gone.
    pub fn tick(&mut self, cfg: &Config) -> Option<Duration> {
        let msg = self.msg.as_ref()?;
        let now = Instant::now();
        let dt = self.last.map_or(0.016, |l| (now - l).as_secs_f32()).min(0.1);
        self.last = Some(now);
        let leaving = now >= self.until;
        let step = match (cfg.anim, leaving) {
            (Anim::None, _) => 1.,
            (_, false) => dt / FADE_IN,
            (_, true) => dt / FADE_OUT,
        };
        self.shown = if leaving { self.shown - step } else { self.shown + step }.clamp(0., 1.);
        let target = msg.level.unwrap_or(0.);
        self.level += (target - self.level) * (1. - (-dt * 22.).exp());
        if (target - self.level).abs() < 0.003 || cfg.anim == Anim::None {
            self.level = target;
        }
        if leaving && self.shown <= 0. {
            return None;
        }
        if leaving || self.shown < 1. || self.level != target {
            return Some(Duration::from_millis(16));
        }
        // Still until it's time to go; that wait isn't part of the animation.
        self.last = None;
        Some(self.until - now + Duration::from_millis(1))
    }

    /// The design for this message: not all of them have room for words.
    fn design(cfg: &Config, msg: &Msg) -> Design {
        match cfg.design {
            Design::Tall | Design::Line if msg.level.is_none() => Design::Compact,
            d => d,
        }
    }

    /// The pop-up's own size, without the space around it.
    fn body(cfg: &Config, msg: &Msg, scale: f32) -> (f32, f32) {
        let k = cfg.size;
        let words = || text::cached(&msg.text, 14. * k, [255; 4], false, scale).map_or(0., |l| l.width);
        let (w, h) = match (Self::design(cfg, msg), msg.level) {
            (Design::Bar, Some(_)) => ((if cfg.number { 250. } else { 212. }) * k, 40. * k),
            (Design::Compact, Some(_)) => ((if cfg.number { 96. } else { 72. }) * k, 38. * k),
            (Design::Tall, _) => (48. * k, (if cfg.number { 216. } else { 190. }) * k),
            (Design::Square, None) => ((words() + 36. * k).max(150. * k), 150. * k),
            (Design::Square, _) => (150. * k, 150. * k),
            (Design::Line, _) if cfg.vertical_line() => (6. * k, 220. * k),
            (Design::Line, _) => (220. * k, 6. * k),
            (_, None) => (14. * k + 20. * k + 10. * k + words() + 18. * k, 40. * k),
        };
        (w.ceil(), h.ceil())
    }

    /// The surface's size for the current message.
    pub fn wanted_size(&self, cfg: &Config, scale: u32) -> Option<(u32, u32)> {
        let (w, h) = Self::body(cfg, self.msg.as_ref()?, scale as f32);
        Some((w as u32 + 2 * PAD as u32, h as u32 + 2 * PAD as u32))
    }

    pub fn draw(&mut self, cfg: &Config, scale: u32) -> Option<Pixmap> {
        let msg = self.msg.clone()?;
        let s = scale as f32;
        let (pw, ph) = (self.size.0 * scale, self.size.1 * scale);
        let mut pm = Pixmap::new(pw, ph)?;
        let icons = self.icons.get_or_insert_with(IconCache::new);
        render(&mut pm, cfg, &msg, self.level, s, icons);

        let alpha = self.shown * self.shown * (3. - 2. * self.shown);
        let (mut dx, mut dy) = (0, 0);
        if cfg.anim == Anim::Slide {
            let off = ((1. - alpha) * (PAD - 2.) * s).round() as i32;
            match (cfg.down, cfg.across) {
                (0, a) if a != 0 => dx = off * a as i32,
                (d, _) => dy = if d < 0 { -off } else { off },
            }
        }
        let opacity = alpha * cfg.opacity;
        if opacity > 0.999 && dx == 0 && dy == 0 {
            return Some(pm);
        }
        let mut out = Pixmap::new(pw, ph)?;
        let paint = PixmapPaint { opacity, ..Default::default() };
        out.draw_pixmap(dx, dy, pm.as_ref(), &paint, Transform::identity(), None);
        Some(out)
    }
}

fn fill(c: Color) -> Paint<'static> {
    let mut p = Paint::default();
    p.set_color(c);
    p.anti_alias = true;
    p
}

fn rgba(c: [u8; 4], a: u8) -> Color {
    Color::from_rgba8(c[0], c[1], c[2], (c[3] as u32 * a as u32 / 255) as u8)
}

fn render(pm: &mut Pixmap, cfg: &Config, msg: &Msg, level: f32, s: f32, icons: &mut IconCache) {
    let k = cfg.size;
    let t = Transform::from_scale(s, s);
    let (w, h) = Osd::body(cfg, msg, s);
    let Some(full) = Rect::from_xywh(PAD, PAD, w, h) else { return };
    let design = Osd::design(cfg, msg);
    let ink = if cfg.back == Back::Style { style::ink() } else { theme::text() };
    let bar_colour = match cfg.colour {
        _ if msg.off => rgba(ink, 110),
        Colour::Accent => theme::accent(255),
        Colour::Text => rgba(ink, 255),
        Colour::Own(c) => rgba(c, 255),
    };

    if design == Design::Line {
        bar(pm, t, full, level, cfg.vertical_line(), cfg.segments, bar_colour, if cfg.back == Back::None { rgba(ink, 45) } else { theme::surface(200) }, k);
        return;
    }

    let radius = if design == Design::Square { 22. * k } else { w.min(h) / 2. };
    match cfg.back {
        Back::Style => style::popup(pm, t, full, full, radius),
        Back::Plain => pm.fill_path(&rounded_rect(full, radius), &fill(theme::surface(240)), FillRule::Winding, t, None),
        Back::None => {}
    }

    // What's on it, on its own: without a background it gets a shadow, to show up on anything.
    let Some(mut on) = Pixmap::new(pm.width(), pm.height()) else { return };
    let mut icon = |on: &mut Pixmap, cx: f32, cy: f32, size: f32| {
        let px = (size * k * s).round() as u32;
        if let Some(ic) = icons.get_symbolic_tinted(&msg.icon, px, ink) {
            let (x, y) = ((cx * s).round() as i32 - px as i32 / 2, (cy * s).round() as i32 - px as i32 / 2);
            on.draw_pixmap(x, y, ic.as_ref(), &PixmapPaint::default(), Transform::identity(), None);
        }
    };
    // `align`: 0 from x on, 0.5 around it, 1 up to it.
    let words = |on: &mut Pixmap, what: &str, x: f32, cy: f32, size: f32, align: f32| {
        if let Some(l) = text::cached(what, size * k, ink, false, s) {
            let (x, y) = (x - l.width * align, cy - l.height / 2.);
            on.draw_pixmap((x * s).round() as i32, (y * s).round() as i32, l.pixmap.as_ref(), &PixmapPaint::default(), Transform::identity(), None);
        }
    };
    let number = msg.level.map(|l| format!("{}%", (l * 100.).round() as i32)).filter(|_| cfg.number);
    let (l, top, r, b) = (full.left(), full.top(), full.right(), full.bottom());
    let (cx, cy) = ((l + r) / 2., (top + b) / 2.);
    let track = rgba(ink, 45);
    match (design, msg.level) {
        (Design::Bar, Some(_)) => {
            icon(&mut on, l + 24. * k, cy, 20.);
            let end = r - if number.is_some() { 58. * k } else { 18. * k };
            if let Some(line) = Rect::from_ltrb(l + 46. * k, cy - 3. * k, end, cy + 3. * k) {
                bar(&mut on, t, line, level, false, cfg.segments, bar_colour, track, k);
            }
            if let Some(n) = &number {
                words(&mut on, n, r - 16. * k, cy, 14., 1.);
            }
        }
        (Design::Compact, Some(_)) => match &number {
            Some(n) => {
                icon(&mut on, l + 24. * k, cy, 20.);
                words(&mut on, n, r - 18. * k, cy, 14., 1.);
            }
            // Nothing but the icon says how much: a short bar under it would be another design.
            None => icon(&mut on, cx, cy, 22.),
        },
        (Design::Tall, _) => {
            icon(&mut on, cx, b - 26. * k, 20.);
            let start = top + if number.is_some() { 42. * k } else { 22. * k };
            if let Some(line) = Rect::from_ltrb(cx - 3.5 * k, start, cx + 3.5 * k, b - 48. * k) {
                bar(&mut on, t, line, level, true, cfg.segments, bar_colour, track, k);
            }
            if let Some(n) = &number {
                words(&mut on, n, cx, top + 24. * k, 12., 0.5);
            }
        }
        (Design::Square, Some(_)) => {
            icon(&mut on, cx, cy - if number.is_some() { 22. * k } else { 12. * k }, 56.);
            if let Some(n) = &number {
                words(&mut on, n, cx, cy + 27. * k, 14., 0.5);
            }
            if let Some(line) = Rect::from_ltrb(l + 20. * k, b - 26. * k, r - 20. * k, b - 20. * k) {
                bar(&mut on, t, line, level, false, cfg.segments, bar_colour, track, k);
            }
        }
        (Design::Square, None) => {
            icon(&mut on, cx, cy - 14. * k, 56.);
            words(&mut on, &msg.text, cx, b - 30. * k, 14., 0.5);
        }
        _ => {
            icon(&mut on, l + 24. * k, cy, 20.);
            words(&mut on, &msg.text, l + 44. * k, cy, 14., 0.);
        }
    }
    if cfg.back == Back::None {
        let mut shadow = on.clone();
        let light = ink[0] as u32 + ink[1] as u32 + ink[2] as u32 > 380;
        for px in shadow.data_mut().chunks_exact_mut(4) {
            let v = if light { 0 } else { px[3] };
            (px[0], px[1], px[2]) = (v, v, v);
        }
        let paint = PixmapPaint { opacity: 0.35, ..Default::default() };
        let d = s.round() as i32;
        for (x, y) in [(0, d), (d, 0), (-d, 0), (0, -d), (0, 2 * d)] {
            pm.draw_pixmap(x, y, shadow.as_ref(), &paint, Transform::identity(), None);
        }
    }
    pm.draw_pixmap(0, 0, on.as_ref(), &PixmapPaint::default(), Transform::identity(), None);
}

/// The level: a bar filled from the left, or from the bottom.
#[allow(clippy::too_many_arguments)]
fn bar(pm: &mut Pixmap, t: Transform, r: Rect, level: f32, vertical: bool, segments: bool, colour: Color, track: Color, k: f32) {
    let level = level.clamp(0., 1.);
    let mut part = |from: f32, to: f32, c: Color| {
        let rect = if vertical {
            Rect::from_ltrb(r.left(), r.bottom() - r.height() * to, r.right(), r.bottom() - r.height() * from)
        } else {
            Rect::from_ltrb(r.left() + r.width() * from, r.top(), r.left() + r.width() * to, r.bottom())
        };
        if let Some(rect) = rect.filter(|x| x.width() > 0.2 && x.height() > 0.2) {
            let radius = rect.width().min(rect.height()) / 2.;
            pm.fill_path(&rounded_rect(rect, radius), &fill(c), FillRule::Winding, t, None);
        }
    };
    if !segments {
        part(0., 1., track);
        if level > 0.002 {
            // At least a round dot.
            let least = if vertical { r.width() / r.height() } else { r.height() / r.width() };
            part(0., level.max(least.min(1.)), colour);
        }
        return;
    }
    let long = if vertical { r.height() } else { r.width() };
    let gap = (3. * k / long).min(0.04);
    let one = (1. - 9. * gap) / 10.;
    for i in 0..10 {
        let from = i as f32 * (one + gap);
        let lit = (level * 10. - i as f32).clamp(0., 1.);
        part(from, from + one, track);
        if lit > 0.05 {
            part(from, from + one * lit, colour);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn config(list: &[(&str, &str)]) -> Config {
        Config::parse(&list.iter().map(|(k, v)| (format!("popups.{k}"), (*v).to_owned())).collect())
    }

    #[test]
    fn defaults_and_bad_values() {
        let c = config(&[("size", "9999"), ("time", "x"), ("own-colour", "#zz"), ("colour", "own")]);
        assert_eq!(c, config(&[]));
        assert!(c.wants(Kind::Volume, true) && c.wants(Kind::Charger, false));
        assert!(!c.wants(Kind::Charger, true) && !c.wants(Kind::Media, false) && c.wants(Kind::Usb, true));
        assert!(!config(&[("enabled", "false")]).wants(Kind::Volume, false));
        assert!(!config(&[("volume", "false")]).wants(Kind::Volume, false));
    }

    #[test]
    fn previews() {
        let c = config(&[]);
        assert_eq!(c.preview(&c), None);
        assert_eq!(config(&[("media", "true")]).preview(&c).unwrap().kind, Kind::Media);
        assert_eq!(config(&[("media", "false"), ("volume", "false")]).preview(&c), None);
        assert_eq!(config(&[("size", "150")]).preview(&c).unwrap().kind, Kind::Volume);
        assert_eq!(config(&[("enabled", "false")]).preview(&c), None);
        assert!(c.preview(&config(&[("enabled", "false")])).is_some());
    }

    #[test]
    fn messages() {
        let m = Msg::parse("charger ac-adapter-symbolic Plugged in\n").unwrap();
        assert_eq!((m.kind, m.text.as_str()), (Kind::Charger, "Plugged in"));
        assert!(Msg::parse("nothing x y").is_none());
        assert!(Msg::parse("usb").is_none());
        assert!(Msg::text(Kind::Media, "x", &"é".repeat(200)).text.chars().count() <= 48);
        assert_eq!(power_mode("low-power").text, "Power Saver");
        assert_eq!(power_mode("max-power").text, "Extreme Performance");
        assert_eq!(Kind::from_id("power-mode"), Some(Kind::PowerMode));
    }

    /// Every design, position, size, background and message draws without trouble.
    #[test]
    fn draws_everything() {
        let mut icons = IconCache::new();
        for design in ["bar", "compact", "tall", "square", "line"] {
            for pos in ["left", "bottom"] {
                for size in ["60", "200"] {
                    for back in ["style", "plain", "none"] {
                        for bar in ["smooth", "segments"] {
                            let c = config(&[("design", design), ("position", pos), ("size", size), ("background", back), ("bar", bar)]);
                            for m in [Kind::Volume.sample(), Kind::CapsLock.sample()] {
                                for level in [0., 0.004, 0.5, 1.4] {
                                    let (w, h) = Osd::body(&c, &m, 1.);
                                    let mut pm = Pixmap::new(w as u32 + 24, h as u32 + 24).unwrap();
                                    render(&mut pm, &c, &m, level, 1., &mut icons);
                                    assert!(pm.pixels().iter().any(|p| p.alpha() > 0), "{design} {pos} {back}");
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
