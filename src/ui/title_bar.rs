//! lnome: the title bar for programs that leave their window's frame to the desktop and can't draw
//! one themselves (CEF: Spotify). Everybody else draws their own.
//!
//! It is part of the window as far as the layout knows (`Mapped::size()` includes it), so tiling,
//! floating, maximizing and animations need to know nothing about it. Not shown in fullscreen.

use std::cell::{Cell, RefCell};
use std::collections::HashMap;

use niri_config::Color;
use ordered_float::NotNan;
use pangocairo::cairo::{self, ImageSurface};
use pangocairo::pango::{Alignment, EllipsizeMode, FontDescription, SCALE};
use smithay::backend::allocator::Fourcc;
use smithay::backend::renderer::gles::{GlesRenderer, GlesTexture};
use smithay::utils::{Logical, Point, Rectangle, Size, Transform};

use crate::layout::FramePart;
use crate::render_helpers::texture::TextureBuffer;
use crate::utils::{to_physical_precise_round, ResizeEdge};

/// Logical pixels.
pub const HEIGHT: i32 = 36;
/// The width of one button's clickable area; they touch, so there are no dead gaps.
const BUTTON: f64 = 34.;
/// How far from the window's side its corner reaches.
const CORNER: f64 = 20.;
const FONT: &str = "sans bold 14px";

/// From the right.
const BUTTONS: [FramePart; 3] = [FramePart::Close, FramePart::Maximize, FramePart::Minimize];

/// What's drawn.
#[derive(Debug, Clone, PartialEq)]
pub struct Look {
    pub width: i32,
    pub title: String,
    pub active: bool,
    pub maximized: bool,
    /// Of the top corners.
    pub radius: f32,
    pub background: Color,
    pub foreground: Color,
}

#[derive(Debug, Default)]
pub struct TitleBar {
    /// What the pointer is over, and whether it's pressed.
    hover: Cell<Option<(FramePart, bool)>>,
    #[allow(clippy::type_complexity)]
    drawn: RefCell<
        HashMap<NotNan<f64>, (Look, Option<(FramePart, bool)>, TextureBuffer<GlesTexture>)>,
    >,
}

/// What's at `point` (relative to the window, title bar included) of a window `size` big, whose
/// edges can be grabbed `margin` outside of it.
pub fn part_at(
    point: Point<f64, Logical>,
    size: Size<f64, Logical>,
    margin: f64,
) -> Option<FramePart> {
    if Rectangle::from_size(size).contains(point) {
        if point.y >= f64::from(HEIGHT) {
            return None;
        }
        let nth = ((size.w - point.x) / BUTTON) as usize;
        return Some(BUTTONS.get(nth).copied().unwrap_or(FramePart::Bar));
    }

    if margin <= 0.
        || point.x < -margin
        || point.y < -margin
        || point.x >= size.w + margin
        || point.y >= size.h + margin
    {
        return None;
    }
    let mut edges = ResizeEdge::empty();
    if point.x < CORNER.min(size.w / 2.) {
        edges |= ResizeEdge::LEFT;
    } else if point.x >= size.w - CORNER {
        edges |= ResizeEdge::RIGHT;
    }
    if point.y < CORNER.min(size.h / 2.) {
        edges |= ResizeEdge::TOP;
    } else if point.y >= size.h - CORNER {
        edges |= ResizeEdge::BOTTOM;
    }
    (!edges.is_empty())
        .then_some(FramePart::Resize(edges))
        .or_else(|| {
            // Along a side, away from its corners.
            let edge = if point.x < 0. {
                ResizeEdge::LEFT
            } else if point.x >= size.w {
                ResizeEdge::RIGHT
            } else if point.y < 0. {
                ResizeEdge::TOP
            } else {
                ResizeEdge::BOTTOM
            };
            Some(FramePart::Resize(edge))
        })
}

impl TitleBar {
    pub fn set_hover(&self, hover: Option<(FramePart, bool)>) {
        self.hover.set(hover);
    }

    /// The bar's picture; drawn again only when something about it changed.
    pub fn texture(
        &self,
        renderer: &mut GlesRenderer,
        scale: f64,
        look: Look,
    ) -> Option<TextureBuffer<GlesTexture>> {
        let key = NotNan::new(scale).ok()?;
        // Only buttons show it.
        let hover = self.hover.get().filter(|(part, _)| BUTTONS.contains(part));
        let mut drawn = self.drawn.borrow_mut();
        if let Some((l, h, buffer)) = drawn.get(&key) {
            if *l == look && *h == hover {
                return Some(buffer.clone());
            }
        }
        let buffer = draw(renderer, scale, &look, hover)
            .map_err(|err| warn!("error drawing a title bar: {err:?}"))
            .ok()?;
        drawn.insert(key, (look, hover, buffer.clone()));
        Some(buffer)
    }
}

