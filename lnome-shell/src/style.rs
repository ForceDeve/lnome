//! How the top bar's pills and the dock look: a shape and a material (lnome Settings → Bar Style,
//! `[style] shape=` / `material=` in settings.ini). Only these two surfaces get it; pop-ups and
//! windows stay plain (the theme's colours).
//!
//! Everything is drawn on the CPU (tiny-skia, and plain loops for textures that would be thousands
//! of shapes), not animated: textures come from a seed taken from the pill's position, so they
//! don't flicker. Each surface's static part is drawn once and cached (`draw_cached`); materials
//! with a light (glass, holographic, gold, dots) redraw only that light layer as the pointer moves.
//! `cost` (an ignored test) measures what each material costs; lnome Settings shows those numbers.
//!
//! Glass is styled glass (see-through tint, sheen, rim light): the shell can't see what's behind its
//! surfaces, so there is no blur or refraction; that would need the compositor.

use std::cell::RefCell;
use std::sync::RwLock;

use tiny_skia::{
    Color, FillRule, GradientStop, LinearGradient, Mask, Paint, Path, PathBuilder, Pixmap, Point, PremultipliedColorU8, Rect, Shader, SpreadMode, Stroke, Transform,
};

use crate::dock::rounded_rect;
use crate::stylepack::{self, MaterialDef, Pack, ShapeDef};
use crate::theme;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Shape {
    /// Fully rounded ends (lnome's look so far).
    #[default]
    Pill,
    /// Slanted, with a hard offset plate in the accent colour behind (Persona-style).
    Angular,
    /// Two opposite corners cut off.
    Chamfer,
    /// Barely rounded rectangles.
    Square,
    /// No pills: a band of colour fading in from the screen edge.
    Fade,
    /// A brush stroke: a blunt start, wobbling edges, a split tapering tail (see `Brush`).
    Brush,
    /// From a package (stylepack.rs).
    Pack(Pack<ShapeDef>),
}

/// How the Brush shape's stroke is laid down.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Brush {
    /// Flat, even ink (sumi-e): solid, only the outline is a brush's.
    #[default]
    Ink,
    /// Dry brush: bristle streaks along the stroke, and gaps where the brush ran dry.
    Dry,
}

/// The holographic material's kind.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Holo {
    /// Rainbow foil all over, like a trading card.
    #[default]
    Foil,
    /// A CD: silver with fine tracks; rainbow bands only along the spoke towards the light.
    Cd,
}

/// What colour `tint` moves the material towards (keeping its light and dark: the colour blend).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum TintWith {
    /// The theme's accent.
    #[default]
    Accent,
    /// The theme's colour for the pills and the dock.
    Panel,
    Custom([u8; 3]),
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Material {
    #[default]
    Flat,
    Glass,
    Holo,
    Gold,
    Dots,
    Metal,
    Neon,
    Carbon,
    /// From a package (stylepack.rs).
    Pack(Pack<MaterialDef>),
}

impl Shape {
    pub fn from_id(id: &str) -> Self {
        match id {
            "angular" => Self::Angular,
            "chamfer" => Self::Chamfer,
            "square" => Self::Square,
            "fade" => Self::Fade,
            "brush" => Self::Brush,
            "" | "pill" => Self::Pill,
            id => stylepack::shape(id).map_or(Self::Pill, Self::Pack),
        }
    }
}

impl Brush {
    pub fn from_id(id: &str) -> Self {
        if id == "dry" { Self::Dry } else { Self::Ink }
    }
}

impl Holo {
    pub fn from_id(id: &str) -> Self {
        if id == "cd" { Self::Cd } else { Self::Foil }
    }
}

impl TintWith {
    /// `with` is `accent` / `panel` / `custom`; `color` the custom colour (`#rrggbb`).
    pub fn from_ids(with: &str, color: &str) -> Self {
        match with {
            "panel" => Self::Panel,
            "custom" => theme::hex(color).map_or(Self::Accent, Self::Custom),
            _ => Self::Accent,
        }
    }
}

