//! The status widgets at the top of the screen: a clock pill in the centre and a status pill in
//! the right corner (keyboard layout, volume, network, battery). They float over a transparent
//! strip; by default the strip's height is reserved so maximized windows (and their close
//! buttons) are not covered. `LNOME_WIDGETS_RESERVE=0` lets windows go under them instead.

use std::rc::Rc;

use niri_ipc::{Action, Event, LayoutSwitchTarget};
use tiny_skia::{Color, FillRule, Pixmap, PixmapPaint, Rect, Transform};

use crate::dock::{paint, rounded_rect};
use crate::icons::IconCache;
use crate::ipc;
use crate::caffeine::Level;
use crate::sources::{self, Battery, Charge, Net, Update};
use crate::text;
use crate::style;
use crate::theme;

pub const STRIP_H: u32 = 38;
const PILL_H: f32 = 28.;
const PILL_Y: f32 = 6.;
const PILL_PAD: f32 = 12.;
const MARGIN_R: f32 = 8.;
const SEG_GAP: f32 = 14.;
const ICON: f32 = 16.;
const FONT: f32 = 13.;
/// The song's pill: where its name starts, and its small visualiser's width.
const MEDIA_TEXT_X: f32 = 33.;
const MEDIA_BARS_W: f32 = 34.;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Seg {
    Clock,
    Layout,
    Volume,
    Network,
    Battery,
    Cpu,
    Ram,
    Disk,
    /// The notifications' own pill (bell), when that's chosen over the dot.
    Notify,
    /// Left of the clock while recording: a red dot and the time so far. Click: stop.
    Record,
    /// Left of the clock while an app captures the screen (screen sharing). Click: stop it.
    Share,
    /// What's playing, in the left corner (media.rs).
    Media,
    /// First in the status pill while Caffeine is on (a cup). Right click: turn it off.
    Caffeine,
}

const RECORD_RED: [u8; 4] = [230, 66, 66, 255];
const SHARE_ORANGE: [u8; 4] = [245, 160, 60, 255];

/// Next to the time, in dot mode.
#[derive(Clone, Copy, PartialEq)]
enum Mark {
    Dot,
    Dnd,
}

/// One segment of the status pill: an icon and/or a label.
pub struct Part {
    seg: Seg,
    icon: Option<String>,
    label: Option<Rc<text::Line>>,
    /// Width kept for the label even when it's shorter (numbers that change every few seconds
    /// would otherwise make the whole pill jiggle).
    min_label_w: f32,
}

impl Part {
    fn label_w(&self) -> f32 {
        self.label.as_ref().map_or(0., |l| l.width).max(self.min_label_w)
    }

    fn width(&self) -> f32 {
        let icon = if self.icon.is_some() { ICON } else { 0. };
        let gap = if self.icon.is_some() && self.label_w() > 0. { 6. } else { 0. };
        icon + gap + self.label_w()
    }
}

pub struct Status {
    layouts: Vec<String>,
    layout_idx: usize,
    volume: Option<(u32, bool)>,
    net: Net,
    battery: Option<Battery>,
    /// CPU, RAM and disk use in percent (when shown).
    cpu: Option<u32>,
    ram: Option<u32>,
    disk: Option<u32>,
    cpu_prev: Option<(u64, u64)>,
    stats_ticks: u32,
    /// Clickable areas from the last draw, in surface coordinates.
    segs: Vec<(Rect, Seg)>,
    pub hover: Option<Seg>,
    /// Where the pointer is over the bar (materials that follow it).
    pub pointer: Option<(f32, f32)>,
    pill_rect: Option<Rect>,
    icons: IconCache,
    /// What to show (lnome Settings → Top Bar).
    pub cfg: crate::settings::Settings,
    /// Notifications: unread ones, Do Not Disturb.
    pub notify: crate::notify::Badge,
    /// niri's screencasts (recordings and screen sharing), by stream id.
    casts: std::collections::HashMap<u64, niri_ipc::Cast>,
    /// When the current recording started (as first seen).
    recording_since: Option<std::time::Instant>,
    /// Caffeine is on (caffeine.rs): a cup first in the status pill.
    pub caffeine: Level,
    /// The song in the left corner's pill (`None`: no pill), and where its visualiser goes.
    pub media: Option<crate::media::Track>,
    /// What moves in its pill, drawn over the bar's last frame.
    pub media_moving: crate::media::Moving,
    /// Its panel is open, in its place: the pill isn't drawn under it.
    pub media_open: bool,
    /// So are the clock's or the bell's, and the status pill's.
    pub centre_open: Option<Seg>,
    pub right_open: bool,
}

