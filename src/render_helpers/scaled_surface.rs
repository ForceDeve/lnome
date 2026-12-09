//! A surface drawn with lnome_wallpaper_v1 scaling: sharp pixels, text cells expanded into
//! characters, or a generated picture (the black hole) on the GPU (shaders/scaled_surface.frag).
//! The client then uploads only a small buffer per frame: the low-resolution picture, one texel
//! per character cell, or (generated) just the time.

use glam::{Mat3, Vec2};
use smithay::backend::renderer::buffer_y_inverted;
use smithay::backend::renderer::element::surface::WaylandSurfaceRenderElement;
use smithay::backend::renderer::element::{Element, Id, Kind, RenderElement, UnderlyingStorage};
use smithay::backend::renderer::gles::{
    GlesError, GlesFrame, GlesRenderer, GlesTexProgram, Uniform,
};
use smithay::backend::renderer::utils::{CommitCounter, DamageSet, OpaqueRegions};
use smithay::utils::user_data::UserDataMap;
use smithay::utils::{Buffer, Physical, Point, Rectangle, Scale, Size, Transform};
use smithay::wayland::shm::with_buffer_contents;

use super::renderer::{AsGlesFrame as _, NiriRenderer};
use super::shaders::{mat3_uniform, Shaders};
use crate::backend::tty::{TtyFrame, TtyRenderer, TtyRendererError};
use crate::protocols::lnome_wallpaper::WallpaperScaling;

/// The text_cells header (row 0 of the buffer); see resources/lnome-wallpaper-v1.xml.
#[derive(Debug, Clone, Copy, PartialEq)]
struct TextLayout {
    cols: i32,
    rows: i32,
    cell_w: i32,
    cell_h: i32,
    origin_x: i32,
    origin_y: i32,
    tinted: bool,
    mono: u32,
    glyphs: i32,
}

const MAGIC: u32 = 0x4c4e4d;

fn signed24(v: u32) -> i32 {
    ((v << 8) as i32) >> 8
}

impl TextLayout {
    fn read(elem: &WaylandSurfaceRenderElement<impl NiriRenderer>) -> Option<Self> {
        with_buffer_contents(elem.buffer(), |ptr, len, data| {
            let start = data.offset.max(0) as usize;
            if data.width < 9 || start + 9 * 4 > len {
                return None;
            }
            // SAFETY: the pool is at least `len` bytes and we stay inside it.
            let px = |i: usize| unsafe {
                let p = ptr.add(start + 4 * i);
                u32::from_le_bytes([*p, *p.add(1), *p.add(2), *p.add(3)]) & 0xffffff
            };
            if px(0) != MAGIC {
                return None;
            }
            let layout = TextLayout {
                cols: px(1) as i32,
                rows: px(2) as i32,
                cell_w: (px(3) >> 8) as i32,
                cell_h: (px(3) & 0xff) as i32,
                origin_x: signed24(px(4)),
                origin_y: signed24(px(5)),
                tinted: px(6) & 1 != 0,
                mono: px(7),
                glyphs: px(8) as i32,
            };
            let ok = layout.cols > 0
                && layout.rows > 0
                && layout.cell_w > 0
                && layout.cell_h > 0
                && layout.rows + 1 + layout.cell_h <= data.height
                && layout.glyphs * layout.cell_w <= data.width
                && layout.cols <= data.width;
            ok.then_some(layout)
        })
        .ok()
        .flatten()
    }
}

/// The generated header (row 0 of the buffer); see resources/lnome-wallpaper-v1.xml.
#[derive(Debug, Clone, Copy, PartialEq)]
struct GenLayout {
    time: f32,
    map_w: i32,
    map_h: i32,
    r_in: f32,
    r_out: f32,
    speed: f32,
    beaming: f32,
    exposure: f32,
}

const GEN_MAGIC: u32 = 0x4c4e47;