impl Material {
    pub fn from_id(id: &str) -> Self {
        match id {
            "glass" => Self::Glass,
            "holo" => Self::Holo,
            "gold" => Self::Gold,
            "dots" => Self::Dots,
            "metal" => Self::Metal,
            "neon" => Self::Neon,
            "carbon" => Self::Carbon,
            "" | "flat" => Self::Flat,
            id => stylepack::material(id).map_or(Self::Flat, Self::Pack),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Style {
    pub shape: Shape,
    pub material: Material,
    /// Only for `Shape::Brush`.
    pub brush: Brush,
    /// Only for `Material::Holo`.
    pub holo: Holo,
    /// 0..=100: how far the material moves towards `tint_with`'s colour.
    pub tint: u8,
    pub tint_with: TintWith,
}

impl Style {
    pub const DEFAULT: Style = Style {
        shape: Shape::Pill,
        material: Material::Flat,
        brush: Brush::Ink,
        holo: Holo::Foil,
        tint: 0,
        tint_with: TintWith::Accent,
    };
}

impl Default for Style {
    fn default() -> Self {
        Self::DEFAULT
    }
}

static CURRENT: RwLock<Style> = RwLock::new(Style::DEFAULT);

pub fn get() -> Style {
    *CURRENT.read().unwrap_or_else(|e| e.into_inner())
}

/// Makes `s` current; true if that changed anything.
pub fn set(s: Style) -> bool {
    let mut cur = CURRENT.write().unwrap_or_else(|e| e.into_inner());
    let changed = *cur != s;
    *cur = s;
    changed
}

/// A pill of the top bar, or the dock (a vertical panel at the left edge).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    Pill,
    Dock,
    /// A pop-up from a pill or the dock (quick settings, notifications, the dock's menus): drawn
    /// like a pill (horizontal), denser so its text reads over windows.
    Popup,
}

/// Does the look change with the pointer (redraw on motion)?
pub fn follows_pointer() -> bool {
    has_light(get().material)
}

/// Materials with a light layer (drawn on every redraw, over the cached rest; see `draw_cached`).
fn has_light(m: Material) -> bool {
    matches!(m, Material::Holo | Material::Glass | Material::Gold | Material::Dots) || matches!(m, Material::Pack(p) if p.light.is_some())
}

/// Text and icons on the pills: dark on the light metals, the theme's otherwise.
pub fn ink() -> [u8; 4] {
    let st = get();
    match st.material {
        Material::Gold => [52, 34, 4, 255],
        Material::Metal => [26, 28, 32, 255],
        Material::Holo if st.holo == Holo::Cd => [26, 28, 32, 255],
        Material::Pack(p) if p.text.is_some() => packed_ink(p, 0.),
        _ => theme::text(),
    }
}

/// Dark ink on the light materials (gold, brushed metal, CD), else `None`: the theme's text colours.
fn dark_ink() -> Option<[u8; 3]> {
    let st = get();
    match st.material {
        Material::Gold => Some([52, 34, 4]),
        Material::Metal => Some([26, 28, 32]),
        Material::Holo if st.holo == Holo::Cd => Some([26, 28, 32]),
        Material::Pack(p) => p.text,
        _ => None,
    }
}

/// A packaged material's text colour, `faint` of the way to what's under it.
fn packed_ink(p: Pack<MaterialDef>, faint: f32) -> [u8; 4] {
    let middle = p.fill[p.fill.len() / 2].1.rgb();
    let c = theme::mix(p.text.unwrap_or(theme::get().fg), middle, faint);
    [c[0], c[1], c[2], 255]
}

/// Faint text (hints, times) on the surfaces and their pop-ups.
pub fn ink_dim() -> [u8; 4] {
    match get().material {
        Material::Gold => [120, 92, 36, 255],
        Material::Metal | Material::Holo if dark_ink().is_some() => [92, 94, 100, 255],
        Material::Pack(p) if p.text.is_some() => packed_ink(p, 0.35),
        _ => theme::text_dim(),
    }
}

/// The text colour at alpha `a`: boxes, dividers and hover shades on the pop-ups.
pub fn ink_tint(a: u8) -> Color {
    match dark_ink() {
        Some(c) => Color::from_rgba8(c[0], c[1], c[2], a),
        None => theme::tint(a),
    }
}

/// Secondary text on the pills (the date).
pub fn ink_soft() -> [u8; 4] {
    let st = get();
    match st.material {
        Material::Gold => [96, 68, 18, 255],
        Material::Metal => [62, 64, 70, 255],
        Material::Holo if st.holo == Holo::Cd => [62, 64, 70, 255],
        Material::Pack(p) if p.text.is_some() => packed_ink(p, 0.18),
        _ => theme::text_soft(),
    }
}

/// The tint, like the colour blend mode: each pixel takes the tint colour's hue and saturation and
/// keeps its own lightness (gold stays shiny, carbon stays woven), `tint` % of the way, only inside
/// the shape (`mask`). Done by hand on one layer's own pixels, so layers drawn over each other
/// aren't tinted twice.
fn tint(pm: &mut Pixmap, mask: &Mask, st: &Style, th: &theme::Theme) {
    if st.tint == 0 {
        return;
    }
    let c = match st.tint_with {
        TintWith::Accent => th.accent,
        TintWith::Panel => th.panel,
        TintWith::Custom(c) => c,
    };
    let c = [c[0] as f32 / 255., c[1] as f32 / 255., c[2] as f32 / 255.];
    let amount = st.tint.min(100) as f32 / 100.;
    for (p, &cov) in pm.pixels_mut().iter_mut().zip(mask.data()) {
        let a = p.alpha();
        if a == 0 || cov == 0 {
            continue;
        }
        let af = a as f32 / 255.;
        let src = [p.red() as f32 / 255. / af, p.green() as f32 / 255. / af, p.blue() as f32 / 255. / af];
        let out = set_lum(c, lum(src));
        let k = amount * cov as f32 / 255.;
        let ch = |i: usize| (((src[i] * (1. - k) + out[i] * k).clamp(0., 1.) * af * 255.).round() as u8).min(a);
        if let Some(q) = PremultipliedColorU8::from_rgba(ch(0), ch(1), ch(2), a) {
            *p = q;
        }
    }
}

fn lum(c: [f32; 3]) -> f32 {
    0.3 * c[0] + 0.59 * c[1] + 0.11 * c[2]
}

/// `c` moved to lightness `l`, kept in gamut (the colour blend mode's SetLum).
fn set_lum(c: [f32; 3], l: f32) -> [f32; 3] {
    let d = l - lum(c);
    let mut c = [c[0] + d, c[1] + d, c[2] + d];
    let l = lum(c);
    let n = c[0].min(c[1]).min(c[2]);
    let x = c[0].max(c[1]).max(c[2]);
    if n < 0. {
        for v in &mut c {
            *v = l + (*v - l) * l / (l - n);
        }
    }
    if x > 1. {
        for v in &mut c {
            *v = l + (*v - l) * (1. - l) / (x - l);
        }
    }
    c
}

/// Which part of a material: everything that stays put (cached), or what follows the pointer.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Layer {
    Base,
    Light,
}

/// What a cached surface was drawn for: any change draws it again.
#[derive(Clone, Copy, PartialEq)]
struct Key {
    band: bool,
    kind: Kind,
    rect: [f32; 4],
    sx: f32,
    sy: f32,
    style: Style,
    theme: theme::Theme,
    hover: bool,
    /// The Fade band's spots (see `band`), hashed.
    spots: u64,
}

/// A surface's base layer, drawn once: its own pixmap in pixel coordinates (`origin` is where its
/// (0, 0) goes, apart from the caller's translation, which is rounded to whole pixels; that's how the
/// dock slides in without drawing again).
struct Cached {
    key: Key,
    base: Pixmap,
    mask: Mask,
    path: Path,
    origin: (i32, i32),
    local: Transform,
    /// The last light layer and where its light was: surfaces the pointer isn't near keep theirs.
    lit: Option<((f32, f32), Pixmap)>,
}

thread_local! {
    static CACHE: RefCell<Vec<Cached>> = const { RefCell::new(Vec::new()) };
}

/// Draws one surface's background in `r` (logical pixels; `t` scales to the pixmap).
pub fn surface(pm: &mut Pixmap, t: Transform, r: Rect, kind: Kind, hover: bool, pointer: Option<(f32, f32)>) {
    if get().shape == Shape::Fade {
        // The band (see `band`) is the background; hover is a soft glow.
        if hover {
            let radius = r.height().min(r.width()) / 2.;
            pm.fill_path(&rounded_rect(r, radius), &solid(theme::tint(30)), FillRule::Winding, t, None);
        }
        return;
    }
    draw_cached(pm, t, r, kind, None, hover, pointer);
}

/// The Fade shape's band in `area`: the material, fading out away from the screen edge (the top for
/// the bar, the left for the dock), strongest around `spots` (where the pills or the dock's panel
/// would be) and softening away from them along the edge. No spots: even along the whole edge.
pub fn band(pm: &mut Pixmap, t: Transform, area: Rect, kind: Kind, pointer: Option<(f32, f32)>, spots: &[Rect]) {
    draw_cached(pm, t, area, kind, Some(spots), false, pointer);
}

/// `band` under what's already in `pm` (the bar draws its pills first: they are the spots).
pub fn band_under(pm: &mut Pixmap, t: Transform, area: Rect, kind: Kind, pointer: Option<(f32, f32)>, spots: &[Rect]) {
    let Some(mut under) = Pixmap::new(pm.width(), pm.height()) else { return };
    band(&mut under, t, area, kind, pointer, spots);
    blend_over(&mut under, 0, 0, pm);
    *pm = under;
}

fn hash_spots(spots: &[Rect]) -> u64 {
    let mut h: u64 = 0xcbf2_9ce4_8422_2325;
    for r in spots {
        for v in [r.left(), r.top(), r.right(), r.bottom()] {
            h = (h ^ v.to_bits() as u64).wrapping_mul(0x0100_0000_01b3);
        }
    }
    h
}

/// The cached surface for `key` (drawn now if it isn't), passed to `f`.
fn cached<R>(key: Key, r: Rect, kind: Kind, spots: &[Rect], st: &Style, th: &theme::Theme, f: impl FnOnce(&mut Cached) -> R) -> Option<R> {
    CACHE.with(|cache| {
        let mut cache = cache.borrow_mut();
        let i = match cache.iter().position(|c| c.key == key) {
            Some(i) => i,
            None => {
                let c = build(key, r, kind, spots, st, th)?;
                // Two outputs' bars and docks, with and without hover, pop-ups: a couple of dozen.
                if cache.len() >= 32 {
                    cache.remove(0);
                }
                cache.push(c);
                cache.len() - 1
            }
        };
        Some(f(&mut cache[i]))
    })
}

/// A pop-up's background in the bar style (quick settings, the notification list and pop-ups, the
/// dock's menus), so it matches the pill or dock it comes from. The material is drawn once for the
/// pop-up's whole size `full` and cached; `r` is where its shape is now (the open animation grows
/// it out of the pill) and `radius` the corners of the rounded shapes.
pub fn popup(pm: &mut Pixmap, t: Transform, full: Rect, r: Rect, radius: f32) {
    let st = get();
    let th = theme::get();
    let key = Key {
        band: false,
        kind: Kind::Popup,
        rect: [full.left(), full.top(), full.width(), full.height()],
        sx: t.sx,
        sy: t.sy,
        style: st,
        theme: th,
        hover: false,
        spots: 0,
    };
    let Some(mut mask) = Mask::new(pm.width(), pm.height()) else { return };
    let path = popup_path(r, st.shape, radius);
    mask.fill_path(&path, FillRule::Winding, true, t);
    let dry = st.shape == Shape::Brush && st.brush == Brush::Dry;
    if dry {
        dry_brush(&mut mask, t, r, Kind::Popup);
    }
    if st.shape == Shape::Angular {
        if let Some(back) = Rect::from_xywh(r.left() + 3., r.top() + 2.5, r.width(), r.height()) {
            let mut outside = mask.clone();
            outside.invert();
            pm.fill_path(&popup_path(back, st.shape, radius), &solid(theme::accent(255)), FillRule::Winding, t, Some(&outside));
        }
    }
    cached(key, full, Kind::Popup, &[], &st, &th, |c| {
        let (ox, oy) = (t.tx.round() as i32 + c.origin.0, t.ty.round() as i32 + c.origin.1);
        blend_masked(pm, ox, oy, &c.base, &mask);
    });
    if !dry {
        rim(pm, t, r, &path, st.material);
    }
    if st.shape == Shape::Angular {
        stroke(pm, t, &path, &solid(theme::tint(235)), 1.5);
    }
}

/// A pop-up's outline for `shape`: pills and the Fade shape get rounded corners of `radius`.
fn popup_path(r: Rect, shape: Shape, radius: f32) -> Path {
    let short = r.width().min(r.height());
    let (l, top, rt, b) = (r.left(), r.top(), r.right(), r.bottom());
    match shape {
        Shape::Pill | Shape::Fade => rounded_rect(r, radius.min(short / 2.)),
        Shape::Square => rounded_rect(r, 4f32.min(short / 2.)),
        Shape::Chamfer => {
            let c = (short * 0.3).min(14.);
            poly(&[(l + c, top), (rt, top), (rt, b - c), (rt - c, b), (l, b), (l, top + c)])
        }
        Shape::Angular => {
            let k = (short * 0.36).min(10.);
            poly(&[(l + k, top + 1.), (rt, top), (rt - k, b), (l, b - 0.5)])
        }
        Shape::Brush => brush_box(r),
        Shape::Pack(p) => p.menu(r),
    }
}

/// A painted box: a rectangle with cut corners whose edges wobble like a wide brush's.
fn brush_box(r: Rect) -> Path {
    let mut rng = Rng::new(r);
    let c = 8f32.min(r.width() / 2.).min(r.height() / 2.);
    let (l, top, rt, b) = (r.left(), r.top(), r.right(), r.bottom());
    let sides = [
        ((l + c, top), (rt - c, top), (0., 1.)),
        ((rt, top + c), (rt, b - c), (-1., 0.)),
        ((rt - c, b), (l + c, b), (0., -1.)),
        ((l, b - c), (l, top + c), (1., 0.)),
    ];
    let mut pts = Vec::new();
    for ((x0, y0), (x1, y1), (nx, ny)) in sides {
        let len = ((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0)).sqrt();
        let n = (len / 9.).ceil().max(1.) as usize;
        for i in 0..=n {
            let u = i as f32 / n as f32;
            // Inwards only, so the box stays inside `r`.
            let j = rng.f() * 2.2;
            pts.push((x0 + (x1 - x0) * u + nx * j, y0 + (y1 - y0) * u + ny * j));
        }
    }
    poly(&pts)
}

/// `src` over `dst` like `blend_over`, its alpha times `mask` (which is `dst`'s size).
fn blend_masked(dst: &mut Pixmap, ox: i32, oy: i32, src: &Pixmap, mask: &Mask) {
    if mask.width() != dst.width() || mask.height() != dst.height() {
        return;
    }
    let (dw, dh) = (dst.width() as i32, dst.height() as i32);
    let (sw, sh) = (src.width() as i32, src.height() as i32);
    let (xs, xe) = (0.max(-ox), sw.min(dw - ox));
    let (ys, ye) = (0.max(-oy), sh.min(dh - oy));
    if xs >= xe || ys >= ye {
        return;
    }
    let s = src.data();
    let md = mask.data();
    let d = dst.data_mut();
    for y in ys..ye {
        for x in xs..xe {
            let di = ((y + oy) * dw + x + ox) as usize;
            let m = md[di] as u32;
            if m == 0 {
                continue;
            }
            let si = ((y * sw + x) * 4) as usize;
            let sa = s[si + 3] as u32 * m / 255;
            if sa == 0 {
                continue;
            }
            let ia = 255 - sa;
            for k in 0..4 {
                let sc = s[si + k] as u32 * m / 255;
                d[di * 4 + k] = (sc + (d[di * 4 + k] as u32 * ia + 127) / 255).min(255) as u8;
            }
        }
    }
}

/// The Fade band's coverage: from the screen edge outwards 1 → 0.75 (at 45 %) → 0; along the edge
/// 1 over each spot, easing to 0 over `spread` beyond it (no spots: 1 everywhere).
fn band_mask(w: u32, h: u32, local: Transform, r: Rect, kind: Kind, spots: &[Rect]) -> Mask {
    let mut mask = Mask::new(w, h).unwrap_or_else(|| Mask::new(1, 1).unwrap());
    if mask.width() != w {
        return mask;
    }
    let spread = match kind {
        Kind::Dock => 140.,
        _ => 110.,
    };
    let data = mask.data_mut();
    for y in 0..h {
        let ly = (y as f32 + 0.5 - local.ty) / local.sy;
        for x in 0..w {
            let lx = (x as f32 + 0.5 - local.tx) / local.sx;
            let (across, along) = match kind {
                Kind::Dock => ((lx - r.left()) / r.width(), ly),
                _ => ((ly - r.top()) / r.height(), lx),
            };
            if !(0. ..1.).contains(&across) {
                continue;
            }
            let fade = if across < 0.45 { 1. - across / 0.45 * 0.255 } else { 0.745 * (1. - (across - 0.45) / 0.55) };
            let weight = if spots.is_empty() {
                1.
            } else {
                spots
                    .iter()
                    .map(|s| {
                        let (a0, a1) = match kind {
                            Kind::Dock => (s.top(), s.bottom()),
                            _ => (s.left(), s.right()),
                        };
                        let d = (a0 - along).max(along - a1).max(0.) / spread;
                        let k = (1. - d).max(0.);
                        k * k * (3. - 2. * k)
                    })
                    .fold(0f32, f32::max)
            };
            data[(y * w + x) as usize] = (fade * weight * 255.).round() as u8;
        }
    }
    mask
}

/// The cached base, then (for materials with one) the light layer, drawn fresh: only near the light,
/// so a redraw on pointer motion costs little.
fn draw_cached(
    pm: &mut Pixmap,
    t: Transform,
    r: Rect,
    kind: Kind,
    spots: Option<&[Rect]>,
    hover: bool,
    pointer: Option<(f32, f32)>,
) {
    let st = get();
    let th = theme::get();
    let key = Key {
        band: spots.is_some(),
        kind,
        rect: [r.left(), r.top(), r.width(), r.height()],
        sx: t.sx,
        sy: t.sy,
        style: st,
        theme: th,
        hover,
        spots: spots.map_or(0, hash_spots),
    };
    cached(key, r, kind, spots.unwrap_or(&[]), &st, &th, |c| {
        let (ox, oy) = (t.tx.round() as i32 + c.origin.0, t.ty.round() as i32 + c.origin.1);
        blend_over(pm, ox, oy, &c.base);
        if has_light(st.material) {
            let light = light_at(r, pointer);
            if c.lit.as_ref().is_none_or(|(at, _)| *at != light) {
                let Some(mut lit) = Pixmap::new(c.base.width(), c.base.height()) else { return };
                material(&mut lit, c.local, r, &c.path, &c.mask, st.material, kind, hover, false, pointer, Layer::Light);
                tint(&mut lit, &c.mask, &st, &th);
                c.lit = Some((light, lit));
            }
            if let Some((_, lit)) = &c.lit {
                blend_over(pm, ox, oy, lit);
            }
        }
    });
}

#[cfg(test)]
fn clear_cache() {
    CACHE.with(|c| c.borrow_mut().clear());
}

/// Draws a surface's base layer into its own pixmap.
fn build(key: Key, r: Rect, kind: Kind, spots: &[Rect], st: &Style, th: &theme::Theme) -> Option<Cached> {
    // Room for what sticks out: the angular plate, the neon tube's glow, rims.
    let m = if key.band || kind == Kind::Popup { 0. } else { 8. };
    let (sx, sy) = (key.sx, key.sy);
    let x0 = ((r.left() - m) * sx).floor();
    let y0 = ((r.top() - m) * sy).floor();
    let x1 = ((r.right() + m) * sx).ceil();
    let y1 = ((r.bottom() + m) * sy).ceil();
    let (w, h) = (((x1 - x0) as u32).max(1), ((y1 - y0) as u32).max(1));
    let local = Transform::from_scale(sx, sy).post_translate(-x0, -y0);
    let mut base = Pixmap::new(w, h)?;
    if kind == Kind::Popup {
        let path = rect_path(r);
        let mut mask = Mask::new(w, h)?;
        mask.fill_path(&path, FillRule::Winding, false, local);
        material(&mut base, local, r, &path, &mask, st.material, kind, false, false, None, Layer::Base);
        material(&mut base, local, r, &path, &mask, st.material, kind, false, false, None, Layer::Light);
        tint(&mut base, &mask, st, th);
        return Some(Cached {
            key,
            base,
            mask,
            path,
            origin: (x0 as i32, y0 as i32),
            local,
            lit: None,
        });
    }
    let (path, mask) = if key.band {
        let path = rect_path(r);
        let mask = band_mask(w, h, local, r, kind, spots);
        material(&mut base, local, r, &path, &mask, st.material, kind, false, false, None, Layer::Base);
        tint(&mut base, &mask, st, th);
        (path, mask)
    } else {
        let path = shape_path(r, st.shape, kind);
        let mut mask = Mask::new(w, h)?;
        mask.fill_path(&path, FillRule::Winding, true, local);
        let dry = st.shape == Shape::Brush && st.brush == Brush::Dry;
        if dry {
            dry_brush(&mut mask, local, r, kind);
        }
        if st.shape == Shape::Angular {
            // The offset plate behind, in the accent colour; only where it sticks out, so see-through
            // materials don't turn the colour of the plate.
            if let Some(back) = Rect::from_xywh(r.left() + 3., r.top() + 2.5, r.width(), r.height()) {
                let mut outside = mask.clone();
                outside.invert();
                base.fill_path(&shape_path(back, st.shape, kind), &solid(theme::accent(255)), FillRule::Winding, local, Some(&outside));
            }
        }
        // No outlines on a dry stroke: a crisp rim would undo the texture.
        material(&mut base, local, r, &path, &mask, st.material, kind, key.hover, !dry, None, Layer::Base);
        tint(&mut base, &mask, st, th);
        if key.hover && st.material != Material::Flat {
            fill_masked(&mut base, local, r, &solid(theme::tint(26)), &mask);
        }
        match st.shape {
            Shape::Angular => stroke(&mut base, local, &path, &solid(theme::tint(235)), 1.5),
            _ if kind == Kind::Dock && st.material == Material::Flat => {
                stroke(&mut base, local, &path, &solid(theme::tint(36)), 1.)
            }
            _ => {}
        }
        (path, mask)
    };
    Some(Cached {
        key,
        base,
        mask,
        path,
        origin: (x0 as i32, y0 as i32),
        local,
        lit: None,
    })
}

fn shape_path(r: Rect, shape: Shape, kind: Kind) -> Path {
    let (l, top, rt, b) = (r.left(), r.top(), r.right(), r.bottom());
    let short = r.width().min(r.height());
    match shape {
        Shape::Pill | Shape::Fade => match kind {
            Kind::Pill | Kind::Popup => rounded_rect(r, r.height() / 2.),
            Kind::Dock => rounded_rect(r, crate::dock::RADIUS),
        },
        Shape::Square => rounded_rect(r, 4.),
        Shape::Brush => brush_path(r, kind),
        Shape::Pack(p) => match kind {
            Kind::Dock => p.dock(r).unwrap_or_else(|| rounded_rect(r, crate::dock::RADIUS)),
            _ => p.pill(r).unwrap_or_else(|| rounded_rect(r, r.height() / 2.)),
        },
        Shape::Chamfer => {
            let c = (short * 0.3).min(10.);
            poly(&[(l + c, top), (rt, top), (rt, b - c), (rt - c, b), (l, b), (l, top + c)])
        }
        Shape::Angular => {
            let k = (short * 0.36).min(14.);
            if r.width() >= r.height() {
                // A slanted quad, a little uneven like a cut-out.
                poly(&[(l + k, top + 1.), (rt, top), (rt - k, b), (l, b - 0.5)])
            } else {
                poly(&[(l, top + k), (rt, top + 1.), (rt - 0.5, b - k), (l, b)])
            }
        }
    }
}

/// The brush stroke's outline: a blunt, slightly bulging start, edges that wobble a little, the
/// stroke thinning towards a tail split into bristle tips. Left to right for the bar's pills, top to
/// bottom for the dock; it stays inside `r` (the pill's text is laid out for `r`).
fn brush_path(r: Rect, kind: Kind) -> Path {
    let mut rng = Rng::new(r);
    // Work in (along, across) and map back: along = x for pills, y for the dock.
    let (a0, len, c0, thick) = match kind {
        Kind::Pill | Kind::Popup => (r.left(), r.width(), r.top(), r.height()),
        Kind::Dock => (r.top(), r.height(), r.left(), r.width()),
    };
    let map = |a: f32, c: f32| match kind {
        Kind::Pill | Kind::Popup => (a, c),
        Kind::Dock => (c, a),
    };
    let half = thick / 2.;
    let mid = c0 + half;
    let cap = half * 0.9;
    let n = ((len / 6.).ceil() as usize).max(6);
    // A slow wobble of the centre line and of each edge (two sines with random phases).
    let (p1, p2, p3) = (rng.f() * 6.28, rng.f() * 6.28, rng.f() * 6.28);
    let width_at = |u: f32| {
        let swell = 1. + 0.05 * (u * 3.1 + p3).sin();
        // Thinning over the last 18 %.
        let taper = if u > 0.82 { 1. - ((u - 0.82) / 0.18) * 0.55 } else { 1. };
        half * 0.94 * swell * taper
    };
    let mut top = Vec::with_capacity(n + 1);
    let mut bottom = Vec::with_capacity(n + 1);
    for i in 0..=n {
        let u = i as f32 / n as f32;
        let a = a0 + cap + u * (len - cap - half * 0.15);
        let centre = mid + (u * 4.7 + p1).sin() * half * 0.05;
        let w = width_at(u);
        top.push(map(a, centre - w + (u * 13. + p2).sin() * 0.5 + (rng.f() - 0.5) * 0.6));
        bottom.push(map(a, centre + w + (u * 11. + p1).sin() * 0.5 + (rng.f() - 0.5) * 0.6));
    }
    let mut pb = PathBuilder::new();
    let first = top[0];
    pb.move_to(first.0, first.1);
    for p in &top[1..] {
        pb.line_to(p.0, p.1);
    }
    // The tail: three bristle tips between the last top and bottom points, at most 10 px deep (a
    // wide stroke, the dock, would get teeth otherwise).
    let end = a0 + len;
    let wl = width_at(1.);
    let tip = half.min(10.);
    for (da, dc) in [(0., -0.55), (-tip * 0.35, -0.15), (-tip * 0.05, 0.2), (-tip * 0.45, 0.55)] {
        let (x, y) = map(end + da - (rng.f()) * 1.5, mid + dc * wl * 1.6);
        pb.line_to(x, y);
    }
    for p in bottom.iter().rev() {
        pb.line_to(p.0, p.1);
    }
    // The start: where the brush was pressed down, a round blot, a little lumpy.
    let ca = a0 + cap;
    for k in 1..8 {
        let ang = std::f32::consts::FRAC_PI_2 + k as f32 / 8. * std::f32::consts::PI;
        let rad = half * (0.97 + (rng.f() - 0.5) * 0.08);
        let (x, y) = map(ca + ang.cos() * cap.min(rad), mid + ang.sin() * rad);
        pb.line_to(x, y);
    }
    pb.close();
    pb.finish().unwrap_or_else(|| rect_path(r))
}

/// Dry brush: thins `mask` (already the stroke's shape) along bristle lines, more and more towards
/// the end of the stroke, with a few bristles running out of ink early.
fn dry_brush(mask: &mut Mask, t: Transform, r: Rect, kind: Kind) {
    let (mw, mh) = (mask.width() as i32, mask.height() as i32);
    // The rect in mask pixels (t is a scale and a translation).
    let x0 = ((r.left() * t.sx + t.tx).floor() as i32).clamp(0, mw);
    let x1 = ((r.right() * t.sx + t.tx).ceil() as i32).clamp(0, mw);
    let y0 = ((r.top() * t.sy + t.ty).floor() as i32).clamp(0, mh);
    let y1 = ((r.bottom() * t.sy + t.ty).ceil() as i32).clamp(0, mh);
    if x1 <= x0 || y1 <= y0 {
        return;
    }
    let (along0, along1, across0, across1) = match kind {
        Kind::Pill | Kind::Popup => (x0, x1, y0, y1),
        Kind::Dock => (y0, y1, x0, x1),
    };
    let mut rng = Rng::new(r);
    let bristles = (across1 - across0) as usize;
    // Per bristle line: how much ink it carries, and where (0..1 along) it runs dry.
    let mut ink = Vec::with_capacity(bristles);
    let mut v = 0.9;
    for _ in 0..bristles {
        // A random walk, so neighbouring lines are alike (bristles clump).
        v = (v + (rng.f() - 0.5) * 0.45).clamp(0.55, 1.);
        let dry_at = if rng.f() < 0.22 { 0.45 + rng.f() * 0.5 } else { 1.1 };
        ink.push((v, dry_at, rng.f() * 100.));
    }
    let data = mask.data_mut();
    let span = (along1 - along0).max(1) as f32;
    for (i, (amount, dry_at, phase)) in ink.into_iter().enumerate() {
        let c = across0 + i as i32;
        for a in along0..along1 {
            let u = (a - along0) as f32 / span;
            // Less ink further along; past `dry_at` only specks.
            let mut k = amount * (1. - 0.3 * u * u);
            if u > dry_at {
                k *= 0.12 + 0.3 * ((a as f32 * 0.9 + phase).sin() * 0.5 + 0.5);
            }
            // A little grain.
            k *= 0.88 + 0.12 * ((a as f32 * 0.37 + phase).sin() * (a as f32 * 0.11 + phase * 0.3).cos());
            let (x, y) = match kind {
                Kind::Pill | Kind::Popup => (a, c),
                Kind::Dock => (c, a),
            };
            let idx = (y * mw + x) as usize;
            data[idx] = (data[idx] as f32 * k.clamp(0., 1.)) as u8;
        }
    }
}

/// Where the light comes from: the pointer if it's near `r`, else the upper left.
fn light_at(r: Rect, pointer: Option<(f32, f32)>) -> (f32, f32) {
    let (w, h) = (r.width(), r.height());
    pointer
        .filter(|(x, y)| (x - (r.left() + w / 2.)).abs() < w / 2. + 60. && (y - (r.top() + h / 2.)).abs() < h / 2. + 60.)
        .unwrap_or((r.left() + w * 0.3, r.top()))
}

#[allow(clippy::too_many_arguments)]
fn material(
    pm: &mut Pixmap,
    t: Transform,
    r: Rect,
    path: &Path,
    mask: &Mask,
    m: Material,
    kind: Kind,
    hover: bool,
    edges: bool,
    pointer: Option<(f32, f32)>,
    layer: Layer,
) {
    let base = layer == Layer::Base;
    let popup = kind == Kind::Popup;
    let a: u8 = if popup {
        240
    } else if hover {
        225
    } else {
        200
    };
    let (w, h) = (r.width(), r.height());
    let light = light_at(r, pointer);
    let mut rng = Rng::new(r);
    match m {
        Material::Flat => {
            if base {
                fill_masked(pm, t, r, &solid(theme::panel(a)), mask);
            }
        }
        Material::Glass => {
            if !base {
                // A soft light where the pointer is.
                glow(pm, t, r, mask, light, (w.min(h) * 3.).max(40.), [255, 255, 255], 46.);
                return;
            }
            // See-through on the pills; nearly solid on pop-ups, whose text sits over windows.
            let glass = if popup { 0.86 } else { 0.42 };
            fill_masked(pm, t, r, &solid(theme::panel((a as f32 * glass) as u8)), mask);
            // Sheen on the upper part (the left of the dock).
            let (top, left) = (r.top(), r.left());
            each_pixel(pm, t, r, mask, |lx, ly, px, cov| {
                let u = match kind {
                    Kind::Pill | Kind::Popup => (ly - top) / (h * 0.6),
                    Kind::Dock => (lx - left) / (w * 0.6),
                };
                if u < 1. {
                    over(px, [255, 255, 255], 58. / 255. * (1. - u.max(0.)) * cov);
                }
            });
        }
        Material::Holo if get().holo == Holo::Cd => {
            if base {
                cd_base(pm, t, r, mask, kind);
            } else {
                cd_band(pm, t, r, mask, kind, light);
            }
        }
        Material::Holo => {
            if base {
                fill_masked(pm, t, r, &solid(theme::panel(a)), mask);
                return;
            }
            // Rainbow foil, shifted by where the light is.
            foil_rainbow(pm, t, r, mask, light, if popup { 70 } else { 120 });
            // A bright diagonal glint at the light.
            let (g0, g1, centre, reach) = match kind {
                Kind::Pill | Kind::Popup => (
                    Point::from_xy(light.0 - 26., r.top()),
                    Point::from_xy(light.0 + 26., r.bottom()),
                    (light.0, r.top() + h / 2.),
                    26. + h,
                ),
                Kind::Dock => (
                    Point::from_xy(r.left(), light.1 - 26.),
                    Point::from_xy(r.right(), light.1 + 26.),
                    (r.left() + w / 2., light.1),
                    26. + w,
                ),
            };
            let (gx, gy, vx, vy) = (g0.x, g0.y, g1.x - g0.x, g1.y - g0.y);
            let inv = 1. / (vx * vx + vy * vy);
            if let Some(area) = near(r, centre, reach) {
                each_pixel(pm, t, area, mask, |lx, ly, px, cov| {
                    let u = ((lx - gx) * vx + (ly - gy) * vy) * inv;
                    let k = 1. - (2. * u - 1.).abs();
                    if k > 0. {
                        over(px, [255, 255, 255], 110. / 255. * k * cov);
                    }
                });
            }
            // Sparkles.
            let n = ((w * h) / 140.) as usize;
            let mut pb = PathBuilder::new();
            for _ in 0..n {
                let (x, y) = (r.left() + rng.f() * w, r.top() + rng.f() * h);
                pb.push_circle(x, y, 0.35 + rng.f() * 0.55);
            }
            if let Some(p) = pb.finish() {
                pm.fill_path(&p, &solid(Color::from_rgba8(255, 255, 255, 170)), FillRule::Winding, t, Some(mask));
            }
        }
        Material::Gold => {
            if !base {
                glow(pm, t, r, mask, light, w.min(h).max(40.) * 1.6, [255, 250, 220], 120.);
                return;
            }
            if let Some(sh) = linear(
                Point::from_xy(r.left(), r.top()),
                Point::from_xy(r.right(), r.bottom()),
                &[
                    (0., [138, 100, 23, 255]),
                    (0.3, [232, 194, 90, 255]),
                    (0.5, [184, 137, 44, 255]),
                    (0.72, [245, 215, 122, 255]),
                    (1., [156, 116, 32, 255]),
                ],
            ) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
            // Leaf sheets: patches of slightly different shine (rows offset by half a sheet), seams
            // and the odd crack.
            let cell = 13.;
            let seed = rng.0;
            let (left, top) = (r.left(), r.top());
            each_pixel(pm, t, r, mask, |lx, ly, px, cov| {
                let j = ((ly - top) / cell).floor();
                let off = if (j as i32).rem_euclid(2) == 1 { cell * 0.5 } else { 0. };
                let i = ((lx - left - off) / cell).floor();
                let v = hash01(i as i32, j as i32, seed);
                if v > 0.5 {
                    over(px, [255, 246, 200], (v - 0.5) * 70. / 255. * cov);
                } else {
                    over(px, [90, 60, 10], (0.5 - v) * 60. / 255. * cov);
                }
            });
            let mut seams = PathBuilder::new();
            let rows = (h / cell).ceil() as i32 + 1;
            let cols = (w / cell).ceil() as i32 + 1;
            for j in 0..rows {
                let off = if j % 2 == 1 { cell * 0.5 } else { 0. };
                for i in -1..cols {
                    let (x, y) = (left + i as f32 * cell + off, top + j as f32 * cell);
                    if rng.f() < 0.55 {
                        seams.move_to(x, y + (rng.f() - 0.5) * 1.5);
                        seams.line_to(x + cell, y + (rng.f() - 0.5) * 1.5);
                    }
                    if rng.f() < 0.12 {
                        let (cx, cy) = (x + rng.f() * cell, y + rng.f() * cell);
                        seams.move_to(cx, cy);
                        seams.line_to(cx + (rng.f() - 0.5) * 9., cy + (rng.f() - 0.5) * 7.);
                        seams.line_to(cx + (rng.f() - 0.5) * 14., cy + (rng.f() - 0.5) * 10.);
                    }
                }
            }
            if let Some(p) = seams.finish() {
                let s = Stroke {
                    width: 0.6,
                    ..Default::default()
                };
                pm.stroke_path(&p, &solid(Color::from_rgba8(110, 76, 14, 110)), &s, t, Some(mask));
            }
        }
        Material::Dots => {
            if !base {
                // The accent lights up the dots near the pointer.
                glow(pm, t, r, mask, light, 34., theme::get().accent, 70.);
                return;
            }
            fill_masked(pm, t, r, &solid(theme::panel(a)), mask);
            // An LED panel: a dot every 3 px, every other row a little dimmer.
            let fg = theme::get().fg;
            let (left, top, sx) = (r.left(), r.top(), t.sx);
            each_pixel(pm, t, r, mask, |lx, ly, px, cov| {
                let fx = (lx - left - 1.5).rem_euclid(3.);
                let dx = fx.min(3. - fx);
                for (alpha, off) in [(46., 0.), (30., 1.5)] {
                    let fy = (ly - top - 1.5 - off).rem_euclid(6.);
                    let dy = fy.min(6. - fy);
                    let k = ((0.72 - (dx * dx + dy * dy).sqrt()) * sx + 0.5).clamp(0., 1.);
                    if k > 0. {
                        over(px, fg, alpha / 255. * k * cov);
                    }
                }
            });
        }
        Material::Metal => {
            if !base {
                return;
            }
            let stops: &[(f32, [u8; 4])] = match kind {
                Kind::Pill | Kind::Popup => &[
                    (0., [196, 198, 202, 255]),
                    (0.45, [226, 228, 231, 255]),
                    (0.55, [178, 180, 184, 255]),
                    (1., [146, 148, 152, 255]),
                ],
                Kind::Dock => &[(0., [170, 172, 176, 255]), (0.5, [222, 224, 227, 255]), (1., [160, 162, 166, 255])],
            };
            let (p0, p1) = match kind {
                Kind::Pill | Kind::Popup => (Point::from_xy(0., r.top()), Point::from_xy(0., r.bottom())),
                Kind::Dock => (Point::from_xy(r.left(), 0.), Point::from_xy(r.right(), 0.)),
            };
            if let Some(sh) = linear(p0, p1, stops) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
            // Brushing: thin streaks along the long side, one line of pixels at a time.
            brushing(pm, t, r, mask, kind, &mut rng);
        }
        Material::Neon => {
            if !base {
                return;
            }
            fill_masked(pm, t, r, &solid(theme::panel(a.max(215))), mask);
            // (The glowing tube along the edge is the rim.)
        }
        Material::Pack(p) => {
            if base {
                packed(pm, t, r, mask, p, popup, rng.0);
            } else if let Some((ink, size)) = &p.light {
                let c = ink.rgba(1.);
                glow(pm, t, r, mask, light, *size, [c[0], c[1], c[2]], c[3] as f32);
            }
        }
        Material::Carbon => {
            if !base {
                return;
            }
            fill_masked(pm, t, r, &solid(Color::from_rgba8(20, 20, 23, a.max(225))), mask);
            // The weave: 4 px squares, alternately lit along and across; a diagonal sheen.
            let (left, top) = (r.left(), r.top());
            let inv = 1. / (w * w + h * h);
            each_pixel(pm, t, r, mask, |lx, ly, px, cov| {
                let (x, y) = (lx - left, ly - top);
                let odd = ((x / 4.).floor() as i32 + (y / 4.).floor() as i32).rem_euclid(2) == 1;
                let weave = match odd {
                    false if y.rem_euclid(4.) < 2. => 26.,
                    true if x.rem_euclid(4.) < 2. => 14.,
                    _ => 0.,
                };
                let u = (x * w + y * h) * inv;
                let sheen = if u < 0.5 { 30. * (1. - 2. * u) } else { 18. * (2. * u - 1.) };
                let a = (weave + sheen) / 255.;
                if a > 0. {
                    over(px, [255, 255, 255], a.min(1.) * cov);
                }
            });
        }
    }
    if edges && base {
        rim(pm, t, r, path, m);
    }
}

/// A packaged material's fill, texture, sheen and grain.
fn packed(pm: &mut Pixmap, t: Transform, r: Rect, mask: &Mask, m: Pack<MaterialDef>, popup: bool, seed: u64) {
    if popup {
        // Text sits on it over windows: never more see-through than lnome's own menus.
        let c = m.fill[m.fill.len() / 2].1.rgb();
        let least = if m.fill.iter().all(|(_, i)| i.rgba(1.)[3] > 235) { 0 } else { 215 };
        fill_masked(pm, t, r, &solid(Color::from_rgba8(c[0], c[1], c[2], least)), mask);
    }
    let a = m.angle.to_radians();
    let (dx, dy) = (a.sin(), a.cos());
    let (cx, cy) = (r.left() + r.width() / 2., r.top() + r.height() / 2.);
    let half = (r.width() * dx.abs() + r.height() * dy.abs()) / 2.;
    let stops: Vec<(f32, [u8; 4])> = m.fill.iter().map(|(at, ink)| (*at, ink.rgba(1.))).collect();
    let (from, to) = (Point::from_xy(cx - dx * half, cy - dy * half), Point::from_xy(cx + dx * half, cy + dy * half));
    match linear(from, to, &stops).filter(|_| stops.len() > 1) {
        Some(sh) => fill_masked(pm, t, r, &with_shader(sh), mask),
        None => {
            let c = stops[0].1;
            fill_masked(pm, t, r, &solid(Color::from_rgba8(c[0], c[1], c[2], c[3])), mask);
        }
    }
    let (left, top, h) = (r.left(), r.top(), r.height());
    if let Some(tex) = &m.texture {
        let (tw, th) = (tex.width() as i32, tex.height() as i32);
        let (data, strength) = (tex.data(), m.texture_strength);
        each_pixel(pm, t, r, mask, |lx, ly, px, cov| {
            let (x, y) = (((lx - left) as i32).rem_euclid(tw), ((ly - top) as i32).rem_euclid(th));
            let i = ((y * tw + x) * 4) as usize;
            let a = data[i + 3];
            if a > 0 {
                let un = |v: u8| (v as u32 * 255 / a as u32).min(255) as u8;
                over(px, [un(data[i]), un(data[i + 1]), un(data[i + 2])], a as f32 / 255. * strength * cov);
            }
        });
    }
    if m.sheen > 0. || m.grain > 0. {
        each_pixel(pm, t, r, mask, |lx, ly, px, cov| {
            let up = 1. - ((ly - top) / (h * 0.6)).max(0.);
            if up > 0. && m.sheen > 0. {
                over(px, [255, 255, 255], up * m.sheen * 0.5 * cov);
            }
            if m.grain > 0. {
                let v = hash01((lx * 2.) as i32, (ly * 2.) as i32, seed) - 0.5;
                let c = if v > 0. { [255; 3] } else { [0; 3] };
                over(px, c, v.abs() * m.grain * 0.5 * cov);
            }
        });
    }
}

/// A material's outline, over it: glass's rim light, the metals' edges, the neon tube. Not on the
/// Fade band or a dry brush stroke.
fn rim(pm: &mut Pixmap, t: Transform, r: Rect, path: &Path, m: Material) {
    match m {
        Material::Glass => {
            // Bright at the top, faint below.
            if let Some(sh) = linear(
                Point::from_xy(0., r.top()),
                Point::from_xy(0., r.bottom()),
                &[(0., [255, 255, 255, 170]), (0.5, [255, 255, 255, 40]), (1., [255, 255, 255, 90])],
            ) {
                stroke(pm, t, path, &with_shader(sh), 1.2);
            }
        }
        Material::Holo if get().holo == Holo::Cd => stroke(pm, t, path, &solid(Color::from_rgba8(255, 255, 255, 140)), 1.),
        Material::Gold => stroke(pm, t, path, &solid(Color::from_rgba8(120, 84, 18, 200)), 1.),
        Material::Metal => stroke(pm, t, path, &solid(Color::from_rgba8(255, 255, 255, 120)), 1.),
        Material::Neon => {
            // A glowing tube: wide faint strokes, then the bright core.
            for (width, alpha) in [(9., 18u8), (6., 34), (3.5, 70)] {
                stroke(pm, t, path, &solid(theme::accent(alpha)), width);
            }
            let core = theme::mix(theme::get().accent, [255, 255, 255], 0.45);
            stroke(pm, t, path, &solid(Color::from_rgba8(core[0], core[1], core[2], 255)), 1.4);
        }
        Material::Pack(p) => {
            for (ink, width) in &p.rim {
                let c = ink.rgba(1.);
                stroke(pm, t, path, &solid(Color::from_rgba8(c[0], c[1], c[2], c[3])), *width);
            }
        }
        _ => {}
    }
}

/// The CD's geometry: the disc's centre, off the surface (below a pill, left of the dock), so the
/// surface is a slice of a big disc; the distance to the surface's middle; the surface's thickness.
fn cd_geom(r: Rect, kind: Kind) -> ((f32, f32), f32, f32) {
    let (w, h) = (r.width(), r.height());
    let (c, thin) = match kind {
        Kind::Pill | Kind::Popup => ((r.left() + w / 2., r.bottom() + w.max(h) * 0.7), h),
        Kind::Dock => ((r.left() - h.max(w) * 0.7, r.top() + h / 2.), w),
    };
    let d0 = ((r.left() + w / 2. - c.0).powi(2) + (r.top() + h / 2. - c.1).powi(2)).sqrt();
    (c, d0.max(1.), thin)
}

/// A per-logical-pixel texture for `r` (one pixel of margin), drawn scaled up through `mask`, only
/// over `area` (texture pixels, inclusive).
fn draw_texture(pm: &mut Pixmap, t: Transform, r: Rect, mask: &Mask, tex: &Pixmap, area: (u32, u32, u32, u32)) {
    let p = Paint {
        shader: tiny_skia::Pattern::new(
            tex.as_ref(),
            SpreadMode::Pad,
            tiny_skia::FilterQuality::Bilinear,
            1.,
            Transform::identity(),
        ),
        anti_alias: true,
        ..Default::default()
    };
    // Texture pixel (0, 0) is logical (left - 1, top - 1).
    let tt = t.pre_translate(r.left() - 1., r.top() - 1.);
    let (i0, j0, i1, j1) = area;
    if let Some(rect) = Rect::from_ltrb(i0 as f32, j0 as f32, (i1 + 1) as f32, (j1 + 1) as f32) {
        pm.fill_path(&rect_path(rect), &p, FillRule::Winding, tt, Some(mask));
    }
}

/// The CD's silver: fine concentric tracks round the disc's centre, a soft sheen. Cached.
fn cd_base(pm: &mut Pixmap, t: Transform, r: Rect, mask: &Mask, kind: Kind) {
    let (c, _, _) = cd_geom(r, kind);
    let (tw, th) = (r.width().ceil() as u32 + 2, r.height().ceil() as u32 + 2);
    let Some(mut tex) = Pixmap::new(tw, th) else { return };
    let diag = (r.width() + r.height()).max(1.);
    let pixels = tex.pixels_mut();
    for j in 0..th {
        for i in 0..tw {
            let x = r.left() - 1. + i as f32 + 0.5;
            let y = r.top() - 1. + j as f32 + 0.5;
            let d = ((x - c.0).powi(2) + (y - c.1).powi(2)).sqrt();
            let tracks = 0.02 * (d * 2.3).sin() + 0.014 * (d * 0.71).sin();
            // Lighter towards the upper left.
            let sheen = 0.07 * (1. - ((x - r.left()) + (y - r.top())) / diag);
            let v = ((0.72 + sheen + tracks).clamp(0., 1.) * 255.) as u8;
            let blue = v.saturating_add(6);
            pixels[(j * tw + i) as usize] = PremultipliedColorU8::from_rgba(v, v, blue, 255).unwrap();
        }
    }
    draw_texture(pm, t, r, mask, &tex, (0, 0, tw - 1, th - 1));
}

/// The CD's rainbow: only along the spoke from the disc's centre towards the light, the spectrum
/// running outwards, like a CD tilted under a lamp. Only the pixels near the spoke are computed.
fn cd_band(pm: &mut Pixmap, t: Transform, r: Rect, mask: &Mask, kind: Kind, light: (f32, f32)) {
    let (c, d0, thin) = cd_geom(r, kind);
    let ang = (light.1 - c.1).atan2(light.0 - c.0);
    let (ux, uy) = (ang.cos(), ang.sin());
    // The band's half width as an angle: about 22 px across where the surface is.
    let bw = 22. / d0;
    let (tw, th) = (r.width().ceil() as u32 + 2, r.height().ceil() as u32 + 2);
    let Some(mut tex) = Pixmap::new(tw, th) else { return };
    let (mut i0, mut j0, mut i1, mut j1) = (u32::MAX, u32::MAX, 0, 0);
    let pixels = tex.pixels_mut();
    for j in 0..th {
        for i in 0..tw {
            let x = r.left() - 1. + i as f32 + 0.5;
            let y = r.top() - 1. + j as f32 + 0.5;
            let (dx, dy) = (x - c.0, y - c.1);
            let along = dx * ux + dy * uy;
            if along <= 1. {
                continue;
            }
            // The angle off the spoke (small: tan ≈ angle).
            let da = (dx * uy - dy * ux) / along;
            if da.abs() > bw * 2.6 {
                continue;
            }
            let band = (-(da / bw).powi(2)).exp();
            let hue = ((along - d0) / (thin * 1.3) - da / bw * 0.18).rem_euclid(1.);
            let (sr, sg, sb) = spectrum(hue);
            let a = band * 0.8;
            let ch = |s: f32| ((0.1 + 0.9 * s) * a * 255.).clamp(0., 255.) as u8;
            let a8 = (a * 255.) as u8;
            if let Some(px) = PremultipliedColorU8::from_rgba(ch(sr).min(a8), ch(sg).min(a8), ch(sb).min(a8), a8) {
                pixels[(j * tw + i) as usize] = px;
            }
            (i0, j0, i1, j1) = (i0.min(i), j0.min(j), i1.max(i), j1.max(j));
        }
    }
    if i0 <= i1 && j0 <= j1 {
        // One pixel more each side: bilinear filtering reaches that far.
        let area = (i0.saturating_sub(1), j0.saturating_sub(1), (i1 + 1).min(tw - 1), (j1 + 1).min(th - 1));
        draw_texture(pm, t, r, mask, &tex, area);
    }
}

/// A rainbow, 0..1 round the colour wheel, a little pastel (diffraction colours aren't neon).
fn spectrum(h: f32) -> (f32, f32, f32) {
    let f = |n: f32| {
        let k = (n + h * 6.) % 6.;
        1. - (k.min(4. - k).clamp(0., 1.))
    };
    let (r, g, b) = (f(5.), f(3.), f(1.));
    (0.25 + 0.75 * r, 0.25 + 0.75 * g, 0.25 + 0.75 * b)
}

// ---- helpers ------------------------------------------------------------------------------------

fn solid(c: Color) -> Paint<'static> {
    let mut p = Paint::default();
    p.set_color(c);
    p.anti_alias = true;
    p
}

