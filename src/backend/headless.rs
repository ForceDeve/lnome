//! Headless backend for tests.
//!
//! This can eventually grow into a more complete backend if needed, but for now it's missing some
//! crucial parts like dmabufs.
//!
//! lnome: with `LNOME_TEST_SCREEN=1920x1080` in the environment, niri runs on a made-up screen: it
//! draws on the graphics card as for a real one, 60 times a second at most, but nobody sees it.
//! That's what gnome-shell's `--headless --virtual-monitor` does, so the two can be compared.

use std::mem;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use anyhow::Context as _;
use calloop::timer::{TimeoutAction, Timer};
use niri_config::OutputName;
use smithay::backend::allocator::dmabuf::Dmabuf;
use smithay::backend::allocator::Fourcc;
use smithay::backend::egl::native::EGLSurfacelessDisplay;
use smithay::backend::egl::{EGLContext, EGLDevice, EGLDisplay};
use smithay::backend::renderer::damage::OutputDamageTracker;
use smithay::backend::renderer::element::RenderElementStates;
use smithay::backend::renderer::gles::{GlesRenderer, GlesTexture};
use smithay::backend::renderer::{Bind, ImportDma, ImportEgl, Offscreen};
use smithay::desktop::utils::OutputPresentationFeedback;
use smithay::output::{Mode, Output, PhysicalProperties, Subpixel};
use smithay::reexports::wayland_protocols::wp::presentation_time::server::wp_presentation_feedback;
use smithay::utils::Size;
use smithay::wayland::dmabuf::DmabufFeedbackBuilder;
use smithay::wayland::presentation::Refresh;

use super::{IpcOutputMap, OutputId, RenderResult};
use crate::frame_clock::FrameClock;
use crate::niri::{Niri, RedrawState};
use crate::render_helpers::{resources, shaders, RenderCtx, RenderTarget};
use crate::utils::{get_monotonic_time, logical_output};

pub struct Headless {
    renderer: Option<GlesRenderer>,
    ipc_outputs: Arc<Mutex<IpcOutputMap>>,
    screen: Option<Screen>,
}

/// How often the made-up screen refreshes.
const INTERVAL: Duration = Duration::from_micros(16_667);

/// The made-up screen: two pictures, drawn in turns.
struct Screen {
    pictures: [GlesTexture; 2],
    damage: OutputDamageTracker,
    frames: usize,
}

/// The size in `LNOME_TEST_SCREEN`.
pub fn test_screen() -> Option<(u16, u16)> {
    let size = std::env::var("LNOME_TEST_SCREEN").ok()?;
    let (w, h) = size.split_once('x')?;
    Some((w.parse().ok()?, h.parse().ok()?))
}

impl Headless {
    pub fn new() -> Self {
        Self {
            renderer: None,
            ipc_outputs: Default::default(),
            screen: None,
        }
    }

    pub fn init(&mut self, _niri: &mut Niri) {}

    /// Adds the screen nobody sees.
    pub fn add_screen(&mut self, niri: &mut Niri, size: (u16, u16)) -> anyhow::Result<()> {
        // A real graphics card, so that apps can use it too.
        let (device, node) = EGLDevice::enumerate()
            .context("error listing graphics cards")?
            .find_map(|d| Some((d.try_get_render_node().ok()??, d)).map(|(n, d)| (d, n)))
            .context("no graphics card")?;
        let mut renderer = unsafe {
            let display = EGLDisplay::new(device).context("error creating EGL display")?;
            let context = EGLContext::new(&display).context("error creating EGL context")?;
            GlesRenderer::new(context).context("error creating renderer")?
        };
        let _ = renderer.bind_wl_display(&niri.display_handle);
        resources::init(&mut renderer);
        shaders::init(&mut renderer);
        // As the tty backend does: the config's own animation shaders.
        {
            let config = niri.config.borrow();
            let a = &config.animations;
            if let Some(src) = a.window_resize.custom_shader.as_deref() {
                shaders::set_custom_resize_program(&mut renderer, Some(src));
            }
            if let Some(src) = a.window_close.custom_shader.as_deref() {
                shaders::set_custom_close_program(&mut renderer, Some(src));
            }
            if let Some(src) = a.window_open.custom_shader.as_deref() {
                shaders::set_custom_open_program(&mut renderer, Some(src));
            }
            if let Some(src) = a.window_minimize.custom_shader.as_deref() {
                shaders::set_custom_minimize_program(&mut renderer, Some(src));
            }
        }

        let feedback = DmabufFeedbackBuilder::new(node.dev_id(), renderer.dmabuf_formats())
            .build()
            .context("error building dmabuf feedback")?;
        niri.dmabuf_state
            .create_global_with_default_feedback::<crate::niri::State>(
                &niri.display_handle,
                &feedback,
            );

        let buffer = Size::from((i32::from(size.0), i32::from(size.1)));
        let mut picture = || renderer.create_buffer(Fourcc::Abgr8888, buffer);
        let pictures = [picture()?, picture()?];
        self.renderer = Some(renderer);
        niri.update_shaders();

        self.add_output(niri, 1, size);
        let output = niri.global_space.outputs().next().unwrap().clone();
        let state = niri.output_state.get_mut(&output).unwrap();
        state.frame_clock = FrameClock::new(Some(INTERVAL), false);
        self.screen = Some(Screen {
            pictures,
            damage: OutputDamageTracker::from_output(&output),
            frames: 0,
        });
        info!("drawing on a made-up screen of {size:?} with {node:?}");
        niri.queue_redraw(&output);
        Ok(())
    }

