//! lnome: ASCII and dithered generated wallpapers, drawn the way a text terminal draws.
//!
//! The picture is worked out once per character (or dithered block) into a small texture, and
//! only when the wallpaper sends a new frame; drawing the screen then just looks the characters
//! up, so a window moving over the wallpaper costs no scene work at all. ASCII also chooses the
//! characters here, with the wallpaper's steadiness (shaders/scaled_surface.frag, CELL_PASS).
//!
//! Before this, either every screen pixel worked the whole scene out again on every redraw, or
//! the wallpaper did it in its own GL context and sent the characters over (text_cells): a GPU
//! readback, a pass on the CPU and an upload per frame, in two processes.

use crate::render_helpers::scene_pack::{self, Scene};
use std::cell::RefCell;
use std::ffi::CStr;
use std::rc::Rc;
use std::sync::OnceLock;
use std::time::{Duration, Instant};

use smithay::backend::allocator::Fourcc;
use smithay::backend::renderer::gles::{ffi, link_program, GlesRenderer, GlesTexture};
use smithay::backend::renderer::utils::{CommitCounter, RendererSurfaceStateUserData};
use smithay::backend::renderer::{
    ContextId, ImportMem as _, Offscreen as _, Renderer as _, Texture as _,
};
use smithay::reexports::wayland_server::protocol::wl_buffer::WlBuffer;
use smithay::reexports::wayland_server::protocol::wl_shm;
use smithay::reexports::wayland_server::protocol::wl_surface::WlSurface;
use smithay::utils::{Physical, Rectangle, Size};
use smithay::wayland::compositor::{with_states, SurfaceData};
use smithay::wayland::shm::with_buffer_contents;

/// Header texels niri reads (resources/lnome-wallpaper-v1.xml).
pub const GEN_HEADER: usize = 29;
/// Header texel with the frames a second niri moves the scene at by itself; 0 = it stands still
/// until the next commit.
const FPS_AT: usize = 28;

/// Any other redraw carries the wallpaper's next frame along once this much of its time is over.
const RIDE: f32 = 0.6;
/// While other programs redraw the screen anyway, how long the wallpaper waits for one of those
/// redraws before it asks for its own, in frames.
const PATIENCE: f32 = 1.5;

/// The scene's clock, per surface: the client says where it starts and how fast it goes, niri
/// moves it on. Between commits the client sleeps.
struct Clock {
    /// The client's last commit, and its header.
    commit: CommitCounter,
    header: [u32; GEN_HEADER],
    since: Instant,
    /// The frame on screen: its time, and when it was worked out.
    time_ms: u32,
    /// When that frame was meant to be. Riding along with others is early one time and late the
    /// next; counted from here, the frames a second stay what the client asked for.
    beat: Instant,
    /// Counts frames, the client's and ours: what damage tracking sees instead of commits.
    serial: CommitCounter,
    visible: bool,
}

struct SurfaceClock(RefCell<Option<Clock>>);

impl Clock {
    fn frame(&self) -> Option<Duration> {
        let fps = self.header[FPS_AT];
        (1..=240)
            .contains(&fps)
            .then(|| Duration::from_secs(1) / fps)
    }
}

/// The header to draw `surface` with now (its time is this frame's) and which frame that is.
/// `read` reads the header from the client's buffer, only after a commit.
pub fn frame(
    surface: &WlSurface,
    commit: CommitCounter,
    read: impl FnOnce() -> Option<[u32; GEN_HEADER]>,
) -> Option<([u32; GEN_HEADER], CommitCounter)> {
    with_states(surface, |states| {
        states
            .data_map
            .insert_if_missing(|| SurfaceClock(RefCell::new(None)));
        let mut slot = states.data_map.get::<SurfaceClock>()?.0.borrow_mut();
        let now = Instant::now();
        match &mut *slot {
            Some(c) if c.commit == commit => {
                if let Some(frame) = c.frame() {
                    if c.visible && now >= c.beat + frame.mul_f32(RIDE) {
                        let ms = (now - c.since).as_millis() as u32;
                        c.time_ms = c.header[2].wrapping_add(ms) & 0xffffff;
                        c.beat = now.max(c.beat + frame);
                        c.serial.increment();
                    }
                }
            }
            _ => {
                let header = read()?;
                let mut serial = match &*slot {
                    Some(c) => c.serial,
                    // Far above any real commit count: a surface that switches between this and
                    // an ordinary buffer is then always redrawn whole.
                    None => CommitCounter::from(usize::MAX / 2),
                };
                serial.increment();
                let visible = slot.as_ref().is_none_or(|c| c.visible);
                *slot = Some(Clock {
                    commit,
                    header,
                    since: now,
                    time_ms: header[2],
                    beat: now,
                    serial,
                    visible,
                });
            }
        }
        let c = slot.as_ref()?;
        let mut header = c.header;
        header[2] = c.time_ms;
        Some((header, c.serial))
    })
}