impl Status {
    pub fn new() -> Self {
        Self {
            layouts: Vec::new(),
            layout_idx: 0,
            volume: None,
            net: Net::Unknown,
            battery: sources::read_battery(),
            cpu: None,
            ram: None,
            disk: None,
            cpu_prev: None,
            stats_ticks: 0,
            segs: Vec::new(),
            hover: None,
            pill_rect: None,
            icons: IconCache::new(),
            cfg: crate::settings::Settings::default(),
            notify: crate::notify::Badge::default(),
            casts: std::collections::HashMap::new(),
            recording_since: None,
            caffeine: crate::caffeine::level(),
            pointer: None,
            media: None,
            media_moving: Default::default(),
            media_open: false,
            centre_open: None,
            right_open: false,
        }
    }

    /// Whether any of the CPU, RAM and disk numbers is turned on.
    pub fn wants_stats(&self) -> bool {
        self.cfg.topbar && (self.cfg.cpu || self.cfg.ram || self.cfg.disk)
    }

    /// Whether a recording is running (the elapsed time then needs a redraw every second).
    pub fn recording(&self) -> bool {
        self.recording_since.is_some()
    }

    fn sharing(&self) -> bool {
        self.casts.values().any(|c| !c.is_recording && c.is_active)
    }

    fn update_casts(&mut self) {
        let rec = self.casts.values().any(|c| c.is_recording);
        match (rec, self.recording_since) {
            (true, None) => self.recording_since = Some(std::time::Instant::now()),
            (false, Some(_)) => self.recording_since = None,
            _ => {}
        }
    }

    /// Returns whether anything shown changed.
    pub fn on_event(&mut self, event: &Event) -> bool {
        match event {
            Event::KeyboardLayoutsChanged { keyboard_layouts } => {
                self.layouts = keyboard_layouts.names.clone();
                self.layout_idx = keyboard_layouts.current_idx as usize;
                true
            }
            Event::KeyboardLayoutSwitched { idx } => {
                self.layout_idx = *idx as usize;
                true
            }
            Event::CastsChanged { casts } => {
                self.casts = casts.iter().map(|c| (c.stream_id, c.clone())).collect();
                self.update_casts();
                true
            }
            Event::CastStartedOrChanged { cast } => {
                self.casts.insert(cast.stream_id, cast.clone());
                self.update_casts();
                true
            }
            Event::CastStopped { stream_id } => {
                self.casts.remove(stream_id);
                self.update_casts();
                true
            }
            _ => false,
        }
    }

    pub fn on_update(&mut self, update: Update) -> bool {
        match update {
            Update::Volume { percent, muted } => {
                let new = Some((percent, muted));
                std::mem::replace(&mut self.volume, new) != new
            }
            Update::Net(net) => std::mem::replace(&mut self.net, net.clone()) != net,
            // Only for the pop-ups.
            Update::Microphone { .. } | Update::Output { .. } | Update::Brightness(_) | Update::KeyboardLight(_) | Update::PowerMode(_) => false,
        }
    }

    pub fn layout_name(&self, idx: usize) -> Option<&str> {
        self.layouts.get(idx).map(String::as_str)
    }

    pub fn volume(&self) -> Option<(u32, bool)> {
        self.volume
    }

    /// The status pill's (right corner) outline from the last draw: quick settings grow out of it.
    pub fn status_pill(&self) -> Option<Rect> {
        self.pill_rect
    }

    /// Samples CPU/RAM (and every 15th call the disk) if they are shown. Returns whether
    /// anything shown changed. Called every 2 seconds.
    pub fn refresh_stats(&mut self) -> bool {
        let old = (self.cpu, self.ram, self.disk);
        if self.cfg.topbar && self.cfg.cpu {
            if let Some((idle, total)) = sources::read_cpu_times() {
                if let Some((pi, pt)) = self.cpu_prev {
                    let dt = total.saturating_sub(pt);
                    if dt > 0 {
                        let busy = dt.saturating_sub(idle.saturating_sub(pi));
                        self.cpu = Some(((busy * 100 + dt / 2) / dt).min(100) as u32);
                    }
                }
                self.cpu_prev = Some((idle, total));
            }
        } else {
            (self.cpu, self.cpu_prev) = (None, None);
        }
        self.ram = (self.cfg.topbar && self.cfg.ram).then(sources::read_ram_percent).flatten();
        if self.cfg.topbar && self.cfg.disk {
            if self.disk.is_none() || self.stats_ticks % 15 == 0 {
                self.disk = sources::read_disk_percent("/");
            }
        } else {
            self.disk = None;
        }
        self.stats_ticks = self.stats_ticks.wrapping_add(1);
        old != (self.cpu, self.ram, self.disk)
    }