fn with_shader(shader: Shader<'static>) -> Paint<'static> {
    Paint {
        shader,
        anti_alias: true,
        ..Default::default()
    }
}

fn stops(s: &[(f32, [u8; 4])]) -> Vec<GradientStop> {
    s.iter()
        .map(|(pos, c)| GradientStop::new(*pos, Color::from_rgba8(c[0], c[1], c[2], c[3])))
        .collect()
}

fn linear(a: Point, b: Point, s: &[(f32, [u8; 4])]) -> Option<Shader<'static>> {
    linear_mode(a, b, s, SpreadMode::Pad)
}

fn linear_mode(a: Point, b: Point, s: &[(f32, [u8; 4])], mode: SpreadMode) -> Option<Shader<'static>> {
    LinearGradient::new(a, b, stops(s), mode, Transform::identity())
}

fn rect_path(r: Rect) -> Path {
    PathBuilder::from_rect(r)
}

/// The pixels of `pm` under `r` (a little larger, for anti-aliasing), clamped; `t` is a scale and a
/// translation.
fn px_bounds(pm: &Pixmap, t: Transform, r: Rect) -> (u32, u32, u32, u32) {
    let (w, h) = (pm.width() as f32, pm.height() as f32);
    let x0 = ((r.left() - 2.) * t.sx + t.tx).floor().clamp(0., w) as u32;
    let x1 = ((r.right() + 2.) * t.sx + t.tx).ceil().clamp(0., w) as u32;
    let y0 = ((r.top() - 2.) * t.sy + t.ty).floor().clamp(0., h) as u32;
    let y1 = ((r.bottom() + 2.) * t.sy + t.ty).ceil().clamp(0., h) as u32;
    (x0, y0, x1, y1)
}