fn draw(
    renderer: &mut GlesRenderer,
    scale: f64,
    look: &Look,
    hover: Option<(FramePart, bool)>,
) -> anyhow::Result<TextureBuffer<GlesTexture>> {
    let _span = tracy_client::span!("title_bar::draw");

    let width: i32 = to_physical_precise_round(scale, look.width.max(1));
    let height: i32 = to_physical_precise_round(scale, HEIGHT);
    let surface = ImageSurface::create(cairo::Format::ARgb32, width, height)?;
    let cr = cairo::Context::new(&surface)?;

    let (w, h) = (f64::from(width), f64::from(height));
    let r = (f64::from(look.radius) * scale).min(w / 2.).min(h);
    if r > 0. {
        use std::f64::consts::PI;
        cr.arc(r, r, r, PI, 1.5 * PI);
        cr.arc(w - r, r, r, 1.5 * PI, 2. * PI);
        cr.line_to(w, h);
        cr.line_to(0., h);
        cr.close_path();
        cr.clip();
    }
    let bg = look.background;
    cr.set_source_rgb(bg.r.into(), bg.g.into(), bg.b.into());
    cr.paint()?;
    cr.scale(scale, scale);

    let (lw, mid) = (f64::from(look.width), f64::from(HEIGHT) / 2.);
    let fg = look.foreground;
    let dim = if look.active { 1. } else { 0.5 };
    let ink = |cr: &cairo::Context, a: f64| {
        cr.set_source_rgba(fg.r.into(), fg.g.into(), fg.b.into(), a * dim)
    };

    cr.set_line_width(1.5);
    for (i, part) in BUTTONS.iter().enumerate() {
        let x = lw - (i as f64 + 0.5) * BUTTON;
        if x < BUTTON / 2. {
            break;
        }
        ink(
            &cr,
            match hover {
                Some((p, true)) if p == *part => 0.3,
                Some((p, false)) if p == *part => 0.2,
                _ => 0.1,
            },
        );
        cr.arc(x, mid, 12., 0., std::f64::consts::TAU);
        cr.fill()?;

        ink(&cr, 1.);
        match part {
            FramePart::Minimize => {
                cr.move_to(x - 4., mid + 3.25);
                cr.line_to(x + 4., mid + 3.25);
            }
            // "Back to its size" is a smaller square, like in GTK.
            FramePart::Maximize => {
                let s = if look.maximized { 2.75 } else { 4.25 };
                cr.rectangle(x - s, mid - s, s * 2., s * 2.);
            }
            _ => {
                cr.move_to(x - 3.75, mid - 3.75);
                cr.line_to(x + 3.75, mid + 3.75);
                cr.move_to(x + 3.75, mid - 3.75);
                cr.line_to(x - 3.75, mid + 3.75);
            }
        }
        cr.stroke()?;
    }

    // The title, in the middle of the window and clear of the buttons.
    let room = lw - 2. * (BUTTONS.len() as f64 * BUTTON + 8.);
    if room > 30. && !look.title.is_empty() {
        let layout = pangocairo::functions::create_layout(&cr);
        layout.context().set_round_glyph_positions(false);
        layout.set_font_description(Some(&FontDescription::from_string(FONT)));
        layout.set_single_paragraph_mode(true);
        layout.set_ellipsize(EllipsizeMode::End);
        layout.set_alignment(Alignment::Center);
        layout.set_width((room * f64::from(SCALE)) as i32);
        layout.set_text(&look.title);
        ink(&cr, 1.);
        cr.move_to(
            (lw - room) / 2.,
            mid - f64::from(layout.pixel_size().1) / 2.,
        );
        pangocairo::functions::show_layout(&cr, &layout);
    }
    drop(cr);

    let data = surface.take_data()?;
    let side = r.ceil() as i32;
    let opaque = Rectangle::new((side, 0).into(), ((width - side * 2).max(0), height).into());
    Ok(TextureBuffer::from_memory(
        renderer,
        &data,
        Fourcc::Argb8888,
        (width, height),
        false,
        scale,
        Transform::Normal,
        vec![opaque],
    )?)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parts() {
        let size = Size::from((800., 600.));
        let at = |x: f64, y: f64| part_at(Point::from((x, y)), size, 10.);
        assert_eq!(at(799., 0.), Some(FramePart::Close));
        assert_eq!(at(750., 20.), Some(FramePart::Maximize));
        assert_eq!(at(710., 20.), Some(FramePart::Minimize));
        assert_eq!(at(300., 20.), Some(FramePart::Bar));
        assert_eq!(at(300., 36.), None);
        assert_eq!(at(-5., 300.), Some(FramePart::Resize(ResizeEdge::LEFT)));
        assert_eq!(at(805., 300.), Some(FramePart::Resize(ResizeEdge::RIGHT)));
        assert_eq!(at(400., 605.), Some(FramePart::Resize(ResizeEdge::BOTTOM)));
        assert_eq!(at(400., -5.), Some(FramePart::Resize(ResizeEdge::TOP)));
        assert_eq!(
            at(805., 595.),
            Some(FramePart::Resize(ResizeEdge::BOTTOM | ResizeEdge::RIGHT))
        );
        assert_eq!(at(-11., 300.), None);
        assert_eq!(part_at(Point::from((-1., 300.)), size, 0.), None);
    }
}
