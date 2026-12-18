//! lnome: the title bar for programs that leave their window's frame to the desktop and can't draw
//! one themselves (CEF: Spotify). Everybody else draws their own.
//!
//! It is part of the window as far as the layout knows (`Mapped::size()` includes it), so tiling,
//! floating, maximizing and animations need to know nothing about it. Not shown in fullscreen.

use std::cell::{Cell, RefCell};
use std::collections::HashMap;
use std::f64::consts::PI;

use niri_config::Color;
use ordered_float::NotNan;
use pangocairo::cairo::{self, ImageSurface};
use pangocairo::pango::{Alignment, EllipsizeMode, FontDescription, Weight, SCALE};
use smithay::backend::allocator::Fourcc;
use smithay::backend::renderer::gles::{GlesRenderer, GlesTexture};
use smithay::utils::{Logical, Point, Rectangle, Size, Transform};

use crate::layout::FramePart;
use crate::render_helpers::texture::TextureBuffer;
use crate::utils::{to_physical_precise_round, ResizeEdge};

// The sizes are those of GTK's header bars, in logical pixels.
/// With the line under it.
pub const HEIGHT: i32 = 47;
/// Between the middles of two buttons. Their clickable areas touch, so there are no dead gaps.
const PITCH: f64 = 40.;
const BUTTON: f64 = 30.;
/// Between the outermost button's area and the window's side (which belongs to that button, too).
const END: f64 = 3.;
/// How far from the window's side its corner reaches.
const CORNER: f64 = 20.;

/// What's drawn.
#[derive(Debug, Clone, PartialEq)]
pub struct Look {
    pub width: i32,
    pub title: String,
    pub active: bool,
    pub maximized: bool,
    /// Of the top corners.
    pub radius: f32,
}

#[derive(Debug)]
pub struct TitleBar {
    config: niri_config::TitleBar,
    /// The buttons from the left side on, and from the right side on.
    sides: [Vec<FramePart>; 2],
    /// What the pointer is over, and whether it's pressed.
    hover: Cell<Option<(FramePart, bool)>>,
    #[allow(clippy::type_complexity)]
    drawn: RefCell<
        HashMap<NotNan<f64>, (Look, Option<(FramePart, bool)>, TextureBuffer<GlesTexture>)>,
    >,
}

/// The buttons of a GTK `button-layout`, each side from the window's side on.
fn sides(layout: &str) -> [Vec<FramePart>; 2] {
    let parts = |side: &str| -> Vec<FramePart> {
        side.split(',')
            .filter_map(|name| match name.trim() {
                "minimize" => Some(FramePart::Minimize),
                "maximize" => Some(FramePart::Maximize),
                "close" => Some(FramePart::Close),
                // The icon and the menu: programs' own.
                _ => None,
            })
            .collect()
    };
    let (left, right) = layout.split_once(':').unwrap_or((layout, ""));
    let (left, mut right) = (parts(left), parts(right));
    right.reverse();
    [left, right]
}

impl TitleBar {
    pub fn new(config: niri_config::TitleBar) -> Self {
        Self {
            sides: sides(&config.layout),
            config,
            hover: Cell::new(None),
            drawn: RefCell::new(HashMap::new()),
        }
    }

    pub fn set_config(&mut self, config: &niri_config::TitleBar) {
        if self.config != *config {
            self.sides = sides(&config.layout);
            self.config = config.clone();
            self.drawn.borrow_mut().clear();
        }
    }