impl GenLayout {
    fn read(elem: &WaylandSurfaceRenderElement<impl NiriRenderer>) -> Option<Self> {
        with_buffer_contents(elem.buffer(), |ptr, len, data| {
            let start = data.offset.max(0) as usize;
            if data.width < 10 || start + 10 * 4 > len {
                return None;
            }
            // SAFETY: the pool is at least `len` bytes and we stay inside it.
            let px = |i: usize| unsafe {
                let p = ptr.add(start + 4 * i);
                u32::from_le_bytes([*p, *p.add(1), *p.add(2), *p.add(3)]) & 0xffffff
            };
            if px(0) != GEN_MAGIC || px(1) != 1 {
                return None;
            }
            let layout = GenLayout {
                time: px(2) as f32 / 1000.,
                map_w: px(3) as i32,
                map_h: px(4) as i32,
                r_in: px(5) as f32 / 1000.,
                r_out: px(6) as f32 / 1000.,
                speed: px(7) as f32 / 100000.,
                beaming: px(8) as f32 / 1000.,
                exposure: px(9) as f32 / 1000.,
            };
            let ok = layout.map_w > 0
                && layout.map_h > 0
                && layout.map_w <= data.width
                && layout.map_h < data.height
                && layout.r_in > 1.
                && layout.r_out > layout.r_in;
            ok.then_some(layout)
        })
        .ok()
        .flatten()
    }
}

#[derive(Debug)]
pub struct ScaledSurfaceRenderElement<R: NiriRenderer> {
    inner: WaylandSurfaceRenderElement<R>,
    program: GlesTexProgram,
    scaling: WallpaperScaling,
    text: Option<TextLayout>,
    generated: Option<GenLayout>,
    scale: Scale<f64>,
}

impl<R: NiriRenderer> ScaledSurfaceRenderElement<R> {
    /// None when there's nothing to do differently (smooth scaling, no shader, or a text_cells
    /// buffer that isn't one): then draw `elem` as usual.
    pub fn new(
        elem: WaylandSurfaceRenderElement<R>,
        program: Option<GlesTexProgram>,
        scaling: WallpaperScaling,
        scale: Scale<f64>,
    ) -> Result<Self, WaylandSurfaceRenderElement<R>> {
        if scaling == WallpaperScaling::Smooth {
            return Err(elem);
        }
        let Some(program) = program else {
            return Err(elem);
        };
        let text = if scaling == WallpaperScaling::TextCells {
            match TextLayout::read(&elem) {
                Some(t) => Some(t),
                None => return Err(elem),
            }
        } else {
            None
        };
        let generated = if scaling == WallpaperScaling::Generated {
            match GenLayout::read(&elem) {
                Some(g) => Some(g),
                None => return Err(elem),
            }
        } else {
            None
        };
        Ok(Self {
            inner: elem,
            program,
            scaling,
            text,
            generated,
            scale,
        })
    }

    pub fn shader(renderer: &mut R) -> Option<GlesTexProgram> {
        Shaders::get(renderer).scaled_surface.clone()
    }

    fn compute_uniforms(&self) -> Vec<Uniform<'static>> {
        let elem_geo = self.inner.geometry(self.scale);
        let elem_size = Vec2::new(elem_geo.size.w as f32, elem_geo.size.h as f32);

        let buf_size = self.inner.buffer_size();
        let buf_size = Vec2::new(buf_size.w as f32, buf_size.h as f32);

        let view = self.inner.view();
        let src_loc = Vec2::new(view.src.loc.x as f32, view.src.loc.y as f32);
        let src_size = Vec2::new(view.src.size.w as f32, view.src.size.h as f32);

        // Same as ClippedSurfaceRenderElement, with the surface itself as the geometry.
        let transform = match self.inner.transform() {
            Transform::_90 => Transform::_270,
            Transform::_270 => Transform::_90,
            x => x,
        };
        let transform_matrix = Mat3::from_translation(Vec2::new(0.5, 0.5))
            * Mat3::from_cols_array(transform.matrix().as_ref())
            * Mat3::from_translation(-Vec2::new(0.5, 0.5));
        let y_invert = if buffer_y_inverted(self.inner.buffer()).unwrap_or(false) {
            Mat3::from_scale(Vec2::new(1., -1.))
        } else {
            Mat3::IDENTITY
        };
        let input_to_geo = transform_matrix
            * Mat3::from_scale(buf_size / src_size)
            * Mat3::from_translation(-src_loc / buf_size)
            * y_invert;

