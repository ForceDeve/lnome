//! A surface drawn with lnome_wallpaper_v1 scaling: sharp pixels, text cells expanded into
//! characters, or a generated picture (the black hole) on the GPU (shaders/scaled_surface.frag).
//! The client then uploads only a small buffer per frame: the low-resolution picture, one texel
//! per character cell, or (generated) just the time.

use std::rc::Rc;

use glam::{Mat3, Vec2};
use smithay::backend::renderer::buffer_y_inverted;
use smithay::backend::renderer::element::surface::WaylandSurfaceRenderElement;
use smithay::backend::renderer::element::{Element, Id, Kind, RenderElement, UnderlyingStorage};
use smithay::backend::renderer::gles::{
    GlesError, GlesFrame, GlesRenderer, GlesTexProgram, Uniform,
};
use smithay::backend::renderer::utils::{CommitCounter, DamageSet, OpaqueRegions};
use smithay::reexports::wayland_server::protocol::wl_surface::WlSurface;
use smithay::utils::user_data::UserDataMap;
use smithay::utils::{Buffer, Physical, Point, Rectangle, Scale, Size, Transform};
use smithay::wayland::shm::with_buffer_contents;

use super::gen_cells::{self, Cells, GEN_HEADER};
use super::renderer::{AsGlesFrame as _, NiriRenderer};
use super::scene_pack::{self, Scene};
use super::shaders::{self, mat3_uniform};
use crate::backend::tty::{TtyFrame, TtyRenderer, TtyRendererError};
use crate::protocols::lnome_wallpaper::WallpaperScaling;

/// The scene a surface names, read from its file once per name (scene_pack.rs).
struct SurfaceScene(std::cell::RefCell<Option<(String, Option<Rc<Scene>>)>>);

fn surface_scene(surface: &WlSurface) -> Option<Rc<Scene>> {
    let id = crate::protocols::lnome_wallpaper::surface_scene(surface)?;
    smithay::wayland::compositor::with_states(surface, |states| {
        states
            .data_map
            .insert_if_missing(|| SurfaceScene(std::cell::RefCell::new(None)));
        let mut slot = states.data_map.get::<SurfaceScene>()?.0.borrow_mut();
        if slot.as_ref().map(|(i, _)| i.as_str()) != Some(id.as_str()) {
            *slot = Some((id.clone(), scene_pack::load(&id)));
        }
        slot.as_ref().and_then(|(_, s)| s.clone())
    })
}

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
    /// The header texels, as 24-bit values.
    h: [u32; GEN_HEADER],
}

const GEN_MAGIC: u32 = 0x4c4e47;
const GEN_PALETTE_AT: usize = 32;
const GEN_PROGRAMS: u32 = 7;

impl GenLayout {
    fn read(elem: &WaylandSurfaceRenderElement<impl NiriRenderer>) -> Option<Self> {
        with_buffer_contents(elem.buffer(), |ptr, len, data| {
            let start = data.offset.max(0) as usize;
            if data.width < GEN_HEADER as i32 || start + GEN_HEADER * 4 > len {
                return None;
            }
            // SAFETY: the pool is at least `len` bytes and we stay inside it.
            let px = |i: usize| unsafe {
                let p = ptr.add(start + 4 * i);
                u32::from_le_bytes([*p, *p.add(1), *p.add(2), *p.add(3)]) & 0xffffff
            };
            let mut h = [0; GEN_HEADER];
            for (i, v) in h.iter_mut().enumerate() {
                *v = px(i);
            }
            if h[0] != GEN_MAGIC
                || h[1] == 0
                || (h[1] > GEN_PROGRAMS && h[1] != scene_pack::PROGRAM)
            {
                return None;
            }
            let g = GenLayout { h };
            let (w, ht) = (data.width as i64, data.height as i64);
            let (map_w, map_h) = (h[3] as i64, h[4] as i64);
            let mut ok = map_w <= w && map_h < ht;
            if h[1] == 1 {
                // The black hole needs its map and a sane disk.
                ok &= map_w > 0 && map_h > 0 && h[5] > 1000 && h[6] > h[5];
            }
            match h[14] {
                0 => (),
                1 => {
                    // Dithered: pixel size, palette in row 0.
                    let n = h[17] as i64;
                    ok &= h[15] >= 1 && n >= 1 && n <= 256 && GEN_PALETTE_AT as i64 + n <= w;
                }
                2 => {
                    // ASCII: the font below the map, palette (if any) in row 0.
                    let (glyphs, cw, ch) = (h[18] as i64, h[19] as i64, h[20] as i64);
                    ok &= glyphs >= 1
                        && cw >= 1
                        && ch >= 1
                        && glyphs * cw <= w
                        && 1 + map_h + ch <= ht
                        && h[23] >= 1
                        && h[24] >= 1
                        && GEN_PALETTE_AT as i64 + h[17] as i64 <= w;
                }
                _ => ok = false,
            }
            ok.then_some(g)
        })
        .ok()
        .flatten()
    }