    /// What's at `point` (relative to the window, title bar included) of a window `size` big, whose
    /// edges can be grabbed `margin` outside of it.
    pub fn part_at(
        &self,
        point: Point<f64, Logical>,
        size: Size<f64, Logical>,
        margin: f64,
    ) -> Option<FramePart> {
        if Rectangle::from_size(size).contains(point) {
            if point.y >= f64::from(HEIGHT) {
                return None;
            }
            let nth = |from_side: f64| ((from_side - END) / PITCH) as usize;
            let [left, right] = &self.sides;
            let button = right
                .get(nth(size.w - point.x))
                .or_else(|| left.get(nth(point.x)));
            return Some(button.copied().unwrap_or(FramePart::Bar));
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
        let hover = self.hover.get().filter(|(part, _)| *part != FramePart::Bar);
        let mut drawn = self.drawn.borrow_mut();
        if let Some((l, h, buffer)) = drawn.get(&key) {
            if *l == look && *h == hover {
                return Some(buffer.clone());
            }
        }
        let buffer = self
            .draw(renderer, scale, &look, hover)
            .map_err(|err| warn!("error drawing a title bar: {err:?}"))
            .ok()?;
        drawn.insert(key, (look, hover, buffer.clone()));
        Some(buffer)
    }

    fn draw(
        &self,
        renderer: &mut GlesRenderer,
        scale: f64,
        look: &Look,
        hover: Option<(FramePart, bool)>,
    ) -> anyhow::Result<TextureBuffer<GlesTexture>> {
        let _span = tracy_client::span!("TitleBar::draw");

        let width: i32 = to_physical_precise_round(scale, look.width.max(1));
        let height: i32 = to_physical_precise_round(scale, HEIGHT);
        let surface = ImageSurface::create(cairo::Format::ARgb32, width, height)?;
        let cr = cairo::Context::new(&surface)?;

        let (w, h) = (f64::from(width), f64::from(height));
        let r = (f64::from(look.radius) * scale).min(w / 2.).min(h);
        if r > 0. {
            cr.arc(r, r, r, PI, 1.5 * PI);
            cr.arc(w - r, r, r, 1.5 * PI, 2. * PI);
            cr.line_to(w, h);
            cr.line_to(0., h);
            cr.close_path();
            cr.clip();
        }
        let set = |color: Color, alpha: f64| {
            let [r, g, b, a] = [color.r, color.g, color.b, color.a].map(f64::from);
            cr.set_source_rgba(r, g, b, a * alpha);
        };
        let c = &self.config;
        set(c.background, 1.);
        cr.paint()?;
        cr.scale(scale, scale);

        let width = f64::from(look.width);
        let bar = f64::from(HEIGHT) - 1.;
        set(c.border, 1.);
        cr.rectangle(0., bar, width, 1.);
        cr.fill()?;

        let mid = bar / 2.;
        let mut used: f64 = 0.;
        for (side, parts) in self.sides.iter().enumerate() {
            for (i, part) in parts.iter().enumerate() {
                let from_side = END + (i as f64 + 0.5) * PITCH;
                if from_side + PITCH / 2. > width {
                    break;
                }
                used = used.max(from_side + PITCH / 2.);
                let x = if side == 0 {
                    from_side
                } else {
                    width - from_side
                };

                let fill = match hover {
                    Some((p, true)) if p == *part => c.button_pressed,
                    Some((p, false)) if p == *part => c.button_hover,
                    _ => c.button,
                };
                let button = |inset: f64| {
                    let (s, r) = (BUTTON / 2. - inset, c.button_radius.0.min(BUTTON / 2.));
                    let r = (r - inset).max(0.);
                    cr.new_sub_path();
                    cr.arc(x + s - r, mid - s + r, r, -0.5 * PI, 0.);
                    cr.arc(x + s - r, mid + s - r, r, 0., 0.5 * PI);
                    cr.arc(x - s + r, mid + s - r, r, 0.5 * PI, PI);
                    cr.arc(x - s + r, mid - s + r, r, PI, 1.5 * PI);
                    cr.close_path();
                };
                button(0.);
                set(fill, 1.);
                cr.fill()?;
                button(0.5);
                set(c.border, 1.);
                cr.set_line_width(1.);
                cr.stroke()?;

                set(c.foreground, 1.);
                draw_icon(&cr, *part, look.maximized, x, mid)?;
            }
        }

        // The title, in the middle of the window and clear of the buttons.
        let room = width - 2. * (used + 8.);
        if room > 30. && !look.title.is_empty() {
            let mut font = FontDescription::from_string(&c.font);
            font.set_weight(Weight::Bold);
            let layout = pangocairo::functions::create_layout(&cr);
            layout.context().set_round_glyph_positions(false);
            layout.set_font_description(Some(&font));
            layout.set_single_paragraph_mode(true);
            layout.set_ellipsize(EllipsizeMode::End);
            layout.set_alignment(Alignment::Center);
            layout.set_width((room * f64::from(SCALE)) as i32);
            layout.set_text(&look.title);
            // (Only this fades in windows that aren't in use, like in GTK.)
            set(c.foreground, if look.active { 1. } else { 0.5 });
            cr.move_to(
                (width - room) / 2.,
                mid - f64::from(layout.pixel_size().1) / 2.,
            );
            pangocairo::functions::show_layout(&cr, &layout);
        }
        drop(cr);

        let data = surface.take_data()?;
        let side = r.ceil() as i32;
        let opaque = Rectangle::new(
            (side, 0).into(),
            ((w as i32 - side * 2).max(0), height).into(),
        );
        Ok(TextureBuffer::from_memory(
            renderer,
            &data,
            Fourcc::Argb8888,
            (w as i32, height),
            false,
            scale,
            Transform::Normal,
            vec![opaque],
        )?)
    }
}

/// GTK's icons: 8 pixels big with 2 pixel lines, on whole pixels.
fn draw_icon(
    cr: &cairo::Context,
    part: FramePart,
    maximized: bool,
    x: f64,
    y: f64,
) -> cairo::Result<()> {
    cr.save()?;
    cr.set_line_width(2.);
    match part {
        FramePart::Minimize => {
            cr.move_to(x - 4., y + 3.);
            cr.line_to(x + 4., y + 3.);
        }
        // "Back to its size" is a smaller square.
        FramePart::Maximize => {
            let s = if maximized { 2. } else { 3. };
            cr.rectangle(x - s, y - s, s * 2., s * 2.);
        }
        _ => {
            cr.rectangle(x - 4., y - 4., 8., 8.);
            cr.clip();
            cr.move_to(x - 5., y - 5.);
            cr.line_to(x + 5., y + 5.);
            cr.move_to(x + 5., y - 5.);
            cr.line_to(x - 5., y + 5.);
        }
    }
    cr.stroke()?;
    cr.restore()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parts() {
        let size = Size::from((800., 600.));
        let bar = TitleBar::new(niri_config::TitleBar::default());
        let at = |x: f64, y: f64| bar.part_at(Point::from((x, y)), size, 10.);
        assert_eq!(at(799., 0.), Some(FramePart::Close));
        assert_eq!(at(750., 20.), Some(FramePart::Maximize));
        assert_eq!(at(710., 20.), Some(FramePart::Minimize));
        assert_eq!(at(300., 20.), Some(FramePart::Bar));
        assert_eq!(at(300., 47.), None);
        assert_eq!(at(-5., 300.), Some(FramePart::Resize(ResizeEdge::LEFT)));
        assert_eq!(at(805., 300.), Some(FramePart::Resize(ResizeEdge::RIGHT)));
        assert_eq!(at(400., 605.), Some(FramePart::Resize(ResizeEdge::BOTTOM)));
        assert_eq!(at(400., -5.), Some(FramePart::Resize(ResizeEdge::TOP)));
        assert_eq!(
            at(805., 595.),
            Some(FramePart::Resize(ResizeEdge::BOTTOM | ResizeEdge::RIGHT))
        );
        assert_eq!(at(-11., 300.), None);
        assert_eq!(bar.part_at(Point::from((-1., 300.)), size, 0.), None);
    }

    #[test]
    fn layouts() {
        use FramePart::*;
        let none = || Vec::new();
        assert_eq!(
            sides("icon:minimize,maximize,close"),
            [none(), vec![Close, Maximize, Minimize]]
        );
        assert_eq!(
            sides("close,minimize:menu"),
            [vec![Close, Minimize], none()]
        );
        assert_eq!(sides("close"), [vec![Close], none()]);
        assert_eq!(sides(""), [none(), none()]);

        let bar = TitleBar::new(niri_config::TitleBar {
            layout: String::from("close:"),
            ..Default::default()
        });
        let at = |x: f64| bar.part_at(Point::from((x, 5.)), Size::from((800., 600.)), 0.);
        assert_eq!(at(0.), Some(Close));
        assert_eq!(at(60.), Some(Bar));
        assert_eq!(at(799.), Some(Bar));
    }
}