    pub fn refresh_battery(&mut self) -> bool {
        let new = sources::read_battery();
        std::mem::replace(&mut self.battery, new) != new
    }

    pub fn hit(&self, x: f64, y: f64) -> Option<Seg> {
        self.segs
            .iter()
            .find(|(r, _)| x >= r.left() as f64 && x <= r.right() as f64 && y >= r.top() as f64 && y <= r.bottom() as f64)
            .map(|(_, s)| *s)
    }

    /// The pills' outlines, for the input region.
    pub fn pill_rects(&self) -> Vec<Rect> {
        let centre = |s: &Seg| matches!(s, Seg::Clock | Seg::Notify | Seg::Record | Seg::Share | Seg::Media);
        let mut out: Vec<(Rect, bool)> = Vec::new();
        for (r, s) in &self.segs {
            // Segments of the status pill share one outline; the clock and the bell are their own.
            match out.last_mut() {
                Some((last, false)) if !centre(s) && (r.left() - last.right()).abs() < 2. * SEG_GAP => {
                    *last = Rect::from_ltrb(last.left(), last.top(), r.right(), last.bottom()).unwrap_or(*last);
                }
                _ => out.push((*r, centre(s))),
            }
        }
        out.into_iter().map(|(r, _)| r).collect()
    }

    /// Where a pill (the clock, the bell) is, from the last draw.
    pub fn pill_of(&self, seg: Seg) -> Option<Rect> {
        self.segs.iter().find(|(_, s)| *s == seg).map(|(r, _)| *r)
    }

    /// A centre pill's contents without its background (the notification list grows out of it).
    pub fn render_pill(&mut self, seg: Seg, scale: u32) -> Option<Pixmap> {
        let s = scale as f32;
        let w = match seg {
            Seg::Clock => self.clock_width(s)?,
            Seg::Notify => self.bell_width(s)?,
            _ => return None,
        };
        let mut pm = Pixmap::new((w * s).ceil() as u32, (PILL_H * s).ceil() as u32)?;
        if seg == Seg::Clock {
            self.draw_clock(&mut pm, s, 0., 0.);
        } else {
            self.draw_bell(&mut pm, s, 0., 0.);
        }
        Some(pm)
    }

    fn mark(&self) -> Option<Mark> {
        let n = &self.notify;
        if self.cfg.notify_pill || !n.live {
            None
        } else if n.dnd {
            Some(Mark::Dnd)
        } else {
            (n.unread > 0).then_some(Mark::Dot)
        }
    }

    fn clock_lines(&self, s: f32) -> (Option<Rc<text::Line>>, Option<Rc<text::Line>>) {
        let date = self.cfg.date.then(|| {
            let (d, _) = sources::local_time(self.cfg.date_format);
            d.split_whitespace().collect::<Vec<_>>().join(" ")
        });
        let time = self.cfg.clock.then(|| clock_text(self.cfg.clock_24h, self.cfg.clock_seconds));
        (
            date.and_then(|d| text::cached(&d, FONT, style::ink_soft(), false, s)),
            time.and_then(|tm| text::cached(&tm, FONT, style::ink(), true, s)),
        )
    }

    fn clock_width(&self, s: f32) -> Option<f32> {
        let (date, time) = self.clock_lines(s);
        if date.is_none() && time.is_none() {
            return None;
        }
        let gap = if date.is_some() && time.is_some() { 8. } else { 0. };
        let mark = if self.mark().is_some() { 14. } else { 0. };
        Some(PILL_PAD * 2. + date.as_ref().map_or(0., |d| d.width) + gap + time.as_ref().map_or(0., |t| t.width) + mark)
    }

    /// The clock pill's contents with its left edge at `x`.
    fn draw_clock(&mut self, pm: &mut Pixmap, s: f32, x: f32, y: f32) {
        let (date, time) = self.clock_lines(s);
        let gap = if date.is_some() && time.is_some() { 8. } else { 0. };
        let mut tx = x + PILL_PAD;
        if let Some(d) = &date {
            blit(pm, &d.pixmap, tx, y + (PILL_H - d.height) / 2., s);
            tx += d.width + gap;
        }
        if let Some(tm) = &time {
            blit(pm, &tm.pixmap, tx, y + (PILL_H - tm.height) / 2., s);
            tx += tm.width;
        }
        match self.mark() {
            Some(Mark::Dot) => {
                if let Some(c) = tiny_skia::PathBuilder::from_circle(tx + 10., y + PILL_H / 2., 4.) {
                    pm.fill_path(&c, &paint(theme::accent(255)), FillRule::Winding, Transform::from_scale(s, s), None);
                }
            }
            Some(Mark::Dnd) => {
                if let Some(ic) = self.icons.get_symbolic_tinted("notifications-disabled-symbolic", (12. * s).round() as u32, style::ink()) {
                    blit(pm, ic, tx + 4., y + (PILL_H - 12.) / 2., s);
                }
            }
            None => {}
        }
    }