    fn render_screen(&mut self, niri: &mut Niri, output: &Output) -> RenderResult {
        let (Some(screen), Some(renderer)) = (&mut self.screen, &mut self.renderer) else {
            return RenderResult::Skipped;
        };
        let ctx = RenderCtx {
            renderer,
            target: RenderTarget::Output,
            xray: None,
        };
        let elements = niri.render_to_vec(ctx, output, true);

        let picture = &mut screen.pictures[screen.frames % 2];
        let age = if screen.frames < 2 { 0 } else { 2 };
        let drawn = renderer
            .bind(picture)
            .map_err(|err| warn!("error binding the picture: {err:?}"))
            .ok()
            .and_then(|mut target| {
                screen
                    .damage
                    .render_output(renderer, &mut target, age, &elements, [0.; 4])
                    .map(|res| (res.damage.is_some(), res.states))
                    .map_err(|err| warn!("error drawing: {err:?}"))
                    .ok()
            });
        let Some((changed, states)) = drawn else {
            return RenderResult::Skipped;
        };
        niri.update_primary_scanout_output(output, &states);

        let feedback = changed.then(|| {
            screen.frames += 1;
            niri.take_presentation_feedbacks(output, &states)
        });
        wait_for_vblank(niri, output.clone(), feedback);
        if changed {
            RenderResult::Submitted
        } else {
            RenderResult::NoDamage
        }
    }

    pub fn add_renderer(&mut self) -> anyhow::Result<()> {
        if self.renderer.is_some() {
            error!("add_renderer: renderer must not already exist");
            return Ok(());
        }

        let mut renderer = unsafe {
            let display =
                EGLDisplay::new(EGLSurfacelessDisplay).context("error creating EGL display")?;
            let context = EGLContext::new(&display).context("error creating EGL context")?;
            GlesRenderer::new(context).context("error creating renderer")?
        };

        resources::init(&mut renderer);
        shaders::init(&mut renderer);

        self.renderer = Some(renderer);
        Ok(())
    }

    pub fn add_output(&mut self, niri: &mut Niri, n: u8, size: (u16, u16)) {
        let connector = format!("headless-{n}");
        let make = "niri".to_string();
        let model = "headless".to_string();
        let serial = n.to_string();

        let output = Output::new(
            connector.clone(),
            PhysicalProperties {
                size: (0, 0).into(),
                subpixel: Subpixel::Unknown,
                make: make.clone(),
                model: model.clone(),
                serial_number: serial.clone(),
            },
        );

        let mode = Mode {
            size: Size::from((i32::from(size.0), i32::from(size.1))),
            refresh: 60_000,
        };
        output.change_current_state(Some(mode), None, None, None);
        output.set_preferred(mode);

        output.user_data().insert_if_missing(|| OutputName {
            connector,
            make: Some(make),
            model: Some(model),
            serial: Some(serial),
        });

        let physical_properties = output.physical_properties();
        self.ipc_outputs.lock().unwrap().insert(
            OutputId::next(),
            niri_ipc::Output {
                name: output.name(),
                make: physical_properties.make,
                model: physical_properties.model,
                serial: None,
                physical_size: None,
                modes: vec![niri_ipc::Mode {
                    width: size.0,
                    height: size.1,
                    refresh_rate: 60_000,
                    is_preferred: true,
                }],
                current_mode: Some(0),
                is_custom_mode: true,
                vrr_supported: false,
                vrr_enabled: false,
                logical: Some(logical_output(&output)),
                mirror_of: None,
            },
        );

        niri.add_output(output, None, false);
    }

    pub fn seat_name(&self) -> String {
        "headless".to_owned()
    }