    /// Uniforms g0..g6 (see shaders/scaled_surface.frag).
    fn uniforms(&self) -> [[f32; 4]; 7] {
        let h = &self.h;
        let f = |i: usize| h[i] as f32;
        let k = |i: usize, d: f32| h[i] as f32 / d;
        let s = |i: usize| signed24(h[i]) as f32;
        let flags = h[25];
        let mono = h[26];
        [
            [f(1), k(2, 1000.), f(13), f(14)],
            [k(5, 1000.), k(6, 1000.), k(7, 100000.), k(8, 1000.)],
            [k(9, 1000.), f(10), k(11, 1000.), k(12, 1000.)],
            [f(15), f(16), f(17), f(18)],
            [f(19), f(20), s(21), s(22)],
            [
                (flags & 3) as f32,
                ((mono >> 16) & 0xff) as f32 / 255.,
                ((mono >> 8) & 0xff) as f32 / 255.,
                (mono & 0xff) as f32 / 255.,
            ],
            [f(23), f(24), f(27), 0.],
        ]
    }
}

#[derive(Debug)]
pub struct ScaledSurfaceRenderElement<R: NiriRenderer> {
    inner: WaylandSurfaceRenderElement<R>,
    program: GlesTexProgram,
    /// The program is the one that only looks characters up (shaders/cells_surface.frag).
    is_lookup: bool,
    scaling: WallpaperScaling,
    text: Option<TextLayout>,
    generated: Option<GenLayout>,
    /// Which frame a generated picture is at: it moves without the client committing.
    frame: Option<CommitCounter>,
    /// ASCII / dithered, worked out once per character or block (gen_cells.rs).
    cells: Option<Cells>,
    scale: Scale<f64>,
}

impl<R: NiriRenderer> ScaledSurfaceRenderElement<R> {
    /// None when there's nothing to do differently (smooth scaling, no shader, or a text_cells
    /// buffer that isn't one): then draw `elem` as usual.
    pub fn new(
        elem: WaylandSurfaceRenderElement<R>,
        scaling: WallpaperScaling,
        scale: Scale<f64>,
        renderer: &mut R,
        surface: &WlSurface,
    ) -> Result<Self, WaylandSurfaceRenderElement<R>> {
        if scaling == WallpaperScaling::Smooth {
            return Err(elem);
        }
        let text = if scaling == WallpaperScaling::TextCells {
            match TextLayout::read(&elem) {
                Some(t) => Some(t),
                None => return Err(elem),
            }
        } else {
            None
        };
        let mut generated = None;
        let mut frame = None;
        let mut cells = None;
        let mut scene: Option<Rc<Scene>> = None;
        if scaling == WallpaperScaling::Generated {
            if Id::from_wayland_resource(surface) == *elem.id() {
                let commit = elem.current_commit();
                let read = || GenLayout::read(&elem).map(|g| g.h);
                let Some((h, at)) = gen_cells::frame(surface, commit, read) else {
                    return Err(elem);
                };
                let g = GenLayout { h };
                if h[1] == scene_pack::PROGRAM {
                    scene = surface_scene(surface);
                    if scene.is_none() {
                        return Err(elem);
                    }
                }
                cells = gen_cells::prepare(
                    renderer.as_gles_renderer(),
                    surface,
                    elem.buffer(),
                    commit,
                    at,
                    &g.h,
                    g.uniforms(),
                    elem.geometry(scale).size,
                    scene.as_deref(),
                );
                frame = Some(at);
                generated = Some(g);
            } else {
                generated = GenLayout::read(&elem).filter(|g| g.h[1] != scene_pack::PROGRAM);
                if generated.is_none() {
                    return Err(elem);
                }
            }
        }
        let gles = renderer.as_gles_renderer();
        let lookup = cells
            .as_ref()
            .filter(|c| c.on == 1.)
            .and_then(|_| shaders::cells_surface(gles));
        let is_lookup = lookup.is_some();
        let program = match &scene {
            Some(s) => lookup.or_else(|| shaders::scene_surface(gles, s)),
            None => lookup.or_else(|| shaders::scaled_surface(gles)),
        };
        let Some(program) = program else {
            return Err(elem);
        };
        Ok(Self {
            inner: elem,
            program,
            is_lookup,
            scaling,
            text,
            generated,
            frame,
            cells,
            scale,
        })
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

        if let (true, Some(g), Some(c)) = (self.is_lookup, &self.generated, &self.cells) {
            return Self::lookup_uniforms(g, c, buf_size, elem_size, input_to_geo);
        }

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
        let (grid, gen) = match self.generated {
            Some(g) => ((g.h[3] as f32, g.h[4] as f32), g.uniforms()),
            None => ((t.cols as f32, t.rows as f32), [[0.; 4]; 7]),
        };
        let mut uniforms = vec![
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
        ];
        for (i, v) in gen.iter().enumerate() {
            const NAMES: [&str; 7] = ["g0", "g1", "g2", "g3", "g4", "g5", "g6"];
            uniforms.push(Uniform::new(NAMES[i], (v[0], v[1], v[2], v[3])));
        }
        // Always unit 1: never the same unit as tex, which can be another kind of sampler.
        uniforms.push(Uniform::new("cells", 1i32));
        let (on, size, base) = match &self.cells {
            Some(c) => (c.on, c.size, c.base),
            None => (0., (1., 1.), 0.),
        };
        uniforms.push(Uniform::new("cells_on", on));
        uniforms.push(Uniform::new("cells_size", size));
        uniforms.push(Uniform::new("cells_base", base));
        uniforms
    }