/// Calls `f(x, y, pixel, coverage)` for each pixel of `pm` under `r` that `mask` covers (`x`, `y`:
/// the pixel's centre in logical coordinates; `pixel`: its 4 premultiplied RGBA bytes). For
/// textures that would be thousands of shapes for tiny-skia. `mask` must be `pm`'s size.
fn each_pixel(pm: &mut Pixmap, t: Transform, r: Rect, mask: &Mask, mut f: impl FnMut(f32, f32, &mut [u8], f32)) {
    if mask.width() != pm.width() || mask.height() != pm.height() {
        return;
    }
    let (x0, y0, x1, y1) = px_bounds(pm, t, r);
    let w = pm.width();
    let md = mask.data();
    let data = pm.data_mut();
    for y in y0..y1 {
        let ly = (y as f32 + 0.5 - t.ty) / t.sy;
        for x in x0..x1 {
            let i = (y * w + x) as usize;
            let cov = md[i];
            if cov == 0 {
                continue;
            }
            let lx = (x as f32 + 0.5 - t.tx) / t.sx;
            f(lx, ly, &mut data[i * 4..i * 4 + 4], cov as f32 / 255.);
        }
    }
}

/// Colour `c` at alpha `a` (0..1) over a premultiplied pixel.
#[inline]
fn over(px: &mut [u8], c: [u8; 3], a: f32) {
    let ia = 1. - a;
    for k in 0..3 {
        px[k] = (c[k] as f32 * a + px[k] as f32 * ia + 0.5) as u8;
    }
    px[3] = (255. * a + px[3] as f32 * ia + 0.5) as u8;
}