        let t = self.text.unwrap_or(TextLayout {
            cols: 1,
            rows: 1,
            cell_w: 1,
            cell_h: 1,
            origin_x: 0,
            origin_y: 0,
            tinted: false,
            mono: 0,
            glyphs: 1,
        });
        let mono = [
            ((t.mono >> 16) & 0xff) as f32 / 255.,
            ((t.mono >> 8) & 0xff) as f32 / 255.,
            (t.mono & 0xff) as f32 / 255.,
        ];
        let mode = match self.scaling {
            WallpaperScaling::TextCells => 2f32,
            WallpaperScaling::Generated => 3f32,
            _ => 1f32,
        };
        let (grid, time, disk, look) = match self.generated {
            Some(g) => (
                (g.map_w as f32, g.map_h as f32),
                g.time,
                (g.r_in, g.r_out),
                (g.speed, g.beaming, g.exposure),
            ),
            None => ((t.cols as f32, t.rows as f32), 0., (3., 14.), (0., 0., 1.)),
        };
        vec![
            Uniform::new("mode", mode),
            Uniform::new("tex_size", (buf_size.x, buf_size.y)),
            Uniform::new("elem_size", (elem_size.x, elem_size.y)),
            mat3_uniform("input_to_geo", input_to_geo),
            Uniform::new("grid", grid),
            Uniform::new("cell", (t.cell_w as f32, t.cell_h as f32)),
            Uniform::new("origin", (t.origin_x as f32, t.origin_y as f32)),
            Uniform::new("tinted", if t.tinted { 1f32 } else { 0f32 }),
            Uniform::new("mono", (mono[0], mono[1], mono[2])),
            Uniform::new("nglyph", t.glyphs as f32),
            Uniform::new("time", time),
            Uniform::new("disk", disk),
            Uniform::new("look", look),
        ]
    }

    /// Text cells: the client damages cells in buffer coordinates, which on screen are
    /// somewhere else entirely; map them back to the characters they stand for.
    fn text_damage(
        &self,
        t: &TextLayout,
        damage: DamageSet<i32, Physical>,
        scale: Scale<f64>,
    ) -> DamageSet<i32, Physical> {
        let geo = self.inner.geometry(scale);
        let whole = Rectangle::from_size(geo.size);
        let buf = self.inner.buffer_size();
        if geo.size.w <= 0 || geo.size.h <= 0 || buf.w <= 0 || buf.h <= 0 {
            return DamageSet::from_slice(&[whole]);
        }
        let (ew, eh) = (geo.size.w as i64, geo.size.h as i64);
        let (bw, bh) = (buf.w as i64, buf.h as i64);
        let mut out = Vec::new();
        for r in damage.into_iter() {
            let bx0 = (r.loc.x as i64 * bw / ew).max(0);
            let bx1 = (((r.loc.x + r.size.w) as i64 * bw + ew - 1) / ew).min(bw);
            let by0 = (r.loc.y as i64 * bh / eh).max(0);
            let by1 = (((r.loc.y + r.size.h) as i64 * bh + eh - 1) / eh).min(bh);
            // The header or the font changed: everything may look different.
            if by0 < 1 || by1 > 1 + t.rows as i64 {
                return DamageSet::from_slice(&[whole]);
            }
            let (c0, c1) = (bx0.min(t.cols as i64), bx1.min(t.cols as i64));
            let (r0, r1) = (by0 - 1, by1 - 1);
            if c1 <= c0 || r1 <= r0 {
                continue;
            }
            let rect = Rectangle::new(
                Point::from((
                    t.origin_x + c0 as i32 * t.cell_w,
                    t.origin_y + r0 as i32 * t.cell_h,
                )),
                Size::from(((c1 - c0) as i32 * t.cell_w, (r1 - r0) as i32 * t.cell_h)),
            );
            if let Some(rect) = rect.intersection(whole) {
                out.push(rect);
            }
        }
        DamageSet::from_slice(&out)
    }
}