    pub fn with_primary_renderer<T>(
        &mut self,
        f: impl FnOnce(&mut GlesRenderer) -> T,
    ) -> Option<T> {
        self.renderer.as_mut().map(f)
    }

    pub fn render(&mut self, niri: &mut Niri, output: &Output) -> RenderResult {
        if self.screen.is_some() {
            return self.render_screen(niri, output);
        }

        let states = RenderElementStates::default();
        let mut presentation_feedbacks = niri.take_presentation_feedbacks(output, &states);
        presentation_feedbacks.presented::<_, smithay::utils::Monotonic>(
            get_monotonic_time(),
            Refresh::Unknown,
            0,
            wp_presentation_feedback::Kind::empty(),
        );

        let output_state = niri.output_state.get_mut(output).unwrap();
        match mem::replace(&mut output_state.redraw_state, RedrawState::Idle) {
            RedrawState::Idle => unreachable!(),
            RedrawState::Queued => (),
            RedrawState::WaitingForVBlank { .. } => unreachable!(),
            RedrawState::WaitingForEstimatedVBlank(_) => unreachable!(),
            RedrawState::WaitingForEstimatedVBlankAndQueued(_) => unreachable!(),
        }

        output_state.frame_callback_sequence = output_state.frame_callback_sequence.wrapping_add(1);

        // FIXME: request redraw on unfinished animations remain

        RenderResult::Submitted
    }

    pub fn import_dmabuf(&mut self, dmabuf: &Dmabuf) -> bool {
        let renderer = self.renderer.as_mut().unwrap();
        renderer.import_dmabuf(dmabuf, None).is_ok()
    }

    pub fn ipc_outputs(&self) -> Arc<Mutex<IpcOutputMap>> {
        self.ipc_outputs.clone()
    }
}

/// The made-up screen shows a picture at its next refresh, like a real one (`Tty::on_vblank` and
/// `Tty::on_estimated_vblank_timer`).
fn wait_for_vblank(
    niri: &mut Niri,
    output: Output,
    mut feedback: Option<OutputPresentationFeedback>,
) {
    let state = niri.output_state.get_mut(&output).unwrap();
    if let RedrawState::WaitingForEstimatedVBlank(token)
    | RedrawState::WaitingForEstimatedVBlankAndQueued(token) = mem::take(&mut state.redraw_state)
    {
        niri.event_loop.remove(token);
    }

    let state = niri.output_state.get_mut(&output).unwrap();
    let mut wait = state
        .frame_clock
        .next_presentation_time()
        .saturating_sub(get_monotonic_time());
    if wait.is_zero() {
        wait = INTERVAL;
    }
    if feedback.is_some() {
        state.frame_callback_sequence = state.frame_callback_sequence.wrapping_add(1);
        state.redraw_state = RedrawState::WaitingForVBlank {
            redraw_needed: false,
        };
    }
    let submitted = feedback.is_some();
    // On a fixed beat: a timer is always a bit late, and that must not add up.
    let shown_at = get_monotonic_time() + wait;

    let for_timer = output.clone();
    let timer = niri
        .event_loop
        .insert_source(Timer::from_duration(wait), move |_, _, data| {
            let niri = &mut data.niri;
            let Some(state) = niri.output_state.get_mut(&for_timer) else {
                return TimeoutAction::Drop;
            };
            let queued = match mem::replace(&mut state.redraw_state, RedrawState::Idle) {
                RedrawState::WaitingForVBlank { redraw_needed } => redraw_needed,
                RedrawState::WaitingForEstimatedVBlankAndQueued(_) => true,
                _ => false,
            };
            if let Some(feedback) = &mut feedback {
                feedback.presented::<_, smithay::utils::Monotonic>(
                    shown_at,
                    Refresh::Fixed(INTERVAL),
                    0,
                    wp_presentation_feedback::Kind::Vsync,
                );
                state.frame_clock.presented(shown_at);
            } else {
                state.frame_callback_sequence = state.frame_callback_sequence.wrapping_add(1);
            }
            let animating = state.unfinished_animations_remain;
            if !animating {
                niri.quiet_event();
            }
            if queued || animating {
                niri.queue_redraw(&for_timer);
            } else {
                niri.send_frame_callbacks(&for_timer);
            }
            TimeoutAction::Drop
        })
        .unwrap();
    if !submitted {
        let state = niri.output_state.get_mut(&output).unwrap();
        state.redraw_state = RedrawState::WaitingForEstimatedVBlank(timer);
    }
}

impl Default for Headless {
    fn default() -> Self {
        Self::new()
    }
}