/// `src` over `dst` with its (0, 0) at (`ox`, `oy`): premultiplied source-over, skipping clear pixels.
fn blend_over(dst: &mut Pixmap, ox: i32, oy: i32, src: &Pixmap) {
    let (dw, dh) = (dst.width() as i32, dst.height() as i32);
    let (sw, sh) = (src.width() as i32, src.height() as i32);
    let (xs, xe) = (0.max(-ox), sw.min(dw - ox));
    let (ys, ye) = (0.max(-oy), sh.min(dh - oy));
    if xs >= xe || ys >= ye {
        return;
    }
    let s = src.data();
    let d = dst.data_mut();
    for y in ys..ye {
        for x in xs..xe {
            let si = ((y * sw + x) * 4) as usize;
            let sa = s[si + 3];
            if sa == 0 {
                continue;
            }
            let di = (((y + oy) * dw + x + ox) * 4) as usize;
            if sa == 255 {
                d[di..di + 4].copy_from_slice(&s[si..si + 4]);
                continue;
            }
            let ia = 255 - sa as u32;
            for k in 0..4 {
                d[di + k] = (s[si + k] as u32 + (d[di + k] as u32 * ia + 127) / 255) as u8;
            }
        }
    }
}

/// 0..1 from a cell's coordinates and a seed.
fn hash01(i: i32, j: i32, seed: u64) -> f32 {
    let mut x = (i as i64 as u64).wrapping_mul(0x9E37_79B9_7F4A_7C15) ^ (j as i64 as u64).wrapping_mul(0xC2B2_AE3D_27D4_EB4F) ^ seed;
    x ^= x >> 33;
    x = x.wrapping_mul(0xFF51_AFD7_ED55_8CCD);
    x ^= x >> 33;
    (x >> 40) as f32 / (1u64 << 24) as f32
}

