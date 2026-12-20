use std::cell::{OnceCell, RefCell};

use glam::Mat3;
use smithay::backend::renderer::gles::{
    GlesError, GlesFrame, GlesRenderer, GlesTexProgram, Uniform, UniformName, UniformType,
    UniformValue,
};

use super::renderer::NiriRenderer;
use super::shader_element::ShaderProgram;
use crate::render_helpers::blur::BlurProgram;

pub struct Shaders {
    pub border: Option<ShaderProgram>,
    pub shadow: Option<ShaderProgram>,
    pub clipped_surface: Option<GlesTexProgram>,
    /// Compiled when first drawn with (`scaled_surface`, `cells_surface`): the first holds every
    /// generated scene and takes the driver about a second, and most desktops never need it.
    scaled_surface: OnceCell<Option<GlesTexProgram>>,
    cells_surface: OnceCell<Option<GlesTexProgram>>,
    /// lnome: scaled_surface with a packaged scene in it, per scene version (scene_pack.rs).
    scene_surface: RefCell<std::collections::HashMap<String, Option<GlesTexProgram>>>,
    pub postprocess_and_clip: Option<GlesTexProgram>,
    pub resize: Option<ShaderProgram>,
    pub gradient_fade: Option<GlesTexProgram>,
    pub blur: Option<BlurProgram>,
    pub custom_resize: RefCell<Option<ShaderProgram>>,
    pub custom_close: RefCell<Option<ShaderProgram>>,
    pub custom_open: RefCell<Option<ShaderProgram>>,
    pub custom_minimize: RefCell<Option<ShaderProgram>>,
}

#[derive(Debug, Clone, Copy)]
pub enum ProgramType {
    Border,
    Shadow,
    Resize,
    Close,
    Open,
    Minimize,
}

impl Shaders {
    fn compile(renderer: &mut GlesRenderer) -> Self {
        let _span = tracy_client::span!("Shaders::compile");

        let border = ShaderProgram::compile(
            renderer,
            concat!(
                include_str!("border.frag"),
                include_str!("rounding_alpha.frag")
            ),
            &[
                UniformName::new("colorspace", UniformType::_1f),
                UniformName::new("hue_interpolation", UniformType::_1f),
                UniformName::new("color_from", UniformType::_4f),
                UniformName::new("color_to", UniformType::_4f),
                UniformName::new("grad_offset", UniformType::_2f),
                UniformName::new("grad_width", UniformType::_1f),
                UniformName::new("grad_vec", UniformType::_2f),
                UniformName::new("input_to_geo", UniformType::Matrix3x3),
                UniformName::new("geo_size", UniformType::_2f),
                UniformName::new("outer_radius", UniformType::_4f),
                UniformName::new("border_width", UniformType::_1f),
            ],
            &[],
        )
        .map_err(|err| {
            warn!("error compiling border shader: {err:?}");
        })
        .ok();

        let shadow = ShaderProgram::compile(
            renderer,
            concat!(
                include_str!("shadow.frag"),
                include_str!("rounding_alpha.frag")
            ),
            &[
                UniformName::new("shadow_color", UniformType::_4f),
                UniformName::new("sigma", UniformType::_1f),
                UniformName::new("input_to_geo", UniformType::Matrix3x3),
                UniformName::new("geo_size", UniformType::_2f),
                UniformName::new("corner_radius", UniformType::_4f),
                UniformName::new("window_input_to_geo", UniformType::Matrix3x3),
                UniformName::new("window_geo_size", UniformType::_2f),
                UniformName::new("window_corner_radius", UniformType::_4f),
            ],
            &[],
        )
        .map_err(|err| {
            warn!("error compiling shadow shader: {err:?}");
        })
        .ok();

        let clipped_surface = renderer
            .compile_custom_texture_shader(
                concat!(
                    include_str!("clipped_surface.frag"),
                    include_str!("rounding_alpha.frag"),
                    "\nvec4 postprocess(vec4 color) { return color; }",
                ),
                &[
                    UniformName::new("niri_scale", UniformType::_1f),
                    UniformName::new("geo_size", UniformType::_2f),
                    UniformName::new("corner_radius", UniformType::_4f),
                    UniformName::new("input_to_geo", UniformType::Matrix3x3),
                ],
            )
            .map_err(|err| {
                warn!("error compiling clipped surface shader: {err:?}");
            })
            .ok();

        let postprocess_and_clip = renderer
            .compile_custom_texture_shader(
                concat!(
                    include_str!("clipped_surface.frag"),
                    include_str!("rounding_alpha.frag"),
                    include_str!("postprocess.frag"),
                ),
                &[
                    UniformName::new("niri_scale", UniformType::_1f),
                    UniformName::new("geo_size", UniformType::_2f),
                    UniformName::new("corner_radius", UniformType::_4f),
                    UniformName::new("input_to_geo", UniformType::Matrix3x3),
                    UniformName::new("noise", UniformType::_1f),
                    UniformName::new("saturation", UniformType::_1f),
                    UniformName::new("bg_color", UniformType::_4f),
                ],
            )
            .map_err(|err| {
                warn!("error compiling postprocess_and_clip shader: {err:?}");
            })
            .ok();

        let resize = compile_resize_program(renderer, include_str!("resize.frag"))
            .map_err(|err| {
                warn!("error compiling resize shader: {err:?}");
            })
            .ok();

        let gradient_fade = renderer
            .compile_custom_texture_shader(
                include_str!("gradient_fade.frag"),
                &[UniformName::new("cutoff", UniformType::_2f)],
            )
            .map_err(|err| {
                warn!("error compiling gradient fade shader: {err:?}");
            })
            .ok();

        let blur = BlurProgram::compile(renderer)
            .map_err(|err| {
                warn!("error compiling blur shaders: {err:?}");
            })
            .ok();

        Self {
            border,
            shadow,
            clipped_surface,
            scaled_surface: OnceCell::new(),
            cells_surface: OnceCell::new(),
            scene_surface: RefCell::new(std::collections::HashMap::new()),
            postprocess_and_clip,
            resize,
            gradient_fade,
            blur,
            custom_resize: RefCell::new(None),
            custom_close: RefCell::new(None),
            custom_open: RefCell::new(None),
            custom_minimize: RefCell::new(None),
        }
    }