    /// The song: a tiny cover and its name (media.rs draws the panel it grows into).
    fn draw_media(&mut self, pm: &mut Pixmap, s: f32, track: &crate::media::Track, room: f32) {
        use crate::media::{Cover, Long, Look, PILL_ART, PILL_ART_X};
        let bars = self.cfg.nowplaying.pill_bars && self.cfg.nowplaying.look != Look::Off;
        let Some(text) = self.media_text(s, track, room) else { return };
        let text_x = self.media_text_x();
        let w = text_x + text.width + if bars { 8. + MEDIA_BARS_W } else { 0. } + PILL_PAD;
        let rect = Rect::from_xywh(MARGIN_R, PILL_Y, w, PILL_H).unwrap();
        self.segs.push((rect, Seg::Media));
        if self.media_open {
            return;
        }
        let hover = self.hover == Some(Seg::Media);
        self.pill(pm, Transform::from_scale(s, s), rect, hover);
        let cfg = &self.cfg.nowplaying;
        let (cover, long) = (cfg.pill_cover, cfg.long);
        let art = Rect::from_xywh(MARGIN_R + PILL_ART_X, PILL_Y + (PILL_H - PILL_ART) / 2., PILL_ART, PILL_ART).unwrap();
        self.media_moving.record = crate::media::pill_record(cfg, art);
        if cover != Cover::None {
            crate::media::Media::draw_cover(pm, track, &mut self.icons, s, art, cover, 5., 1.);
        }
        let opacity = if track.playing { 1. } else { 0.55 };
        let (tx, ty) = (MARGIN_R + text_x, PILL_Y + (PILL_H - text.height) / 2.);
        let slide = (long == Long::Always || (long == Long::Hover && hover))
            .then(|| crate::media::pill_slide(&self.media_name(track), FONT, s, (tx, ty, text.width), opacity))
            .flatten();
        if let Some(slide) = slide {
            self.media_moving.slides.push(slide);
        } else {
            let p = PixmapPaint { opacity, ..Default::default() };
            pm.draw_pixmap((tx * s).round() as i32, (ty * s).round() as i32, text.pixmap.as_ref(), &p, Transform::identity(), None);
        }
        if bars {
            self.media_moving.bars = Rect::from_xywh(tx + text.width + 8., PILL_Y + 7., MEDIA_BARS_W, PILL_H - 14.);
            self.media_moving.few = 8;
        }
    }

    /// Where the song's name starts in its pill.
    fn media_text_x(&self) -> f32 {
        if self.cfg.nowplaying.pill_cover == crate::media::Cover::None {
            PILL_PAD
        } else {
            MEDIA_TEXT_X
        }
    }

    fn media_name(&self, track: &crate::media::Track) -> String {
        if self.cfg.nowplaying.pill_artist && !track.artist.is_empty() {
            format!("{} · {}", track.title, track.artist)
        } else {
            track.title.clone()
        }
    }

    fn media_text(&self, s: f32, track: &crate::media::Track, room: f32) -> Option<Rc<text::Line>> {
        let cfg = &self.cfg.nowplaying;
        let extra = self.media_text_x() + PILL_PAD + if cfg.pill_bars { 8. + MEDIA_BARS_W } else { 0. };
        let w = cfg.pill_width.min(room - extra).max(40.);
        crate::media::fit(&self.media_name(track), FONT, style::ink(), false, s, w)
    }

    /// The song's pill without its background and cover, for the panel growing out of it.
    pub fn render_media(&self, scale: u32) -> Option<Pixmap> {
        let s = scale as f32;
        let pill = self.pill_of(Seg::Media)?;
        let text = self.media_text(s, self.media.as_ref()?, f32::MAX)?;
        let mut pm = Pixmap::new((pill.width() * s).ceil() as u32, (PILL_H * s).ceil() as u32)?;
        blit(&mut pm, &text.pixmap, self.media_text_x(), (PILL_H - text.height) / 2., s);
        Some(pm)
    }

    fn record_label(&self, s: f32) -> Option<Rc<text::Line>> {
        let secs = self.recording_since?.elapsed().as_secs();
        let t = if secs >= 3600 {
            format!("{}:{:02}:{:02}", secs / 3600, secs / 60 % 60, secs % 60)
        } else {
            format!("{}:{:02}", secs / 60, secs % 60)
        };
        text::cached(&t, FONT, style::ink(), true, s)
    }