/// The holographic foil's rainbow, a little see-through, in diagonal bands that move with the light.
/// Drawn first into the (clear) light layer.
fn foil_rainbow(pm: &mut Pixmap, t: Transform, r: Rect, mask: &Mask, light: (f32, f32), alpha: u32) {
    let (w, h) = (r.width(), r.height());
    let shift = (light.0 - r.left()) / w.max(1.);
    let span = w.max(h) * 0.9;
    let x0 = r.left() - span * shift;
    let (dx, dy) = (span, h + span * 0.3);
    let inv = 1. / (dx * dx + dy * dy);
    const STOPS: [(f32, [u8; 3]); 7] = [
        (0., [255, 110, 199]),
        (0.17, [255, 230, 109]),
        (0.34, [124, 255, 203]),
        (0.5, [110, 203, 255]),
        (0.67, [178, 141, 255]),
        (0.84, [255, 140, 180]),
        (1., [255, 110, 199]),
    ];
    let mut lut = [[0u8; 3]; 256];
    for (i, c) in lut.iter_mut().enumerate() {
        let u = i as f32 / 255.;
        let k = STOPS.iter().rposition(|(pos, _)| *pos <= u).unwrap_or(0).min(STOPS.len() - 2);
        let ((p0, c0), (p1, c1)) = (STOPS[k], STOPS[k + 1]);
        let f = ((u - p0) / (p1 - p0)).clamp(0., 1.);
        *c = [0, 1, 2].map(|j| (c0[j] as f32 + (c1[j] as f32 - c0[j] as f32) * f) as u8);
    }
    // The layer is fresh (clear), so pixels are written, not blended; the position along the bands
    // goes up by a constant step per pixel.
    if mask.width() != pm.width() || mask.height() != pm.height() {
        return;
    }
    let (px0, py0, px1, py1) = px_bounds(pm, t, r);
    let w = pm.width();
    let md = mask.data();
    let data = pm.data_mut();
    let du = dx * inv / t.sx;
    for y in py0..py1 {
        let ly = (y as f32 + 0.5 - t.ty) / t.sy;
        let lx = (px0 as f32 + 0.5 - t.tx) / t.sx;
        let mut u = ((lx - x0) * dx + (ly - r.top()) * dy) * inv;
        for x in px0..px1 {
            let i = (y * w + x) as usize;
            let cov = md[i] as u32;
            if cov != 0 {
                // Mirrored at the ends (like SpreadMode::Reflect).
                let mut v = u - 2. * (u * 0.5).floor();
                if v > 1. {
                    v = 2. - v;
                }
                let c = lut[(v * 255.) as usize];
                let a = alpha * cov / 255;
                let px = &mut data[i * 4..i * 4 + 4];
                px[0] = (c[0] as u32 * a / 255) as u8;
                px[1] = (c[1] as u32 * a / 255) as u8;
                px[2] = (c[2] as u32 * a / 255) as u8;
                px[3] = a as u8;
            }
            u += du;
        }
    }
}