    pub fn get_from_frame<'a>(frame: &'a mut GlesFrame<'_, '_>) -> &'a Self {
        let data = frame.egl_context().user_data();
        data.get()
            .expect("shaders::init() must be called when creating the renderer")
    }

    pub fn get(renderer: &mut impl NiriRenderer) -> &Self {
        let renderer = renderer.as_gles_renderer();
        let data = renderer.egl_context().user_data();
        data.get()
            .expect("shaders::init() must be called when creating the renderer")
    }

    pub fn replace_custom_resize_program(
        &self,
        program: Option<ShaderProgram>,
    ) -> Option<ShaderProgram> {
        self.custom_resize.replace(program)
    }

    pub fn replace_custom_close_program(
        &self,
        program: Option<ShaderProgram>,
    ) -> Option<ShaderProgram> {
        self.custom_close.replace(program)
    }

    pub fn replace_custom_open_program(
        &self,
        program: Option<ShaderProgram>,
    ) -> Option<ShaderProgram> {
        self.custom_open.replace(program)
    }

    pub fn program(&self, program: ProgramType) -> Option<ShaderProgram> {
        match program {
            ProgramType::Border => self.border.clone(),
            ProgramType::Shadow => self.shadow.clone(),
            ProgramType::Resize => self
                .custom_resize
                .borrow()
                .clone()
                .or_else(|| self.resize.clone()),
            ProgramType::Close => self.custom_close.borrow().clone(),
            ProgramType::Open => self.custom_open.borrow().clone(),
            ProgramType::Minimize => self.custom_minimize.borrow().clone(),
        }
    }
}

/// A texture program that's compiled when it's first asked for.
fn on_demand(
    renderer: &mut GlesRenderer,
    slot: fn(&Shaders) -> &OnceCell<Option<GlesTexProgram>>,
    name: &str,
    src: &str,
    uniforms: &[UniformName<'_>],
) -> Option<GlesTexProgram> {
    if let Some(program) = slot(Shaders::get(renderer)).get() {
        return program.clone();
    }
    let program = renderer
        .compile_custom_texture_shader(src, uniforms)
        .map_err(|err| warn!("error compiling {name} shader: {err:?}"))
        .ok();
    slot(Shaders::get(renderer)).get_or_init(|| program).clone()
}

/// Draws a lnome_wallpaper_v1 surface of any kind.
pub fn scaled_surface(renderer: &mut GlesRenderer) -> Option<GlesTexProgram> {
    on_demand(
        renderer,
        |s| &s.scaled_surface,
        "scaled surface",
        include_str!("scaled_surface.frag"),
        &scaled_uniforms(),
    )
}

/// scaled_surface with a packaged scene in it.
pub fn scene_surface(
    renderer: &mut GlesRenderer,
    scene: &crate::render_helpers::scene_pack::Scene,
) -> Option<GlesTexProgram> {
    if let Some(p) = Shaders::get(renderer)
        .scene_surface
        .borrow()
        .get(&scene.key)
    {
        return p.clone();
    }
    let program =
        crate::render_helpers::scene_pack::insert(include_str!("scaled_surface.frag"), scene)
            .and_then(|src| {
                renderer
                    .compile_custom_texture_shader(src, &scaled_uniforms())
                    .map_err(|err| {
                        warn!("error compiling the wallpaper scene {}: {err:?}", scene.key)
                    })
                    .ok()
            });
    let shaders = Shaders::get(renderer);
    let mut all = shaders.scene_surface.borrow_mut();
    all.retain(|_, p| p.is_some()); // a scene that failed may have been fixed since
    all.insert(scene.key.clone(), program.clone());
    program
}

fn scaled_uniforms() -> Vec<UniformName<'static>> {
    vec![
        UniformName::new("mode", UniformType::_1f),
        UniformName::new("tex_size", UniformType::_2f),
        UniformName::new("elem_size", UniformType::_2f),
        UniformName::new("input_to_geo", UniformType::Matrix3x3),
        UniformName::new("grid", UniformType::_2f),
        UniformName::new("cell", UniformType::_2f),
        UniformName::new("origin", UniformType::_2f),
        UniformName::new("tinted", UniformType::_1f),
        UniformName::new("mono", UniformType::_3f),
        UniformName::new("nglyph", UniformType::_1f),
        UniformName::new("g0", UniformType::_4f),
        UniformName::new("g1", UniformType::_4f),
        UniformName::new("g2", UniformType::_4f),
        UniformName::new("g3", UniformType::_4f),
        UniformName::new("g4", UniformType::_4f),
        UniformName::new("g5", UniformType::_4f),
        UniformName::new("g6", UniformType::_4f),
        UniformName::new("cells", UniformType::_1i),
        UniformName::new("cells_on", UniformType::_1f),
        UniformName::new("cells_size", UniformType::_2f),
        UniformName::new("cells_base", UniformType::_1f),
    ]
}