    fn record_width(&self, s: f32) -> Option<f32> {
        let l = self.record_label(s)?;
        Some(PILL_PAD * 2. + 10. + 7. + l.width)
    }

    fn draw_record(&mut self, pm: &mut Pixmap, s: f32, x: f32, y: f32) {
        let cx = x + PILL_PAD + 5.;
        if let Some(c) = tiny_skia::PathBuilder::from_circle(cx, y + PILL_H / 2., 5.) {
            pm.fill_path(&c, &paint(Color::from_rgba8(RECORD_RED[0], RECORD_RED[1], RECORD_RED[2], 255)), FillRule::Winding, Transform::from_scale(s, s), None);
        }
        if let Some(l) = self.record_label(s) {
            blit(pm, &l.pixmap, x + PILL_PAD + 17., y + (PILL_H - l.height) / 2., s);
        }
    }

    fn share_width(&self) -> Option<f32> {
        self.sharing().then_some(PILL_PAD * 2. + ICON)
    }

    fn draw_share(&mut self, pm: &mut Pixmap, s: f32, x: f32, y: f32) {
        if let Some(ic) = self.icons.get_symbolic_tinted("screen-shared-symbolic", (ICON * s).round() as u32, SHARE_ORANGE) {
            blit(pm, ic, x + PILL_PAD, y + (PILL_H - ICON) / 2., s);
        }
    }

    fn bell_label(&self, s: f32) -> Option<Rc<text::Line>> {
        (self.notify.total > 0).then(|| text::cached(&self.notify.total.to_string(), FONT, style::ink(), true, s)).flatten()
    }

    fn bell_width(&self, s: f32) -> Option<f32> {
        if !self.cfg.notify_pill || !self.notify.live {
            return None;
        }
        Some(PILL_PAD * 2. + ICON + self.bell_label(s).map_or(0., |l| 6. + l.width))
    }

    fn draw_bell(&mut self, pm: &mut Pixmap, s: f32, x: f32, y: f32) {
        let icon = if self.notify.dnd { "notifications-disabled-symbolic" } else { "preferences-system-notifications-symbolic" };
        let ix = x + PILL_PAD;
        if let Some(ic) = self.icons.get_symbolic_tinted(icon, (ICON * s).round() as u32, style::ink()) {
            blit(pm, ic, ix, y + (PILL_H - ICON) / 2., s);
        }
        if self.notify.unread > 0 && !self.notify.dnd {
            if let Some(c) = tiny_skia::PathBuilder::from_circle(ix + ICON - 1., y + (PILL_H - ICON) / 2. + 2., 3.5) {
                pm.fill_path(&c, &paint(theme::accent(255)), FillRule::Winding, Transform::from_scale(s, s), None);
            }
        }
        if let Some(l) = self.bell_label(s) {
            blit(pm, &l.pixmap, ix + ICON + 6., y + (PILL_H - l.height) / 2., s);
        }
    }

    pub fn click(&mut self, seg: Seg, button: u32) {
        match (seg, button) {
            (Seg::Layout, _) => ipc::action(Action::SwitchLayout {
                layout: LayoutSwitchTarget::Next,
            }),
            (Seg::Volume, _) => crate::sources::set_sound("mute toggle"),
            (Seg::Network, _) => spawn(match self.net {
                Net::Wired => "lnome-settings --page network",
                _ => "lnome-settings --page wifi",
            }),
            (Seg::Battery, _) => spawn("lnome-settings --page power"),
            (Seg::Cpu | Seg::Ram | Seg::Disk, _) => spawn("gnome-system-monitor"),
            (Seg::Clock | Seg::Notify | Seg::Media, _) => {} // their panels (main.rs)
            (Seg::Record, _) => spawn("lnome-recorder --stop"),
            (Seg::Caffeine, _) => {
                self.caffeine = Level::Off;
                crate::caffeine::set(Level::Off);
            }
            (Seg::Share, _) => {
                // Stop the screen sharing (PipeWire casts; wlr-screencopy ones can't be).
                let mut sessions: Vec<u64> = self
                    .casts
                    .values()
                    .filter(|c| !c.is_recording && c.kind == niri_ipc::CastKind::PipeWire)
                    .map(|c| c.session_id)
                    .collect();
                sessions.sort_unstable();
                sessions.dedup();
                for session_id in sessions {
                    ipc::action(Action::StopCast { session_id });
                }
            }
        }
    }