/// Was the surface on screen in the last frame? Covered, its clock doesn't cost anything.
pub fn set_visible(states: &SurfaceData, visible: bool) {
    if let Some(clock) = states.data_map.get::<SurfaceClock>() {
        if let Some(c) = &mut *clock.0.borrow_mut() {
            c.visible = visible;
        }
    }
}

/// When `surface` needs a redraw for its next frame, if nothing else causes one before. `company`:
/// other programs are redrawing the screen right now.
pub fn next_frame(surface: &WlSurface, company: bool) -> Option<Instant> {
    with_states(surface, |states| {
        let slot = states.data_map.get::<SurfaceClock>()?.0.borrow();
        let c = slot.as_ref()?;
        let frame = c.frame()?;
        let wait = if company {
            frame.mul_f32(PATIENCE)
        } else {
            frame
        };
        c.visible.then(|| c.beat + wait)
    })
}

/// The cached picture, for the screen pass.
#[derive(Debug, Clone)]
pub struct Cells {
    pub texture: GlesTexture,
    /// 1 = ASCII keys, 2 = dithered colours (the shader's cells_on).
    pub on: f32,
    pub size: (f32, f32),
    pub base: f32,
}

/// Uniforms of the cell pass, in this order.
const NAMES: [&CStr; 16] = [
    c"tex",
    c"prev",
    c"tex_size",
    c"elem_size",
    c"grid",
    c"g0",
    c"g1",
    c"g2",
    c"g3",
    c"g4",
    c"g5",
    c"g6",
    c"fresh",
    c"steady",
    c"cells_size",
    c"cells_base",
];
const TEX: usize = 0;
const PREV: usize = 1;
const TEX_SIZE: usize = 2;
const ELEM_SIZE: usize = 3;
const GRID: usize = 4;
const G0: usize = 5;
const FRESH: usize = 12;
const STEADY: usize = 13;
const CELLS_SIZE: usize = 14;
const CELLS_BASE: usize = 15;

#[derive(Debug)]
struct Program {
    program: ffi::types::GLuint,
    vert: ffi::types::GLint,
    /// Kept for as long as the context: making one for every frame costs more than the drawing.
    fbo: ffi::types::GLuint,
    u: [ffi::types::GLint; NAMES.len()],
}

/// Compiled on first use, once per GL context (the scene takes the driver a second or two); a
/// packaged scene's once per scene version (scene_pack.rs), under its key.
struct ProgramSlot(RefCell<std::collections::HashMap<String, Option<Rc<Program>>>>);