/// Draws a generated ASCII wallpaper whose characters gen_cells.rs has worked out.
pub fn cells_surface(renderer: &mut GlesRenderer) -> Option<GlesTexProgram> {
    on_demand(
        renderer,
        |s| &s.cells_surface,
        "cells surface",
        include_str!("cells_surface.frag"),
        &[
            UniformName::new("tex_size", UniformType::_2f),
            UniformName::new("elem_size", UniformType::_2f),
            UniformName::new("input_to_geo", UniformType::Matrix3x3),
            UniformName::new("cell", UniformType::_2f),
            UniformName::new("origin", UniformType::_2f),
            UniformName::new("font_at", UniformType::_1f),
            UniformName::new("cells", UniformType::_1i),
            UniformName::new("cells_size", UniformType::_2f),
            UniformName::new("tinted", UniformType::_1f),
            UniformName::new("mono", UniformType::_4f),
            UniformName::new("mono_bg", UniformType::_1f),
        ],
    )
}

pub fn init(renderer: &mut GlesRenderer) {
    let shaders = Shaders::compile(renderer);
    let data = renderer.egl_context().user_data();
    if !data.insert_if_missing(|| shaders) {
        error!("shaders were already compiled");
    }
}

fn compile_resize_program(
    renderer: &mut GlesRenderer,
    src: &str,
) -> Result<ShaderProgram, GlesError> {
    let mut program = include_str!("resize_prelude.frag").to_string();
    program.push_str(src);
    program.push_str(include_str!("resize_epilogue.frag"));
    program.push_str(include_str!("rounding_alpha.frag"));

    ShaderProgram::compile(
        renderer,
        &program,
        &[
            UniformName::new("niri_input_to_curr_geo", UniformType::Matrix3x3),
            UniformName::new("niri_curr_geo_to_prev_geo", UniformType::Matrix3x3),
            UniformName::new("niri_curr_geo_to_next_geo", UniformType::Matrix3x3),
            UniformName::new("niri_curr_geo_size", UniformType::_2f),
            UniformName::new("niri_geo_to_tex_prev", UniformType::Matrix3x3),
            UniformName::new("niri_geo_to_tex_next", UniformType::Matrix3x3),
            UniformName::new("niri_progress", UniformType::_1f),
            UniformName::new("niri_clamped_progress", UniformType::_1f),
            UniformName::new("niri_corner_radius", UniformType::_4f),
            UniformName::new("niri_clip_to_geometry", UniformType::_1f),
        ],
        &["niri_tex_prev", "niri_tex_next"],
    )
}

pub fn set_custom_resize_program(renderer: &mut GlesRenderer, src: Option<&str>) {
    let program = if let Some(src) = src {
        match compile_resize_program(renderer, src) {
            Ok(program) => Some(program),
            Err(err) => {
                warn!("error compiling custom resize shader: {err:?}");
                return;
            }
        }
    } else {
        None
    };

    if let Some(prev) = Shaders::get(renderer).replace_custom_resize_program(program) {
        if let Err(err) = prev.destroy(renderer) {
            warn!("error destroying previous custom resize shader: {err:?}");
        }
    }
}