    /// Scroll over the volume: 5 % steps (never above 100 %).
    pub fn scroll(&mut self, seg: Seg, up: bool) {
        if seg == Seg::Volume {
            crate::sources::set_sound(if up { "volume 0.05+" } else { "volume 0.05-" });
        }
    }

    /// Draws the bar into `pm` (physical pixels; `width` is logical): the pills, and with the Fade
    /// shape the band under them, strongest where the pills are.
    pub fn draw(&mut self, pm: &mut Pixmap, scale: u32, width: u32) {
        self.draw_pills(pm, scale, width);
        if self.cfg.topbar && style::get().shape == style::Shape::Fade {
            let s = scale as f32;
            if let Some(area) = Rect::from_xywh(0., 0., width as f32, STRIP_H as f32) {
                let spots = self.pill_rects();
                style::band_under(pm, Transform::from_scale(s, s), area, style::Kind::Pill, self.pointer, &spots);
            }
        }
    }

    fn draw_pills(&mut self, pm: &mut Pixmap, scale: u32, width: u32) {
        let s = scale as f32;
        let t = Transform::from_scale(s, s);
        self.segs.clear();
        self.pill_rect = None;
        self.media_moving = Default::default();
        if !self.cfg.topbar {
            return;
        }
        // Centre: date and/or time (lnome Settings → Top Bar), with the notifications' dot; or
        // the notifications' own pill just right of the clock, which stays centred.
        let clock_w = self.clock_width(s);
        let bell_w = self.bell_width(s);
        let mut x = match (clock_w, bell_w) {
            (Some(c), _) => ((width as f32 - c) / 2.).round(),
            (None, Some(b)) => ((width as f32 - b) / 2.).round(),
            (None, None) => 0.,
        };
        // Recording and screen sharing: left of the clock, so it stays centred.
        let mut lx = x - 8.;
        if let Some(track) = self.media.take() {
            // Never into the clock, nor what may come up left of it.
            let room = if x > 0. { x - 8. - 90. } else { width as f32 / 2. };
            self.draw_media(pm, s, &track, room);
            self.media = Some(track);
        }
        if let Some(w) = self.record_width(s) {
            lx -= w;
            let rect = Rect::from_xywh(lx, PILL_Y, w, PILL_H).unwrap();
            self.pill(pm, t, rect, self.hover == Some(Seg::Record));
            self.draw_record(pm, s, lx, PILL_Y);
            self.segs.push((rect, Seg::Record));
            lx -= 8.;
        }
        if let Some(w) = self.share_width() {
            lx -= w;
            let rect = Rect::from_xywh(lx, PILL_Y, w, PILL_H).unwrap();
            self.pill(pm, t, rect, self.hover == Some(Seg::Share));
            self.draw_share(pm, s, lx, PILL_Y);
            self.segs.push((rect, Seg::Share));
        }
        if let Some(w) = clock_w {
            let rect = Rect::from_xywh(x, PILL_Y, w, PILL_H).unwrap();
            if self.centre_open != Some(Seg::Clock) {
                self.pill(pm, t, rect, self.hover == Some(Seg::Clock));
                self.draw_clock(pm, s, x, PILL_Y);
            }
            self.segs.push((rect, Seg::Clock));
            x += w + 8.;
        }
        if let Some(w) = bell_w {
            let rect = Rect::from_xywh(x, PILL_Y, w, PILL_H).unwrap();
            if self.centre_open != Some(Seg::Notify) {
                self.pill(pm, t, rect, self.hover == Some(Seg::Notify));
                self.draw_bell(pm, s, x, PILL_Y);
            }
            self.segs.push((rect, Seg::Notify));
        }

        // Right corner: segments laid out right to left.
        let segs = self.right_segments(s);
        if segs.is_empty() {
            return;
        }
        let total = right_width(&segs);
        let x0 = width as f32 - MARGIN_R - total;
        let pill = Rect::from_xywh(x0, PILL_Y, total, PILL_H).unwrap();
        self.pill_rect = Some(pill);
        if self.right_open {
            // Its menu is in its place: only where the parts are.
            let Some(mut unseen) = Pixmap::new((total * s).ceil() as u32, (PILL_H * s).ceil() as u32) else { return };
            let placed = self.draw_segments(&mut unseen, s, &segs, 0., 0., None);
            self.segs.extend(placed.into_iter().filter_map(|(r, seg)| Some((Rect::from_xywh(r.left() + x0, r.top() + PILL_Y, r.width(), r.height())?, seg))));
            return;
        }
        self.pill(pm, t, pill, false);
        let hover = self.hover;
        let placed = self.draw_segments(pm, s, &segs, x0, PILL_Y, hover);
        self.segs.extend(placed);
    }

