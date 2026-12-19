//! Screen sharing draws only what changed since each of its buffers was last used
//! (`OutputDamageTracker::render_output_region`). This checks that the result is the same picture
//! as drawing everything, with several buffers that take turns irregularly.

use smithay::backend::allocator::Fourcc;
use smithay::backend::renderer::damage::OutputDamageTracker;
use smithay::backend::renderer::element::Kind;
use smithay::backend::renderer::gles::GlesRenderer;
use smithay::backend::renderer::{Bind as _, Color32F, ExportMem as _};
use smithay::utils::{Logical, Physical, Point, Rectangle, Scale, Size, Transform};

use super::*;
use crate::layout::focus_ring::{FocusRing, FocusRingRenderElement};
use crate::layout::shadow::Shadow;
use crate::niri_render_elements;
use crate::render_helpers::shadow::ShadowRenderElement;
use crate::render_helpers::solid_color::{SolidColorBuffer, SolidColorRenderElement};
use crate::render_helpers::{copy_framebuffer, create_texture};

niri_render_elements! {
    TestElement => {
        Solid = SolidColorRenderElement,
        Ring = FocusRingRenderElement,
        Shadow = ShadowRenderElement,
    }
}

struct Win {
    at: Point<f64, Logical>,
    size: Size<f64, Logical>,
    buffer: SolidColorBuffer,
    ring: FocusRing,
    shadow: Shadow,
    active: bool,
}

/// A fixed sequence, so that a failure can be repeated.
struct Rng(u32);

impl Rng {
    fn below(&mut self, n: u32) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 17;
        self.0 ^= self.0 << 5;
        self.0 % n
    }
}

const W: i32 = 400;
const H: i32 = 300;

fn elements(renderer: &mut GlesRenderer, windows: &mut [Win], scale: f64) -> Vec<TestElement> {
    let mut rv = Vec::new();
    let view = Rectangle::from_size(Size::from((400., 300.)));
    for win in windows {
        let radius = niri_config::CornerRadius::from(10.);
        win.buffer.resize(win.size);
        let kind = Kind::Unspecified;
        let elem = SolidColorRenderElement::from_buffer(&win.buffer, win.at, 0.9, kind);
        rv.push(elem.into());
        win.ring
            .update_render_elements(win.size, win.active, true, false, view, radius, scale, 1.);
        win.ring
            .render(renderer, win.at, &mut |elem| rv.push(elem.into()));
        win.shadow
            .update_render_elements(win.size, win.active, radius, scale, 1.);
        win.shadow
            .render(renderer, win.at, &mut |elem| rv.push(elem.into()));
    }
    rv
}

#[test]
fn partial_frames_are_whole_pictures() {
    let mut f = Fixture::new();
    f.niri_state().backend.headless().add_renderer().unwrap();

    f.niri_state().backend.with_primary_renderer(|renderer| {
        let mut rng = Rng(20261219);
        let size = Size::<i32, Physical>::from((W, H));
        let scale = 1.5;
        let mut windows: Vec<Win> = (0..3u32)
            .map(|i| Win {
                at: Point::from((20. + 60. * f64::from(i), 20. + 40. * f64::from(i))),
                size: Size::from((90., 70.)),
                buffer: SolidColorBuffer::new((90., 70.), [0.3, 0.2 * i as f32, 0.5, 1.]),
                ring: FocusRing::new(niri_config::FocusRing {
                    off: false,
                    width: 3.,
                    ..Default::default()
                }),
                shadow: Shadow::new(niri_config::Shadow {
                    on: true,
                    ..Default::default()
                }),
                active: i == 0,
            })
            .collect();

        let mut tracker = OutputDamageTracker::new(size, scale, Transform::Normal);
        let mut buffers: Vec<_> = (0..3)
            .map(|_| create_texture(renderer, size, Fourcc::Abgr8888).unwrap())
            .collect();
        let mut lacks: Vec<Option<Vec<Rectangle<i32, Physical>>>> = vec![None; 3];
        let mut partial = 0;

        for step in 0..60 {
            let win = rng.below(3) as usize;
            match rng.below(5) {
                0 => windows[win].at.x += f64::from(rng.below(41)) - 20.,
                1 => windows[win].size.h = 40. + f64::from(rng.below(80)),
                2 => windows[win].active = !windows[win].active,
                3 => windows.rotate_left(1),
                _ => {
                    let blue = rng.below(100) as f32 / 100.;
                    windows[win].buffer.set_color([0.4, 0.3, blue, 1.]);
                }
            }

            let elems = elements(renderer, &mut windows, scale);
            let (damage, states) = tracker.damage_output(1, &elems).unwrap();
            for rects in lacks.iter_mut().flatten() {
                rects.extend(damage.iter().copied().flatten());
            }
            // No buffer was free.
            if rng.below(4) == 0 {
                continue;
            }

            let i = rng.below(3) as usize;
            let region = lacks[i].replace(Vec::new());
            let mut target = renderer.bind(&mut buffers[i]).unwrap();
            match region {
                Some(region) => {
                    partial += 1;
                    tracker.render_output_region(
                        renderer,
                        &mut target,
                        &region,
                        &elems,
                        Color32F::TRANSPARENT,
                        states,
                    )
                }
                None => tracker.render_output_with_states(
                    renderer,
                    &mut target,
                    0,
                    &elems,
                    Color32F::TRANSPARENT,
                    states,
                ),
            }
            .unwrap();
            let mapping = copy_framebuffer(renderer, &target, Fourcc::Abgr8888).unwrap();
            drop(target);
            let got = renderer.map_texture(&mapping).unwrap().to_vec();

            let mut whole = create_texture(renderer, size, Fourcc::Abgr8888).unwrap();
            let mut target = renderer.bind(&mut whole).unwrap();
            OutputDamageTracker::new(size, Scale::from(scale), Transform::Normal)
                .render_output(renderer, &mut target, 0, &elems, Color32F::TRANSPARENT)
                .unwrap();
            let mapping = copy_framebuffer(renderer, &target, Fourcc::Abgr8888).unwrap();
            drop(target);
            let want = renderer.map_texture(&mapping).unwrap();

            let off = got.iter().zip(want).filter(|(a, b)| a.abs_diff(**b) > 1);
            assert_eq!(off.count(), 0, "step {step}, buffer {i}");
            assert!(want.iter().any(|v| *v != 0));
        }
        assert!(partial > 20);
    });
}