fn program(renderer: &mut GlesRenderer, scene: Option<&Scene>) -> Option<Rc<Program>> {
    let key = scene.map_or(String::new(), |s| s.key.clone());
    let data = renderer.egl_context().user_data();
    data.insert_if_missing(|| ProgramSlot(RefCell::new(Default::default())));
    if let Some(p) = data.get::<ProgramSlot>().unwrap().0.borrow().get(&key) {
        return p.clone();
    }

    let base = include_str!("shaders/scaled_surface.frag");
    let base = match scene {
        Some(s) => scene_pack::insert(base, s)?,
        None => base.to_owned(),
    };
    let frag = base.replace("//_DEFINES_", "#define CELL_PASS\n");
    let compiled = renderer
        .with_context(|gl| unsafe {
            let program = link_program(gl, include_str!("shaders/blur.vert"), &frag)?;
            let mut u = [0; NAMES.len()];
            for (i, name) in NAMES.iter().enumerate() {
                u[i] = gl.GetUniformLocation(program, name.as_ptr());
            }
            let mut fbo = 0;
            gl.GenFramebuffers(1, &mut fbo);
            Ok::<_, smithay::backend::renderer::gles::GlesError>(Program {
                program,
                fbo,
                vert: gl.GetAttribLocation(program, c"vert".as_ptr()),
                u,
            })
        })
        .and_then(|r| r);
    let p = match compiled {
        Ok(p) => Some(Rc::new(p)),
        Err(err) => {
            warn!("error compiling the wallpaper's cell pass, drawing it per pixel: {err:?}");
            None
        }
    };
    let data = renderer.egl_context().user_data();
    let mut all = data.get::<ProgramSlot>().unwrap().0.borrow_mut();
    all.retain(|k, p| k.is_empty() || p.is_some()); // a scene that failed may have been fixed since
    all.insert(key, p.clone());
    p
}

/// Compiles the cell pass (for warm_shaders.rs).
pub fn warm(renderer: &mut GlesRenderer) {
    let _ = program(renderer, None);
}

/// What the cached textures belong to, per surface.
#[derive(Default)]
struct State {
    ctx: Option<ContextId<GlesTexture>>,
    commit: Option<CommitCounter>,
    /// Which frame of the scene's clock the keys hold.
    frame: Option<CommitCounter>,
    /// Header row and map, copied from the client's buffer.
    aux: Option<GlesTexture>,
    /// ASCII: this frame's and last frame's keys; dithered: [0].
    keys: [Option<GlesTexture>; 2],
    cur: usize,
    /// What the keys mean: a change means last frame's can't be held on to.
    shape: [u32; 8],
    out: Option<Cells>,
}

struct SurfaceCells(RefCell<State>);

fn enabled() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| std::env::var_os("LNOME_GEN_CELLS").is_none_or(|v| v != "0"))
}

/// Copies rows 0..rows of the client's (A/X)RGB8888 shm buffer.
fn copy_rows(buffer: &WlBuffer, rows: i32) -> Option<(Vec<u8>, i32)> {
    with_buffer_contents(buffer, |ptr, len, data| {
        if !matches!(
            data.format,
            wl_shm::Format::Argb8888 | wl_shm::Format::Xrgb8888
        ) || data.width <= 0
            || rows > data.height
        {
            return None;
        }
        let (w, stride, off) = (
            data.width as usize,
            data.stride as usize,
            data.offset as usize,
        );
        let rows = rows as usize;
        if off + stride * (rows - 1) + w * 4 > len {
            return None;
        }
        let mut v = Vec::with_capacity(w * 4 * rows);
        for y in 0..rows {
            // SAFETY: inside the pool, checked above.
            let row = unsafe { std::slice::from_raw_parts(ptr.add(off + y * stride), w * 4) };
            v.extend_from_slice(row);
        }
        Some((v, data.width))
    })
    .ok()
    .flatten()
}

unsafe fn bind(gl: &ffi::Gles2, unit: ffi::types::GLenum, tex: ffi::types::GLuint) {
    gl.ActiveTexture(unit);
    gl.BindTexture(ffi::TEXTURE_2D, tex);
    gl.TexParameteri(
        ffi::TEXTURE_2D,
        ffi::TEXTURE_MIN_FILTER,
        ffi::NEAREST as i32,
    );
    gl.TexParameteri(
        ffi::TEXTURE_2D,
        ffi::TEXTURE_MAG_FILTER,
        ffi::NEAREST as i32,
    );
    gl.TexParameteri(
        ffi::TEXTURE_2D,
        ffi::TEXTURE_WRAP_S,
        ffi::CLAMP_TO_EDGE as i32,
    );
    gl.TexParameteri(
        ffi::TEXTURE_2D,
        ffi::TEXTURE_WRAP_T,
        ffi::CLAMP_TO_EDGE as i32,
    );
}