    /// The status pill's segments (icon name, rendered label), left to right.
    fn right_segments(&mut self, s: f32) -> Vec<Part> {
        let white = style::ink();
        // (segment, icon, label, label kept at least as wide as this text)
        let mut parts: Vec<(Seg, Option<String>, String, &str)> = Vec::new();
        if self.caffeine != Level::Off {
            let label = if self.caffeine == Level::Max { "400mg" } else { "" };
            parts.push((Seg::Caffeine, Some("lnome-caffeine-symbolic".into()), label.into(), ""));
        }
        let cfg = &self.cfg;
        for (seg, on, v, name) in [(Seg::Cpu, cfg.cpu, self.cpu, "CPU"), (Seg::Ram, cfg.ram, self.ram, "RAM"), (Seg::Disk, cfg.disk, self.disk, "Disk")] {
            if on {
                let label = v.map_or(format!("{name} …"), |v| format!("{name} {v}%"));
                let widest = match seg {
                    Seg::Cpu => "CPU 100%",
                    Seg::Ram => "RAM 100%",
                    _ => "Disk 100%",
                };
                parts.push((seg, None, label, widest));
            }
        }
        if let Some(name) = self.layouts.get(self.layout_idx).filter(|_| self.cfg.layout) {
            parts.push((Seg::Layout, Some("input-keyboard-symbolic".into()), short_layout(name), ""));
        }
        if let Some((pct, muted)) = self.volume.filter(|_| self.cfg.volume) {
            let icon = match (muted, pct) {
                (true, _) | (_, 0) => "audio-volume-muted-symbolic",
                (_, 1..=33) => "audio-volume-low-symbolic",
                (_, 34..=66) => "audio-volume-medium-symbolic",
                _ => "audio-volume-high-symbolic",
            };
            let label = match (muted, cfg.volume_percent) {
                (true, true) => "muted".into(),
                (false, true) => format!("{pct}%"),
                _ => String::new(),
            };
            parts.push((Seg::Volume, Some(icon.into()), label, ""));
        }
        match &self.net {
            _ if !self.cfg.network => {}
            Net::Unknown => {}
            Net::Offline => parts.push((Seg::Network, Some("network-offline-symbolic".into()), if cfg.network_name { "Offline".into() } else { String::new() }, "")),
            Net::Wired => parts.push((Seg::Network, Some("network-wired-symbolic".into()), if cfg.network_name { "Wired".into() } else { String::new() }, "")),
            Net::Wifi { ssid, signal } => {
                let icon = match signal.unwrap_or(70) {
                    0..=19 => "network-wireless-signal-none-symbolic",
                    20..=39 => "network-wireless-signal-weak-symbolic",
                    40..=59 => "network-wireless-signal-ok-symbolic",
                    60..=79 => "network-wireless-signal-good-symbolic",
                    _ => "network-wireless-signal-excellent-symbolic",
                };
                let ssid: String = if cfg.network_name { ssid.chars().take(18).collect() } else { String::new() };
                parts.push((Seg::Network, Some(icon.into()), ssid, ""));
            }
        }
        if let Some(b) = self.battery.filter(|_| self.cfg.battery) {
            let level = ((b.percent + 5) / 10 * 10).min(100);
            let icon = match b.charge {
                Charge::Full => "battery-level-100-charged-symbolic".to_owned(),
                Charge::Charging => format!("battery-level-{level}-charging-symbolic"),
                Charge::Discharging => format!("battery-level-{level}-symbolic"),
            };
            let mut label = if cfg.battery_percent { format!("{}%", b.percent) } else { String::new() };
            if let Some(m) = b.minutes_left.filter(|_| cfg.battery_time) {
                if !label.is_empty() {
                    label.push_str(" · ");
                }
                label.push_str(&format!("{}:{:02}", m / 60, m % 60));
            }
            parts.push((Seg::Battery, Some(icon), label, ""));
        }

        parts
            .into_iter()
            .map(|(seg, icon, label, widest)| Part {
                seg,
                icon,
                label: (!label.is_empty()).then(|| text::cached(&label, FONT, white, false, s)).flatten(),
                min_label_w: if widest.is_empty() { 0. } else { text::cached(widest, FONT, white, false, s).map_or(0., |l| l.width) },
            })
            .collect()
    }