/// Brushed metal's streaks: along the long side, a light or dark run of random length, then a gap,
/// on every line of pixels.
fn brushing(pm: &mut Pixmap, t: Transform, r: Rect, mask: &Mask, kind: Kind, rng: &mut Rng) {
    if mask.width() != pm.width() || mask.height() != pm.height() {
        return;
    }
    let (x0, y0, x1, y1) = px_bounds(pm, t, r);
    let w = pm.width();
    let s = t.sx;
    let md = mask.data();
    let data = pm.data_mut();
    let (across, along) = match kind {
        Kind::Pill | Kind::Popup => (y0..y1, (x0, x1)),
        Kind::Dock => (x0..x1, (y0, y1)),
    };
    for c in across {
        let mut pos = along.0 as f32;
        while pos < along.1 as f32 {
            let len = (6. + rng.f() * 40.) * s;
            let (col, alpha) = if rng.f() < 0.5 { ([255u8, 255, 255], 0.1) } else { ([0, 0, 0], 0.06) };
            let end = (pos + len).min(along.1 as f32) as u32;
            for a in pos as u32..end {
                let (x, y) = match kind {
                    Kind::Pill | Kind::Popup => (a, c),
                    Kind::Dock => (c, a),
                };
                let i = (y * w + x) as usize;
                if md[i] != 0 {
                    over(&mut data[i * 4..i * 4 + 4], col, alpha * md[i] as f32 / 255.);
                }
            }
            pos += len + rng.f() * 18. * s;
        }
    }
}

/// The part of `r` within `radius` of `c` (a light), if any.
fn near(r: Rect, c: (f32, f32), radius: f32) -> Option<Rect> {
    Rect::from_ltrb(
        (c.0 - radius).max(r.left() - 2.),
        (c.1 - radius).max(r.top() - 2.),
        (c.0 + radius).min(r.right() + 2.),
        (c.1 + radius).min(r.bottom() + 2.),
    )
}

/// A soft round light at `c`: `alpha` (0..255) in the middle, fading evenly to nothing at `radius`.
#[allow(clippy::too_many_arguments)]
fn glow(pm: &mut Pixmap, t: Transform, r: Rect, mask: &Mask, c: (f32, f32), radius: f32, col: [u8; 3], alpha: f32) {
    let Some(area) = near(r, c, radius) else { return };
    let inv = 1. / radius;
    each_pixel(pm, t, area, mask, |lx, ly, px, cov| {
        let d = ((lx - c.0).powi(2) + (ly - c.1).powi(2)).sqrt() * inv;
        if d < 1. {
            over(px, col, alpha / 255. * (1. - d) * cov);
        }
    });
}

/// `paint` over `r` (a little larger, so anti-aliased edges are covered), through `mask`.
fn fill_masked(pm: &mut Pixmap, t: Transform, r: Rect, paint: &Paint, mask: &Mask) {
    let big = Rect::from_ltrb(r.left() - 2., r.top() - 2., r.right() + 2., r.bottom() + 2.).unwrap_or(r);
    pm.fill_path(&rect_path(big), paint, FillRule::Winding, t, Some(mask));
}

fn stroke(pm: &mut Pixmap, t: Transform, path: &Path, paint: &Paint, width: f32) {
    let s = Stroke {
        width,
        ..Default::default()
    };
    pm.stroke_path(path, paint, &s, t, None);
}

fn poly(pts: &[(f32, f32)]) -> Path {
    let mut pb = PathBuilder::new();
    pb.move_to(pts[0].0, pts[0].1);
    for p in &pts[1..] {
        pb.line_to(p.0, p.1);
    }
    pb.close();
    pb.finish().unwrap_or_else(|| PathBuilder::from_rect(Rect::from_xywh(0., 0., 1., 1.).unwrap()))
}

/// xorshift, seeded from where a surface is, so its texture is the same on every redraw.
struct Rng(u64);

impl Rng {
    fn new(r: Rect) -> Self {
        let seed = (r.left() as i64 as u64).wrapping_mul(0x9E37_79B9_7F4A_7C15)
            ^ (r.top() as i64 as u64).wrapping_mul(0xC2B2_AE3D_27D4_EB4F)
            ^ (r.width() as u64).wrapping_mul(0x1656_67B1_9E37_79F9);
        Self(seed | 1)
    }