fn compile_close_program(
    renderer: &mut GlesRenderer,
    src: &str,
) -> Result<ShaderProgram, GlesError> {
    let mut program = include_str!("close_prelude.frag").to_string();
    program.push_str(src);
    program.push_str(include_str!("close_epilogue.frag"));

    ShaderProgram::compile(
        renderer,
        &program,
        &[
            UniformName::new("niri_input_to_geo", UniformType::Matrix3x3),
            UniformName::new("niri_geo_size", UniformType::_2f),
            UniformName::new("niri_geo_to_tex", UniformType::Matrix3x3),
            UniformName::new("niri_progress", UniformType::_1f),
            UniformName::new("niri_clamped_progress", UniformType::_1f),
            UniformName::new("niri_random_seed", UniformType::_1f),
        ],
        &["niri_tex"],
    )
}

pub fn set_custom_close_program(renderer: &mut GlesRenderer, src: Option<&str>) {
    let program = if let Some(src) = src {
        match compile_close_program(renderer, src) {
            Ok(program) => Some(program),
            Err(err) => {
                warn!("error compiling custom close shader: {err:?}");
                return;
            }
        }
    } else {
        None
    };

    if let Some(prev) = Shaders::get(renderer).replace_custom_close_program(program) {
        if let Err(err) = prev.destroy(renderer) {
            warn!("error destroying previous custom close shader: {err:?}");
        }
    }
}

fn compile_open_program(
    renderer: &mut GlesRenderer,
    src: &str,
) -> Result<ShaderProgram, GlesError> {
    let mut program = include_str!("open_prelude.frag").to_string();
    program.push_str(src);
    program.push_str(include_str!("open_epilogue.frag"));

    ShaderProgram::compile(
        renderer,
        &program,
        &[
            UniformName::new("niri_input_to_geo", UniformType::Matrix3x3),
            UniformName::new("niri_geo_size", UniformType::_2f),
            UniformName::new("niri_geo_to_tex", UniformType::Matrix3x3),
            UniformName::new("niri_progress", UniformType::_1f),
            UniformName::new("niri_clamped_progress", UniformType::_1f),
            UniformName::new("niri_random_seed", UniformType::_1f),
        ],
        &["niri_tex"],
    )
}

pub fn set_custom_open_program(renderer: &mut GlesRenderer, src: Option<&str>) {
    let program = if let Some(src) = src {
        match compile_open_program(renderer, src) {
            Ok(program) => Some(program),
            Err(err) => {
                warn!("error compiling custom open shader: {err:?}");
                return;
            }
        }
    } else {
        None
    };

    if let Some(prev) = Shaders::get(renderer).replace_custom_open_program(program) {
        if let Err(err) = prev.destroy(renderer) {
            warn!("error destroying previous custom open shader: {err:?}");
        }
    }
}

/// Minimizing, and (with the progress going back down) restoring: `minimize_color`, like
/// `close_color`, plus where the icon is (`niri_target`: x, y, width, height, 0..1 = the window).
fn compile_minimize_program(
    renderer: &mut GlesRenderer,
    src: &str,
) -> Result<ShaderProgram, GlesError> {
    let mut program = include_str!("close_prelude.frag").to_string();
    program.push_str("\nuniform vec4 niri_target;\n");
    program.push_str(src);
    program.push_str(&include_str!("close_epilogue.frag").replace("close_color", "minimize_color"));

    ShaderProgram::compile(
        renderer,
        &program,
        &[
            UniformName::new("niri_input_to_geo", UniformType::Matrix3x3),
            UniformName::new("niri_geo_size", UniformType::_2f),
            UniformName::new("niri_geo_to_tex", UniformType::Matrix3x3),
            UniformName::new("niri_progress", UniformType::_1f),
            UniformName::new("niri_clamped_progress", UniformType::_1f),
            UniformName::new("niri_random_seed", UniformType::_1f),
            UniformName::new("niri_target", UniformType::_4f),
        ],
        &["niri_tex"],
    )
}

pub fn set_custom_minimize_program(renderer: &mut GlesRenderer, src: Option<&str>) {
    let program = match src.map(|src| compile_minimize_program(renderer, src)) {
        Some(Ok(program)) => Some(program),
        Some(Err(err)) => {
            warn!("error compiling custom minimize shader: {err:?}");
            return;
        }
        None => None,
    };

    let prev = Shaders::get(renderer).custom_minimize.replace(program);
    if let Some(prev) = prev {
        if let Err(err) = prev.destroy(renderer) {
            warn!("error destroying previous custom minimize shader: {err:?}");
        }
    }
}

pub fn mat3_uniform(name: &str, mat: Mat3) -> Uniform<'_> {
    Uniform::new(
        name,
        UniformValue::Matrix3x3 {
            matrices: vec![mat.to_cols_array()],
            transpose: false,
        },
    )
}