    /// Draws the segments with the pill's left edge at `x0`; returns their hit rects.
    fn draw_segments(
        &mut self,
        pm: &mut Pixmap,
        s: f32,
        segs: &[Part],
        x0: f32,
        y: f32,
        hover: Option<Seg>,
    ) -> Vec<(Rect, Seg)> {
        let t = Transform::from_scale(s, s);
        let mut out = Vec::new();
        let mut x = x0 + PILL_PAD;
        let icon_px = (ICON * s).round() as u32;
        for part in segs {
            let w = part.width();
            let r = Rect::from_xywh(x - SEG_GAP / 2., y, w + SEG_GAP, PILL_H).unwrap();
            if hover == Some(part.seg) {
                let hr = Rect::from_xywh(x - 6., y + 3., w + 12., PILL_H - 6.).unwrap();
                pm.fill_path(&rounded_rect(hr, 9.), &paint(theme::tint(40)), FillRule::Winding, t, None);
            }
            let mut lx = x;
            if let Some(icon) = &part.icon {
                if let Some(ic) = self.icons.get_symbolic_tinted(icon, icon_px, style::ink()) {
                    blit(pm, ic, x, y + (PILL_H - ICON) / 2., s);
                }
                lx += ICON + 6.;
            }
            if let Some(line) = &part.label {
                blit(pm, &line.pixmap, lx, y + (PILL_H - line.height) / 2., s);
            }
            out.push((r, part.seg));
            x += w + SEG_GAP;
        }
        out
    }

    /// The status pill's contents without its background, for quick settings' header (the pill
    /// grows into the panel). Returns the pixmap and the segments' rects inside it.
    pub fn render_header(&mut self, scale: u32, hover: Option<Seg>) -> Option<(Pixmap, Vec<(Rect, Seg)>)> {
        let s = scale as f32;
        let segs = self.right_segments(s);
        if segs.is_empty() {
            return None;
        }
        let w = right_width(&segs);
        let mut pm = Pixmap::new((w * s).ceil() as u32, (PILL_H * s).ceil() as u32)?;
        let placed = self.draw_segments(&mut pm, s, &segs, 0., 0., hover);
        Some((pm, placed))
    }

    fn pill(&self, pm: &mut Pixmap, t: Transform, r: Rect, hover: bool) {
        style::surface(pm, t, r, style::Kind::Pill, hover, self.pointer);
    }
}

fn right_width(segs: &[Part]) -> f32 {
    PILL_PAD * 2. + segs.iter().map(Part::width).sum::<f32>() + SEG_GAP * (segs.len() - 1) as f32
}

/// The clock's text: 24-hour or 12-hour (with AM/PM even where the locale has none).
fn clock_text(h24: bool, seconds: bool) -> String {
    if h24 {
        return sources::local_time(if seconds { "%H:%M:%S" } else { "%H:%M" }).0;
    }
    let (t, _) = sources::local_time(if seconds { "%l:%M:%S" } else { "%l:%M" });
    let hour: u32 = sources::local_time("%H").0.trim().parse().unwrap_or(0);
    format!("{} {}", t.trim(), if hour < 12 { "AM" } else { "PM" })
}

fn blit(pm: &mut Pixmap, src: &Pixmap, x: f32, y: f32, s: f32) {
    pm.draw_pixmap((x * s).round() as i32, (y * s).round() as i32, src.as_ref(), &PixmapPaint::default(), Transform::identity(), None);
}

pub fn spawn(command: &str) {
    ipc::action(Action::SpawnSh { command: command.into() });
}

/// "Romanian" -> "RO", "English (US)" -> "US", "Polish (British keyboard)" -> "PL".
fn short_layout(name: &str) -> String {
    if let Some(code) = name
        .split(['(', ')'])
        .nth(1)
        .filter(|c| (2..=3).contains(&c.len()) && c.chars().all(|ch| ch.is_ascii_uppercase()))
    {
        return code.to_owned();
    }
    let lang = name.split_whitespace().next().unwrap_or(name);
    let known = [
        ("Romanian", "RO"), ("Polish", "PL"), ("English", "EN"), ("German", "DE"), ("French", "FR"),
        ("Spanish", "ES"), ("Italian", "IT"), ("Russian", "RU"), ("Ukrainian", "UA"), ("Hungarian", "HU"),
        ("Portuguese", "PT"), ("Czech", "CZ"), ("Swedish", "SE"), ("Turkish", "TR"), ("Greek", "GR"),
    ];
    known
        .iter()
        .find(|(n, _)| *n == lang)
        .map(|(_, c)| c.to_string())
        .unwrap_or_else(|| lang.chars().take(2).collect::<String>().to_uppercase())
}

#[cfg(test)]
mod tests {
    use super::short_layout;

    #[test]
    fn layout_codes() {
        assert_eq!(short_layout("Romanian"), "RO");
        assert_eq!(short_layout("English (US)"), "US");
        assert_eq!(short_layout("Polish (British keyboard)"), "PL");
    }
}