    /// 0..1
    fn f(&mut self) -> f32 {
        let mut x = self.0;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        self.0 = x;
        (x >> 40) as f32 / (1u64 << 24) as f32
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Every look the settings can pick: (label, shape, brush, material, holo).
    fn looks() -> (Vec<(&'static str, Shape, Brush)>, Vec<(&'static str, Material, Holo)>) {
        let shapes = vec![
            ("pill", Shape::Pill, Brush::Ink),
            ("angular", Shape::Angular, Brush::Ink),
            ("chamfer", Shape::Chamfer, Brush::Ink),
            ("square", Shape::Square, Brush::Ink),
            ("fade", Shape::Fade, Brush::Ink),
            ("brush ink", Shape::Brush, Brush::Ink),
            ("brush dry", Shape::Brush, Brush::Dry),
        ];
        let materials = vec![
            ("flat", Material::Flat, Holo::Foil),
            ("glass", Material::Glass, Holo::Foil),
            ("holo foil", Material::Holo, Holo::Foil),
            ("holo cd", Material::Holo, Holo::Cd),
            ("gold", Material::Gold, Holo::Foil),
            ("dots", Material::Dots, Holo::Foil),
            ("metal", Material::Metal, Holo::Foil),
            ("neon", Material::Neon, Holo::Foil),
            ("carbon", Material::Carbon, Holo::Foil),
        ];
        (shapes, materials)
    }

    #[test]
    fn ids() {
        assert_eq!(Shape::from_id("angular"), Shape::Angular);
        assert_eq!(Shape::from_id("brush"), Shape::Brush);
        assert_eq!(Shape::from_id("nonsense"), Shape::Pill);
        assert_eq!(Material::from_id("gold"), Material::Gold);
        assert_eq!(Material::from_id(""), Material::Flat);
        assert_eq!(Brush::from_id("dry"), Brush::Dry);
        assert_eq!(Holo::from_id("cd"), Holo::Cd);
        assert_eq!(TintWith::from_ids("custom", "#ff0000"), TintWith::Custom([255, 0, 0]));
        assert_eq!(TintWith::from_ids("custom", "junk"), TintWith::Accent);
        assert_eq!(TintWith::from_ids("panel", ""), TintWith::Panel);
    }

    #[test]
    fn every_combination_draws() {
        let (shapes, materials) = looks();
        let t = Transform::from_scale(2., 2.);
        for &(_, shape, brush) in &shapes {
            for &(_, material, holo) in &materials {
                for tint in [0, 60] {
                    set(Style { shape, material, brush, holo, tint, ..Style::DEFAULT });
                    let mut pm = Pixmap::new(400, 120).unwrap();
                    let r = Rect::from_xywh(10., 4., 120., 28.).unwrap();
                    surface(&mut pm, t, r, Kind::Pill, true, Some((40., 10.)));
                    let d = Rect::from_xywh(4., 0., 40., 50.).unwrap();
                    surface(&mut pm, t, d, Kind::Dock, false, None);
                    band(&mut pm, t, Rect::from_xywh(0., 0., 200., 38.).unwrap(), Kind::Pill, None, &[]);
                    let pop = Rect::from_xywh(140., 10., 100., 50.).unwrap();
                    popup(&mut pm, t, pop, pop, 14.);
                    let small = Rect::from_xywh(160., 10., 60., 20.).unwrap();
                    popup(&mut pm, t, pop, small, 10.);
                    assert!(pm.pixels().iter().any(|p| p.alpha() > 0), "{shape:?} {material:?} drew nothing");
                }
            }
        }
        set(Style::default());
    }

    /// The Fade band on the dock is a strip along the whole edge: as opaque at the top and bottom of
    /// the screen as in the middle (it used to be a rounded blob).
    #[test]
    fn dock_fade_is_a_strip() {
        set(Style { shape: Shape::Fade, ..Style::DEFAULT });
        let mut pm = Pixmap::new(80, 600).unwrap();
        band(&mut pm, Transform::identity(), Rect::from_xywh(0., 0., 80., 600.).unwrap(), Kind::Dock, None, &[]);
        let a = |x: u32, y: u32| pm.pixel(x, y).unwrap().alpha();
        assert!(a(2, 1) > 100 && a(2, 598) > 100, "the corners: {} {}", a(2, 1), a(2, 598));
        assert_eq!(a(2, 1), a(2, 300));
        assert!(a(78, 300) < 10);
        set(Style::default());
    }

    /// The Fade band is strongest over its spots and fades out along the edge away from them.
    #[test]
    fn fade_band_concentrates_on_spots() {
        set(Style { shape: Shape::Fade, ..Style::DEFAULT });
        let mut pm = Pixmap::new(1000, 38).unwrap();
        let spot = Rect::from_xywh(400., 4., 100., 28.).unwrap();
        band(&mut pm, Transform::identity(), Rect::from_xywh(0., 0., 1000., 38.).unwrap(), Kind::Pill, None, &[spot]);
        let a = |x: u32| pm.pixel(x, 2).unwrap().alpha();
        assert!(a(450) > 150, "over the spot: {}", a(450));
        assert!(a(560) > 0 && a(560) < a(450), "beside it: {}", a(560));
        assert_eq!(a(50), 0);
        assert_eq!(a(950), 0);
        set(Style::default());
    }

    /// A pop-up's cached material shows only inside its current (growing) shape.
    #[test]
    fn popup_clips_to_its_shape() {
        set(Style { material: Material::Gold, ..Style::DEFAULT });
        let mut pm = Pixmap::new(300, 200).unwrap();
        let full = Rect::from_xywh(0., 0., 300., 200.).unwrap();
        popup(&mut pm, Transform::identity(), full, Rect::from_xywh(100., 0., 100., 30.).unwrap(), 15.);
        assert!(pm.pixel(150, 15).unwrap().alpha() > 200);
        assert_eq!(pm.pixel(150, 120).unwrap().alpha(), 0);
        assert_eq!(pm.pixel(20, 15).unwrap().alpha(), 0);
        set(Style::default());
    }

    /// Writes a pop-up per shape × material as a PNG: `LNOME_STYLE_POPUPS=/tmp/p.png cargo test -p
    /// lnome-shell popup_gallery -- --ignored`
    #[test]
    #[ignore]
    fn popup_gallery() {
        let Ok(out) = std::env::var("LNOME_STYLE_POPUPS") else { return };
        if let Ok(id) = std::env::var("LNOME_THEME") {
            theme::set(theme::load(&id));
        }
        let (shapes, materials) = looks();
        let (cw, ch) = (230., 150.);
        let s = 2.;
        let (gw, gh) = (cw * materials.len() as f32, ch * shapes.len() as f32);
        let mut pm = Pixmap::new((gw * s) as u32, (gh * s) as u32).unwrap();
        let bg = linear(
            Point::from_xy(0., 0.),
            Point::from_xy(gw, gh),
            &[(0., [40, 60, 110, 255]), (0.5, [150, 70, 120, 255]), (1., [30, 110, 100, 255])],
        )
        .unwrap();
        let full = Rect::from_xywh(0., 0., gw, gh).unwrap();
        pm.fill_path(&rect_path(full), &with_shader(bg), FillRule::Winding, Transform::from_scale(s, s), None);
        for (j, &(_, shape, brush)) in shapes.iter().enumerate() {
            for (i, &(_, material, holo)) in materials.iter().enumerate() {
                set(Style { shape, material, brush, holo, ..Style::DEFAULT });
                let (ox, oy) = (i as f32 * cw, j as f32 * ch);
                let t = Transform::from_scale(s, s);
                let r = Rect::from_xywh(ox + 12., oy + 10., cw - 24., ch - 20.).unwrap();
                popup(&mut pm, t, r, r, 22.);
                // A box like the quick settings' tiles, and text on the panel and in the box.
                let tile = Rect::from_xywh(r.left() + 14., r.top() + 50., r.width() - 28., 40.).unwrap();
                pm.fill_path(&rounded_rect(tile, 12.), &solid(ink_tint(22)), FillRule::Winding, t, None);
                for (txt, y, c) in [("Wi-Fi  ·  Bluetooth", 18., ink()), ("Do not disturb", 62., ink_soft()), ("2 minutes ago", 100., ink_dim())] {
                    if let Some(l) = crate::text::render(txt, 13., c, true, s) {
                        pm.draw_pixmap(
                            ((r.left() + 22.) * s) as i32,
                            ((r.top() + y) * s) as i32,
                            l.pixmap.as_ref(),
                            &tiny_skia::PixmapPaint::default(),
                            Transform::identity(),
                            None,
                        );
                    }
                }
            }
        }
        set(Style::default());
        pm.save_png(out).unwrap();
    }

    /// How long one redraw of a typical top bar (three pills) plus the dock takes per material,
    /// at scale 1 and 2. The numbers in lnome Settings' Material list come from this:
    /// `cargo test -p lnome-shell style::tests::cost -- --ignored --nocapture`
    #[test]
    #[ignore]
    fn cost() {
        let (_, materials) = looks();
        for &(label, material, holo) in &materials {
            let mut line = format!("{label:>10}:");
            for scale in [1., 2.] {
                set(Style { material, holo, ..Style::DEFAULT });
                let t = Transform::from_scale(scale, scale);
                let mut bar = Pixmap::new((1920. * scale) as u32, (36. * scale) as u32).unwrap();
                let mut dock = Pixmap::new((76. * scale) as u32, (1080. * scale) as u32).unwrap();
                let pills = [
                    Rect::from_xywh(8., 4., 90., 28.).unwrap(),
                    Rect::from_xywh(890., 4., 140., 28.).unwrap(),
                    Rect::from_xywh(1600., 4., 310., 28.).unwrap(),
                ];
                let panel = Rect::from_xywh(6., 300., 64., 480.).unwrap();
                let frame = |bar: &mut Pixmap, dock: &mut Pixmap, i: i32| {
                    let ptr = Some((900. + i as f32 * 3., 16.));
                    for p in pills {
                        surface(bar, t, p, Kind::Pill, false, ptr);
                    }
                    surface(dock, t, panel, Kind::Dock, false, Some((30., 500. + i as f32 * 3.)));
                };
                clear_cache();
                let start = std::time::Instant::now();
                frame(&mut bar, &mut dock, 0);
                let cold = start.elapsed().as_secs_f64() * 1000.;
                let n = 20;
                let start = std::time::Instant::now();
                for i in 1..=n {
                    frame(&mut bar, &mut dock, i);
                }
                let warm = start.elapsed().as_secs_f64() * 1000. / n as f64;
                line += &format!("  scale {scale}: first {cold:6.2} ms, then {warm:5.2} ms");
            }
            println!("{line}");
        }
        set(Style::default());
    }

    /// Writes every shape × material as a PNG, to look at:
    /// `LNOME_STYLE_GALLERY=/tmp/g.png [LNOME_THEME=nord] [LNOME_TINT=50] cargo test -p lnome-shell gallery -- --ignored`
    #[test]
    #[ignore]
    fn gallery() {
        let Ok(out) = std::env::var("LNOME_STYLE_GALLERY") else { return };
        if let Ok(id) = std::env::var("LNOME_THEME") {
            theme::set(theme::load(&id));
        }
        let tint: u8 = std::env::var("LNOME_TINT").ok().and_then(|v| v.parse().ok()).unwrap_or(0);
        let (shapes, materials) = looks();
        let (cw, ch) = (230., 120.);
        let s = 2.;
        let (gw, gh) = (cw * materials.len() as f32, ch * shapes.len() as f32);
        let mut pm = Pixmap::new((gw * s) as u32, (gh * s) as u32).unwrap();
        // A wallpaper-ish background, so see-through materials show.
        let bg = linear(
            Point::from_xy(0., 0.),
            Point::from_xy(gw, gh),
            &[(0., [40, 60, 110, 255]), (0.5, [150, 70, 120, 255]), (1., [30, 110, 100, 255])],
        )
        .unwrap();
        let full = Rect::from_xywh(0., 0., gw, gh).unwrap();
        pm.fill_path(&rect_path(full), &with_shader(bg), FillRule::Winding, Transform::from_scale(s, s), None);
        for (j, &(_, shape, brush)) in shapes.iter().enumerate() {
            for (i, &(_, material, holo)) in materials.iter().enumerate() {
                set(Style { shape, material, brush, holo, tint, ..Style::DEFAULT });
                let (ox, oy) = (i as f32 * cw, j as f32 * ch);
                let t = Transform::from_scale(s, s);
                let pill = Rect::from_xywh(ox + 20., oy + 14., 120., 28.).unwrap();
                if shape == Shape::Fade {
                    band(&mut pm, t, Rect::from_xywh(ox, oy, cw - 4., 38.).unwrap(), Kind::Pill, None, &[pill]);
                }
                surface(&mut pm, t, pill, Kind::Pill, false, Some((ox + 60., oy + 20.)));
                if let Some(l) = crate::text::render("Wed 9 Dec  19:43", 13., ink(), true, s) {
                    pm.draw_pixmap(
                        ((pill.left() + 12.) * s) as i32,
                        ((pill.top() + 6.) * s) as i32,
                        l.pixmap.as_ref(),
                        &tiny_skia::PixmapPaint::default(),
                        Transform::identity(),
                        None,
                    );
                }
                let dock = Rect::from_xywh(ox + 160., oy + 8., 48., 100.).unwrap();
                if shape == Shape::Fade {
                    let spot = Rect::from_xywh(ox + 160., oy + 40., 48., 40.).unwrap();
                    band(&mut pm, t, Rect::from_xywh(ox + 150., oy, 76., ch - 2.).unwrap(), Kind::Dock, None, &[spot]);
                } else {
                    surface(&mut pm, t, dock, Kind::Dock, false, Some((ox + 184., oy + 40.)));
                }
            }
        }
        set(Style::default());
        pm.save_png(out).unwrap();
    }
}
