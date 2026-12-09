//! How the top bar's pills and the dock look: a shape and a material (lnome Settings → Bar Style,
//! `[style] shape=` / `material=` in settings.ini). Only these two surfaces get it; pop-ups and
//! windows stay plain (the theme's colours).
//!
//! Everything is drawn on the CPU with tiny-skia, once per redraw (not animated): textures are
//! generated from a seed taken from the pill's position, so they don't flicker between redraws.
//! Holographic and glass follow the pointer while it's over the bar or the dock.
//!
//! Glass is styled glass (see-through tint, sheen, rim light): the shell can't see what's behind its
//! surfaces, so there is no blur or refraction; that would need the compositor.

use std::sync::RwLock;

use tiny_skia::{
    Color, FillRule, GradientStop, LinearGradient, Mask, MaskType, Paint, Path, PathBuilder, Pixmap, Point,
    RadialGradient, Rect, Shader, SpreadMode, Stroke, Transform,
};

use crate::dock::rounded_rect;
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
}

impl Shape {
    pub fn from_id(id: &str) -> Self {
        match id {
            "angular" => Self::Angular,
            "chamfer" => Self::Chamfer,
            "square" => Self::Square,
            "fade" => Self::Fade,
            _ => Self::Pill,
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
            _ => Self::Flat,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Style {
    pub shape: Shape,
    pub material: Material,
}

static CURRENT: RwLock<Style> = RwLock::new(Style {
    shape: Shape::Pill,
    material: Material::Flat,
});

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
}

/// Does the look change with the pointer (redraw on motion)?
pub fn follows_pointer() -> bool {
    matches!(get().material, Material::Holo | Material::Glass | Material::Gold)
}

/// Text and icons on the pills: dark on the light metals, the theme's otherwise.
pub fn ink() -> [u8; 4] {
    match get().material {
        Material::Gold => [52, 34, 4, 255],
        Material::Metal => [26, 28, 32, 255],
        _ => theme::text(),
    }
}

/// Secondary text on the pills (the date).
pub fn ink_soft() -> [u8; 4] {
    match get().material {
        Material::Gold => [96, 68, 18, 255],
        Material::Metal => [62, 64, 70, 255],
        _ => theme::text_soft(),
    }
}

/// Draws one surface's background in `r` (logical pixels; `t` scales to the pixmap).
pub fn surface(pm: &mut Pixmap, t: Transform, r: Rect, kind: Kind, hover: bool, pointer: Option<(f32, f32)>) {
    let st = get();
    if st.shape == Shape::Fade {
        // The band (see `band`) is the background; hover is a soft glow.
        if hover {
            let radius = r.height().min(r.width()) / 2.;
            pm.fill_path(&rounded_rect(r, radius), &solid(theme::tint(30)), FillRule::Winding, t, None);
        }
        return;
    }
    let path = shape_path(r, st.shape, kind);
    let Some(mut mask) = Mask::new(pm.width(), pm.height()) else { return };
    mask.fill_path(&path, FillRule::Winding, true, t);
    if st.shape == Shape::Angular {
        // The offset plate behind, in the accent colour; only where it sticks out, so see-through
        // materials don't turn the colour of the plate.
        if let Some(back) = Rect::from_xywh(r.left() + 3., r.top() + 2.5, r.width(), r.height()) {
            let mut outside = mask.clone();
            outside.invert();
            pm.fill_path(&shape_path(back, st.shape, kind), &solid(theme::accent(255)), FillRule::Winding, t, Some(&outside));
        }
    }
    material(pm, t, r, &path, &mask, st.material, kind, hover, true, pointer);
    if hover && st.material != Material::Flat {
        fill_masked(pm, t, r, &solid(theme::tint(26)), &mask);
    }
    match st.shape {
        Shape::Angular => stroke(pm, t, &path, &solid(theme::tint(235)), 1.5),
        _ if kind == Kind::Dock && st.material == Material::Flat => stroke(pm, t, &path, &solid(theme::tint(36)), 1.),
        _ => {}
    }
}

/// The Fade shape's band in `area`: the material, fading out away from the screen edge (the top for
/// the bar, the left for the dock).
pub fn band(pm: &mut Pixmap, t: Transform, area: Rect, kind: Kind, pointer: Option<(f32, f32)>) {
    let Some(mut fade) = Pixmap::new(pm.width(), pm.height()) else { return };
    let (start, end) = match kind {
        Kind::Pill => (Point::from_xy(0., area.top()), Point::from_xy(0., area.bottom())),
        Kind::Dock => (Point::from_xy(area.left(), 0.), Point::from_xy(area.right(), 0.)),
    };
    let stops = vec![
        GradientStop::new(0., Color::from_rgba8(0, 0, 0, 255)),
        GradientStop::new(0.45, Color::from_rgba8(0, 0, 0, 190)),
        GradientStop::new(1., Color::from_rgba8(0, 0, 0, 0)),
    ];
    let Some(shader) = LinearGradient::new(start, end, stops, SpreadMode::Pad, Transform::identity()) else { return };
    // The dock's band also softens towards its ends.
    let shape = match kind {
        Kind::Pill => rect_path(area),
        Kind::Dock => rounded_rect(area, area.width() * 0.6),
    };
    fade.fill_path(&shape, &with_shader(shader), FillRule::Winding, t, None);
    let mask = Mask::from_pixmap(fade.as_ref(), MaskType::Alpha);
    let material_kind = get().material;
    material(pm, t, area, &shape, &mask, material_kind, kind, false, false, pointer);
}

fn shape_path(r: Rect, shape: Shape, kind: Kind) -> Path {
    let (l, top, rt, b) = (r.left(), r.top(), r.right(), r.bottom());
    let short = r.width().min(r.height());
    match shape {
        Shape::Pill | Shape::Fade => match kind {
            Kind::Pill => rounded_rect(r, r.height() / 2.),
            Kind::Dock => rounded_rect(r, crate::dock::RADIUS),
        },
        Shape::Square => rounded_rect(r, 4.),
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
) {
    let a: u8 = if hover { 225 } else { 200 };
    let (w, h) = (r.width(), r.height());
    // Where the light comes from: the pointer if it's near, else the upper left.
    let light = pointer
        .filter(|(x, y)| (x - (r.left() + w / 2.)).abs() < w / 2. + 60. && (y - (r.top() + h / 2.)).abs() < h / 2. + 60.)
        .unwrap_or((r.left() + w * 0.3, r.top()));
    let mut rng = Rng::new(r);
    match m {
        Material::Flat => fill_masked(pm, t, r, &solid(theme::panel(a)), mask),
        Material::Glass => {
            fill_masked(pm, t, r, &solid(theme::panel((a as f32 * 0.42) as u8)), mask);
            // Sheen on the upper part.
            let (s0, s1) = match kind {
                Kind::Pill => (Point::from_xy(0., r.top()), Point::from_xy(0., r.top() + h * 0.6)),
                Kind::Dock => (Point::from_xy(r.left(), 0.), Point::from_xy(r.left() + w * 0.6, 0.)),
            };
            if let Some(sh) = linear(s0, s1, &[(0., [255, 255, 255, 58]), (1., [255, 255, 255, 0])]) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
            // A soft light where the pointer is.
            if let Some(sh) = radial(light, h.max(w.min(160.)) * 1.2, &[(0., [255, 255, 255, 46]), (1., [255, 255, 255, 0])]) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
            // Rim: bright at the top, faint below.
            if let Some(sh) = linear(
                Point::from_xy(0., r.top()),
                Point::from_xy(0., r.bottom()),
                &[(0., [255, 255, 255, 170]), (0.5, [255, 255, 255, 40]), (1., [255, 255, 255, 90])],
            ) {
                edge(pm, t, path, edges, &with_shader(sh), 1.2);
            }
        }
        Material::Holo => {
            fill_masked(pm, t, r, &solid(theme::panel(a)), mask);
            // Rainbow foil, shifted by where the light is.
            let shift = (light.0 - r.left()) / w.max(1.);
            let span = w.max(h) * 0.9;
            let x0 = r.left() - span * shift;
            let rainbow: [(f32, [u8; 4]); 7] = [
                (0., [255, 110, 199, 120]),
                (0.17, [255, 230, 109, 120]),
                (0.34, [124, 255, 203, 120]),
                (0.5, [110, 203, 255, 120]),
                (0.67, [178, 141, 255, 120]),
                (0.84, [255, 140, 180, 120]),
                (1., [255, 110, 199, 120]),
            ];
            if let Some(sh) = linear_mode(
                Point::from_xy(x0, r.top()),
                Point::from_xy(x0 + span, r.bottom() + span * 0.3),
                &rainbow,
                SpreadMode::Reflect,
            ) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
            // A bright diagonal glint at the light.
            let gx = light.0;
            if let Some(sh) = linear(
                Point::from_xy(gx - 26., r.top()),
                Point::from_xy(gx + 26., r.bottom()),
                &[(0., [255, 255, 255, 0]), (0.5, [255, 255, 255, 110]), (1., [255, 255, 255, 0])],
            ) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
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
            // Leaf sheets: patches of slightly different shine, seams and the odd crack.
            let cell = 13.;
            let mut seams = PathBuilder::new();
            let rows = (h / cell).ceil() as i32 + 1;
            let cols = (w / cell).ceil() as i32 + 1;
            for j in 0..rows {
                let off = if j % 2 == 1 { cell * 0.5 } else { 0. };
                for i in -1..cols {
                    let x = r.left() + i as f32 * cell + off + (rng.f() - 0.5) * 3.;
                    let y = r.top() + j as f32 * cell + (rng.f() - 0.5) * 3.;
                    if let Some(cr) = Rect::from_xywh(x, y, cell + 1., cell + 1.) {
                        let v = rng.f();
                        let c = if v > 0.5 {
                            Color::from_rgba8(255, 246, 200, ((v - 0.5) * 70.) as u8)
                        } else {
                            Color::from_rgba8(90, 60, 10, ((0.5 - v) * 60.) as u8)
                        };
                        fill_masked(pm, t, cr, &solid(c), mask);
                        if rng.f() < 0.55 {
                            seams.move_to(x, y);
                            seams.line_to(x + cell, y + (rng.f() - 0.5) * 2.);
                        }
                        if rng.f() < 0.12 {
                            let (cx, cy) = (x + rng.f() * cell, y + rng.f() * cell);
                            seams.move_to(cx, cy);
                            seams.line_to(cx + (rng.f() - 0.5) * 9., cy + (rng.f() - 0.5) * 7.);
                            seams.line_to(cx + (rng.f() - 0.5) * 14., cy + (rng.f() - 0.5) * 10.);
                        }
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
            if let Some(sh) = radial(light, h.max(40.) * 1.6, &[(0., [255, 250, 220, 120]), (1., [255, 250, 220, 0])]) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
            edge(pm, t, path, edges, &solid(Color::from_rgba8(120, 84, 18, 200)), 1.);
        }
        Material::Dots => {
            fill_masked(pm, t, r, &solid(theme::panel(a)), mask);
            // An LED panel: a dot every 3 px, every other row a little dimmer.
            let step = 3.;
            for (row_alpha, row_off) in [(46u8, 0.), (30u8, 1.5)] {
                let mut pb = PathBuilder::new();
                let mut y = r.top() + 1.5 + row_off;
                while y < r.bottom() {
                    let mut x = r.left() + 1.5;
                    while x < r.right() {
                        pb.push_circle(x, y, 0.72);
                        x += step;
                    }
                    y += step * 2.;
                }
                if let Some(p) = pb.finish() {
                    pm.fill_path(&p, &solid(theme::tint(row_alpha)), FillRule::Winding, t, Some(mask));
                }
            }
            // The accent lights up the dots near the pointer.
            if let Some(sh) = radial(light, 34., &[(0., accent_rgba(70)), (1., accent_rgba(0))]) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
        }
        Material::Metal => {
            let stops: &[(f32, [u8; 4])] = match kind {
                Kind::Pill => &[
                    (0., [196, 198, 202, 255]),
                    (0.45, [226, 228, 231, 255]),
                    (0.55, [178, 180, 184, 255]),
                    (1., [146, 148, 152, 255]),
                ],
                Kind::Dock => &[(0., [170, 172, 176, 255]), (0.5, [222, 224, 227, 255]), (1., [160, 162, 166, 255])],
            };
            let (p0, p1) = match kind {
                Kind::Pill => (Point::from_xy(0., r.top()), Point::from_xy(0., r.bottom())),
                Kind::Dock => (Point::from_xy(r.left(), 0.), Point::from_xy(r.right(), 0.)),
            };
            if let Some(sh) = linear(p0, p1, stops) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
            // Brushing: thin streaks along the long side.
            let (long, across) = if kind == Kind::Pill { (w, h) } else { (h, w) };
            let mut light_lines = PathBuilder::new();
            let mut dark_lines = PathBuilder::new();
            let mut i = 0.;
            while i < across {
                let mut pos = 0.;
                while pos < long {
                    let len = 6. + rng.f() * 40.;
                    let pb = if rng.f() < 0.5 { &mut light_lines } else { &mut dark_lines };
                    if kind == Kind::Pill {
                        pb.move_to(r.left() + pos, r.top() + i);
                        pb.line_to(r.left() + pos + len, r.top() + i);
                    } else {
                        pb.move_to(r.left() + i, r.top() + pos);
                        pb.line_to(r.left() + i, r.top() + pos + len);
                    }
                    pos += len + rng.f() * 18.;
                }
                i += 0.75;
            }
            let s = Stroke {
                width: 0.5,
                ..Default::default()
            };
            if let Some(p) = light_lines.finish() {
                pm.stroke_path(&p, &solid(Color::from_rgba8(255, 255, 255, 38)), &s, t, Some(mask));
            }
            if let Some(p) = dark_lines.finish() {
                pm.stroke_path(&p, &solid(Color::from_rgba8(0, 0, 0, 22)), &s, t, Some(mask));
            }
            edge(pm, t, path, edges, &solid(Color::from_rgba8(255, 255, 255, 120)), 1.);
        }
        Material::Neon => {
            fill_masked(pm, t, r, &solid(theme::panel(a.max(215))), mask);
            // A glowing tube along the edge: wide faint strokes, then the bright core.
            for (width, alpha) in [(9., 18u8), (6., 34), (3.5, 70)] {
                edge(pm, t, path, edges, &solid(theme::accent(alpha)), width);
            }
            let acc = theme::get().accent;
            let core = theme::mix(acc, [255, 255, 255], 0.45);
            edge(pm, t, path, edges, &solid(Color::from_rgba8(core[0], core[1], core[2], 255)), 1.4);
        }
        Material::Carbon => {
            fill_masked(pm, t, r, &solid(Color::from_rgba8(20, 20, 23, a.max(225))), mask);
            // The weave: 4 px squares, alternately lit along and across.
            let c = 4.;
            let mut along = PathBuilder::new();
            let mut across = PathBuilder::new();
            let (mut j, mut y) = (0, r.top());
            while y < r.bottom() {
                let (mut i, mut x) = (0, r.left());
                while x < r.right() {
                    if (i + j) % 2 == 0 {
                        along.push_rect(Rect::from_xywh(x, y, c, c * 0.5).unwrap());
                    } else {
                        across.push_rect(Rect::from_xywh(x, y, c * 0.5, c).unwrap());
                    }
                    x += c;
                    i += 1;
                }
                y += c;
                j += 1;
            }
            for (pb, alpha) in [(along, 26u8), (across, 14)] {
                if let Some(p) = pb.finish() {
                    pm.fill_path(&p, &solid(Color::from_rgba8(255, 255, 255, alpha)), FillRule::Winding, t, Some(mask));
                }
            }
            if let Some(sh) = linear(
                Point::from_xy(r.left(), r.top()),
                Point::from_xy(r.right(), r.bottom()),
                &[(0., [255, 255, 255, 30]), (0.5, [255, 255, 255, 0]), (1., [255, 255, 255, 18])],
            ) {
                fill_masked(pm, t, r, &with_shader(sh), mask);
            }
        }
    }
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

fn accent_rgba(a: u8) -> [u8; 4] {
    let c = theme::get().accent;
    [c[0], c[1], c[2], a]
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

fn radial(c: (f32, f32), radius: f32, s: &[(f32, [u8; 4])]) -> Option<Shader<'static>> {
    let p = Point::from_xy(c.0, c.1);
    RadialGradient::new(p, p, radius, stops(s), SpreadMode::Pad, Transform::identity())
}

fn rect_path(r: Rect) -> Path {
    PathBuilder::from_rect(r)
}

/// `paint` over `r` (a little larger, so anti-aliased edges are covered), through `mask`.
fn fill_masked(pm: &mut Pixmap, t: Transform, r: Rect, paint: &Paint, mask: &Mask) {
    let big = Rect::from_ltrb(r.left() - 2., r.top() - 2., r.right() + 2., r.bottom() + 2.).unwrap_or(r);
    pm.fill_path(&rect_path(big), paint, FillRule::Winding, t, Some(mask));
}

/// A material's outline (rims, the neon tube); not on the Fade shape's band.
fn edge(pm: &mut Pixmap, t: Transform, path: &Path, edges: bool, paint: &Paint, width: f32) {
    if edges {
        stroke(pm, t, path, paint, width);
    }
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

    #[test]
    fn ids() {
        assert_eq!(Shape::from_id("angular"), Shape::Angular);
        assert_eq!(Shape::from_id("nonsense"), Shape::Pill);
        assert_eq!(Material::from_id("gold"), Material::Gold);
        assert_eq!(Material::from_id(""), Material::Flat);
    }

    #[test]
    fn every_combination_draws() {
        let shapes = [Shape::Pill, Shape::Angular, Shape::Chamfer, Shape::Square, Shape::Fade];
        let materials = [
            Material::Flat,
            Material::Glass,
            Material::Holo,
            Material::Gold,
            Material::Dots,
            Material::Metal,
            Material::Neon,
            Material::Carbon,
        ];
        let t = Transform::from_scale(2., 2.);
        for shape in shapes {
            for material in materials {
                set(Style { shape, material });
                let mut pm = Pixmap::new(400, 120).unwrap();
                let r = Rect::from_xywh(10., 4., 120., 28.).unwrap();
                surface(&mut pm, t, r, Kind::Pill, true, Some((40., 10.)));
                let d = Rect::from_xywh(4., 0., 40., 50.).unwrap();
                surface(&mut pm, t, d, Kind::Dock, false, None);
                band(&mut pm, t, Rect::from_xywh(0., 0., 200., 38.).unwrap(), Kind::Pill, None);
                if shape != Shape::Fade {
                    assert!(pm.pixels().iter().any(|p| p.alpha() > 0), "{shape:?} {material:?} drew nothing");
                }
            }
        }
        set(Style::default());
    }

    /// Writes every shape × material as a PNG, to look at:
    /// `LNOME_STYLE_GALLERY=/tmp/g.png [LNOME_THEME=nord] cargo test -p lnome-shell gallery -- --ignored`
    #[test]
    #[ignore]
    fn gallery() {
        let Ok(out) = std::env::var("LNOME_STYLE_GALLERY") else { return };
        if let Ok(id) = std::env::var("LNOME_THEME") {
            theme::set(theme::load(&id));
        }
        let shapes = [Shape::Pill, Shape::Angular, Shape::Chamfer, Shape::Square, Shape::Fade];
        let materials = [
            Material::Flat,
            Material::Glass,
            Material::Holo,
            Material::Gold,
            Material::Dots,
            Material::Metal,
            Material::Neon,
            Material::Carbon,
        ];
        let (cw, ch) = (230., 120.);
        let s = 2.;
        let mut pm = Pixmap::new((cw * materials.len() as f32 * s) as u32, (ch * shapes.len() as f32 * s) as u32).unwrap();
        // A wallpaper-ish background, so see-through materials show.
        let bg = linear(
            Point::from_xy(0., 0.),
            Point::from_xy(cw * materials.len() as f32, ch * shapes.len() as f32),
            &[(0., [40, 60, 110, 255]), (0.5, [150, 70, 120, 255]), (1., [30, 110, 100, 255])],
        )
        .unwrap();
        let full = Rect::from_xywh(0., 0., cw * materials.len() as f32, ch * shapes.len() as f32).unwrap();
        pm.fill_path(&rect_path(full), &with_shader(bg), FillRule::Winding, Transform::from_scale(s, s), None);
        for (j, shape) in shapes.into_iter().enumerate() {
            for (i, material) in materials.into_iter().enumerate() {
                set(Style { shape, material });
                let (ox, oy) = (i as f32 * cw, j as f32 * ch);
                let t = Transform::from_scale(s, s);
                let pill = Rect::from_xywh(ox + 20., oy + 14., 120., 28.).unwrap();
                if shape == Shape::Fade {
                    band(&mut pm, t, Rect::from_xywh(ox, oy, cw - 4., 38.).unwrap(), Kind::Pill, None);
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
                    band(&mut pm, t, Rect::from_xywh(ox + 150., oy, 76., 116.).unwrap(), Kind::Dock, None);
                } else {
                    surface(&mut pm, t, dock, Kind::Dock, false, None);
                }
            }
        }
        set(Style::default());
        pm.save_png(out).unwrap();
    }
}