/// The cached picture for a generated ASCII or dithered surface, worked out again only if the
/// surface committed or its clock moved on since. None: draw it per pixel as before.
#[allow(clippy::too_many_arguments)]
pub fn prepare(
    renderer: &mut GlesRenderer,
    surface: &WlSurface,
    buffer: &WlBuffer,
    commit: CommitCounter,
    frame: CommitCounter,
    h: &[u32; GEN_HEADER],
    g: [[f32; 4]; 7],
    elem_size: Size<i32, Physical>,
    scene: Option<&Scene>,
) -> Option<Cells> {
    let style = h[14];
    if !(style == 1 || style == 2) || !enabled() || elem_size.w <= 0 || elem_size.h <= 0 {
        return None;
    }
    let ascii = style == 2;
    let (size, base) = if ascii {
        ((h[23] as i32, h[24] as i32), 0)
    } else {
        // Dithered blocks move with the drift: room for them on every side.
        let k = h[15].max(1) as i32;
        let base = (h[13] as i32 + k) / k + 1;
        (
            (
                (elem_size.w + k - 1) / k + 2 * base,
                (elem_size.h + k - 1) / k + 2 * base,
            ),
            base,
        )
    };
    if size.0 <= 0 || size.1 <= 0 || size.0 > 8192 || size.1 > 8192 {
        return None;
    }
    let shape = [
        style,
        size.0 as u32,
        size.1 as u32,
        h[18],
        h[25] & 3,
        h[26],
        h[17],
        h[1],
    ];
    let prog = program(renderer, scene)?;
    let ctx = renderer.context_id();

    with_states(surface, |states| {
        states
            .data_map
            .insert_if_missing(|| SurfaceCells(RefCell::new(State::default())));
        let mut st = states.data_map.get::<SurfaceCells>()?.0.borrow_mut();
        if st.ctx.as_ref() != Some(&ctx) {
            *st = State {
                ctx: Some(ctx.clone()),
                ..State::default()
            };
        }
        if st.frame == Some(frame) && st.shape == shape {
            return st.out.clone();
        }

        // The header row changes with every commit, the map only now and then, and neither when
        // only the clock moved on.
        let same_buffer = st.commit == Some(commit) && st.aux.is_some();
        let rows = 1 + h[4] as i32;
        let map_changed = match st.commit {
            None => true,
            Some(_) if same_buffer => false,
            Some(c) => states
                .data_map
                .get::<RendererSurfaceStateUserData>()
                .map(|d| {
                    d.lock()
                        .unwrap()
                        .damage_since(Some(c))
                        .iter()
                        .any(|r| r.loc.y + r.size.h > 1)
                })
                .unwrap_or(true),
        };
        let aux_ok = st
            .aux
            .as_ref()
            .is_some_and(|t| t.size().h == rows && !map_changed);
        if aux_ok && !same_buffer {
            let (row, w) = copy_rows(buffer, 1)?;
            let aux = st.aux.as_ref().unwrap();
            if aux.size().w != w {
                st.aux = None;
            } else {
                renderer
                    .update_memory(aux, &row, Rectangle::from_size((w, 1).into()))
                    .ok()?;
            }
        }
        if st.aux.is_none() || !aux_ok {
            let (all, w) = copy_rows(buffer, rows)?;
            st.aux = Some(
                renderer
                    .import_memory(&all, Fourcc::Argb8888, (w, rows).into(), false)
                    .ok()?,
            );
        }

        let mut fresh = st.commit.is_none() || st.shape != shape;
        for i in 0..if ascii { 2 } else { 1 } {
            if st.keys[i].as_ref().map(|t| t.size()) != Some(size.into()) {
                st.keys[i] = Some(renderer.create_buffer(Fourcc::Abgr8888, size.into()).ok()?);
                fresh = true;
            }
        }
        let dst = if ascii { 1 - st.cur } else { 0 };
        let dst_id = st.keys[dst].as_ref()?.tex_id();
        let aux = st.aux.as_ref()?;
        let aux_id = aux.tex_id();
        let aux_size = aux.size();
        let prev_id = if ascii {
            st.keys[st.cur].as_ref()?.tex_id()
        } else {
            aux_id
        };
        let steady = ((h[25] >> 8) & 0xff) as f32 / 100.;

        let drawn = renderer
            .with_context(|gl| unsafe {
                gl.Disable(ffi::BLEND);
                gl.Disable(ffi::SCISSOR_TEST);
                gl.BindFramebuffer(ffi::FRAMEBUFFER, prog.fbo);
                gl.FramebufferTexture2D(
                    ffi::FRAMEBUFFER,
                    ffi::COLOR_ATTACHMENT0,
                    ffi::TEXTURE_2D,
                    dst_id,
                    0,
                );
                let ok = gl.CheckFramebufferStatus(ffi::FRAMEBUFFER) == ffi::FRAMEBUFFER_COMPLETE;
                if ok {
                    gl.Viewport(0, 0, size.0, size.1);
                    gl.UseProgram(prog.program);
                    bind(gl, ffi::TEXTURE1, prev_id);
                    bind(gl, ffi::TEXTURE0, aux_id);
                    let u = &prog.u;
                    gl.Uniform1i(u[TEX], 0);
                    gl.Uniform1i(u[PREV], 1);
                    gl.Uniform2f(u[TEX_SIZE], aux_size.w as f32, aux_size.h as f32);
                    gl.Uniform2f(u[ELEM_SIZE], elem_size.w as f32, elem_size.h as f32);
                    gl.Uniform2f(u[GRID], h[3] as f32, h[4] as f32);
                    for (i, v) in g.iter().enumerate() {
                        gl.Uniform4f(u[G0 + i], v[0], v[1], v[2], v[3]);
                    }
                    gl.Uniform1f(u[FRESH], if fresh { 1. } else { 0. });
                    gl.Uniform1f(u[STEADY], steady);
                    gl.Uniform2f(u[CELLS_SIZE], size.0 as f32, size.1 as f32);
                    gl.Uniform1f(u[CELLS_BASE], base as f32);

                    let vertices: [f32; 12] =
                        [0.0, 0.0, 0.0, 1.0, 1.0, 1.0, 0.0, 0.0, 1.0, 1.0, 1.0, 0.0];
                    gl.EnableVertexAttribArray(prog.vert as u32);
                    gl.BindBuffer(ffi::ARRAY_BUFFER, 0);
                    gl.VertexAttribPointer(
                        prog.vert as u32,
                        2,
                        ffi::FLOAT,
                        ffi::FALSE,
                        0,
                        vertices.as_ptr().cast(),
                    );
                    gl.DrawArrays(ffi::TRIANGLES, 0, 6);
                    gl.DisableVertexAttribArray(prog.vert as u32);

                    gl.ActiveTexture(ffi::TEXTURE1);
                    gl.BindTexture(ffi::TEXTURE_2D, 0);
                    gl.ActiveTexture(ffi::TEXTURE0);
                    gl.BindTexture(ffi::TEXTURE_2D, 0);
                }
                gl.BindFramebuffer(ffi::FRAMEBUFFER, 0);
                ok
            })
            .ok()?;
        if !drawn {
            return None;
        }

        st.cur = dst;
        st.commit = Some(commit);
        st.frame = Some(frame);
        st.shape = shape;
        st.out = Some(Cells {
            texture: st.keys[dst].clone()?,
            on: if ascii { 1. } else { 2. },
            size: (size.0 as f32, size.1 as f32),
            base: base as f32,
        });
        st.out.clone()
    })
}

/// Binds the cached picture where the screen pass reads it (texture unit 1).
///
/// # Safety
/// A GL context with `cells` in it must be current.
pub unsafe fn bind_for_draw(gl: &ffi::Gles2, cells: Option<&Cells>) {
    if let Some(c) = cells {
        bind(gl, ffi::TEXTURE1, c.texture.tex_id());
        gl.ActiveTexture(ffi::TEXTURE0);
    }
}

/// Undoes bind_for_draw.
///
/// # Safety
/// As bind_for_draw.
pub unsafe fn unbind_after_draw(gl: &ffi::Gles2, cells: Option<&Cells>) {
    if cells.is_some() {
        gl.ActiveTexture(ffi::TEXTURE1);
        gl.BindTexture(ffi::TEXTURE_2D, 0);
        gl.ActiveTexture(ffi::TEXTURE0);
    }
}