    /// For shaders/cells_surface.frag. What's the same for every pixel is worked out here.
    fn lookup_uniforms(
        gen: &GenLayout,
        cells: &Cells,
        buf_size: Vec2,
        elem_size: Vec2,
        input_to_geo: Mat3,
    ) -> Vec<Uniform<'static>> {
        let g = gen.uniforms();
        let (time, drift) = (g[0][1], g[0][2]);
        let mut origin = Vec2::new(g[4][2], g[4][3]);
        if drift > 0. {
            let at = Vec2::new((time * 0.011).sin(), (time * 0.017 + 1.3).sin());
            origin -= (drift * at + 0.5).floor();
        }
        let mono = &g[5][1..];
        let is_mono = mono.iter().any(|c| *c > 0.);
        let tinted = gen.h[25] & 1 != 0;
        let mono_bg = 255. / 900. / (g[3][3] - 1.).max(1.);
        vec![
            Uniform::new("tex_size", buf_size.to_array()),
            Uniform::new("elem_size", elem_size.to_array()),
            mat3_uniform("input_to_geo", input_to_geo),
            Uniform::new("cell", (g[4][0], g[4][1])),
            Uniform::new("origin", origin.to_array()),
            Uniform::new("font_at", 1. + gen.h[4] as f32),
            // Always unit 1, as below.
            Uniform::new("cells", 1i32),
            Uniform::new("cells_size", cells.size),
            Uniform::new("tinted", if tinted { 1f32 } else { 0f32 }),
            Uniform::new(
                "mono",
                (mono[0], mono[1], mono[2], if is_mono { 1f32 } else { 0f32 }),
            ),
            Uniform::new("mono_bg", mono_bg),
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
        self.frame.unwrap_or_else(|| self.inner.current_commit())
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
        // Generated, with a new time (or map): every pixel of the picture moves.
        if self.frame.is_some() && self.frame == commit {
            return DamageSet::default();
        }
        let damage = self.inner.damage_since(scale, commit);
        if self.generated.is_some() {
            if self.frame.is_none() && damage.is_empty() {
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
        let cells = self.cells.as_ref();
        let _ = frame.with_context(|gl| unsafe { gen_cells::bind_for_draw(gl, cells) });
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
        let _ = frame.with_context(|gl| unsafe { gen_cells::unbind_after_draw(gl, cells) });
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
        let cells = self.cells.as_ref();
        let _ = frame
            .as_gles_frame()
            .with_context(|gl| unsafe { gen_cells::bind_for_draw(gl, cells) });
        frame
            .as_gles_frame()
            .override_default_tex_program(self.program.clone(), self.compute_uniforms());
        let res = RenderElement::draw(&self.inner, frame, src, dst, damage, opaque_regions, cache);
        frame.as_gles_frame().clear_tex_program_override();
        let _ = frame
            .as_gles_frame()
            .with_context(|gl| unsafe { gen_cells::unbind_after_draw(gl, cells) });
        res
    }

    fn underlying_storage(
        &self,
        _renderer: &mut TtyRenderer<'render>,
    ) -> Option<UnderlyingStorage<'_>> {
        None
    }
}