impl<R: NiriRenderer> Element for ScaledSurfaceRenderElement<R> {
    fn id(&self) -> &Id {
        self.inner.id()
    }

    fn current_commit(&self) -> CommitCounter {
        self.inner.current_commit()
    }

    fn geometry(&self, scale: Scale<f64>) -> Rectangle<i32, Physical> {
        self.inner.geometry(scale)
    }

    fn src(&self) -> Rectangle<f64, Buffer> {
        self.inner.src()
    }

    fn transform(&self) -> Transform {
        self.inner.transform()
    }

    fn damage_since(
        &self,
        scale: Scale<f64>,
        commit: Option<CommitCounter>,
    ) -> DamageSet<i32, Physical> {
        let damage = self.inner.damage_since(scale, commit);
        if self.generated.is_some() {
            // A new time (or map): every pixel of the picture moves.
            if damage.is_empty() {
                return damage;
            }
            return DamageSet::from_slice(&[Rectangle::from_size(self.inner.geometry(scale).size)]);
        }
        match &self.text {
            Some(t) => self.text_damage(t, damage, scale),
            None => damage,
        }
    }

    fn opaque_regions(&self, scale: Scale<f64>) -> OpaqueRegions<i32, Physical> {
        if self.text.is_some() || self.generated.is_some() {
            // Every pixel is drawn opaque (text: black outside the grid).
            OpaqueRegions::from_slice(&[Rectangle::from_size(self.inner.geometry(scale).size)])
        } else {
            self.inner.opaque_regions(scale)
        }
    }

    fn alpha(&self) -> f32 {
        self.inner.alpha()
    }

    fn kind(&self) -> Kind {
        // Never scanned out directly: the buffer isn't the picture.
        Kind::Unspecified
    }
}

impl RenderElement<GlesRenderer> for ScaledSurfaceRenderElement<GlesRenderer> {
    fn draw(
        &self,
        frame: &mut GlesFrame<'_, '_>,
        src: Rectangle<f64, Buffer>,
        dst: Rectangle<i32, Physical>,
        damage: &[Rectangle<i32, Physical>],
        opaque_regions: &[Rectangle<i32, Physical>],
        cache: Option<&UserDataMap>,
    ) -> Result<(), GlesError> {
        frame.override_default_tex_program(self.program.clone(), self.compute_uniforms());
        let res = RenderElement::<GlesRenderer>::draw(
            &self.inner,
            frame,
            src,
            dst,
            damage,
            opaque_regions,
            cache,
        );
        frame.clear_tex_program_override();
        res
    }

    fn underlying_storage(&self, _renderer: &mut GlesRenderer) -> Option<UnderlyingStorage<'_>> {
        None
    }
}

impl<'render> RenderElement<TtyRenderer<'render>>
    for ScaledSurfaceRenderElement<TtyRenderer<'render>>
{
    fn draw(
        &self,
        frame: &mut TtyFrame<'render, '_, '_>,
        src: Rectangle<f64, Buffer>,
        dst: Rectangle<i32, Physical>,
        damage: &[Rectangle<i32, Physical>],
        opaque_regions: &[Rectangle<i32, Physical>],
        cache: Option<&UserDataMap>,
    ) -> Result<(), TtyRendererError<'render>> {
        frame
            .as_gles_frame()
            .override_default_tex_program(self.program.clone(), self.compute_uniforms());
        let res = RenderElement::draw(&self.inner, frame, src, dst, damage, opaque_regions, cache);
        frame.as_gles_frame().clear_tex_program_override();
        res
    }

    fn underlying_storage(
        &self,
        _renderer: &mut TtyRenderer<'render>,
    ) -> Option<UnderlyingStorage<'_>> {
        None
    }
}
