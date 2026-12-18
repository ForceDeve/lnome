//! lnome: outputs that show another one's picture.

use niri_config::{Config, Output};
use smithay::backend::allocator::Fourcc;
use smithay::utils::{Physical, Size, Transform};

use super::*;
use crate::render_helpers::render_to_vec;

const RED: [u8; 3] = [255, 0, 0];
const BLACK: [u8; 3] = [0, 0, 0];

/// Output 2 mirrors output 1, whose background is red.
fn set_up() -> Fixture {
    let mut config = Config::default();
    config.layout.background_color = niri_config::Color::from_rgba8_unpremul(255, 0, 0, 255);
    // It would cover everything.
    config.hotkey_overlay.skip_at_startup = true;
    config.outputs.0.push(Output {
        name: String::from("headless-1"),
        ..Default::default()
    });
    config.outputs.0.push(Output {
        name: String::from("headless-2"),
        mirror: Some(String::from("headless-1")),
        ..Default::default()
    });

    let mut f = Fixture::with_config(config);
    f.niri_state().backend.headless().add_renderer().unwrap();
    f
}

fn output(f: &mut Fixture, name: &str) -> smithay::output::Output {
    let niri = f.niri();
    niri.output_state
        .keys()
        .find(|o| o.name() == name)
        .unwrap()
        .clone()
}

/// What's on the output at these points, or `None` if it isn't a mirror.
fn mirror_pixels(f: &mut Fixture, name: &str, at: &[(i32, i32)]) -> Option<Vec<[u8; 3]>> {
    let output = output(f, name);
    let size: Size<i32, Physical> = output.current_mode().unwrap().size;
    let state = f.niri_state();
    let niri = &mut state.niri;
    niri.update_render_elements(None);
    let renderer = &mut state.backend.headless();
    renderer
        .with_primary_renderer(|renderer| {
            let elements = niri.render_mirror(renderer, &output)?;
            let pixels = render_to_vec(
                renderer,
                size,
                1.0.into(),
                Transform::Normal,
                Fourcc::Abgr8888,
                elements.iter().rev(),
            )
            .unwrap();
            let pixel = |&(x, y): &(i32, i32)| {
                let i = ((y * size.w + x) * 4) as usize;
                [pixels[i], pixels[i + 1], pixels[i + 2]]
            };
            Some(at.iter().map(pixel).collect())
        })
        .unwrap()
}

#[test]
fn shows_the_source_as_big_as_fits() {
    let mut f = set_up();
    f.add_output(1, (1000, 500));
    f.add_output(2, (500, 500));
    f.dispatch();

    // Not a desktop of its own.
    let out = output(&mut f, "headless-1");
    assert!(!f.niri().is_mirror(&out));
    let mirror = output(&mut f, "headless-2");
    assert!(f.niri().is_mirror(&mirror));
    assert_eq!(f.niri().global_space.outputs().count(), 1);
    assert_eq!(f.niri().layout.monitors().count(), 1);

    // 500 × 250 in the middle, black above and below.
    let at = [(250, 250), (30, 126), (498, 373), (250, 123), (250, 376)];
    for _ in 0..2 {
        assert_eq!(
            mirror_pixels(&mut f, "headless-2", &at).unwrap(),
            [RED, RED, RED, BLACK, BLACK]
        );
    }
    assert_eq!(mirror_pixels(&mut f, "headless-1", &at), None);
}

#[test]
fn becomes_a_desktop_without_its_source() {
    let mut f = set_up();
    // The mirror is there first.
    f.add_output(2, (500, 500));
    let second = output(&mut f, "headless-2");
    assert!(!f.niri().is_mirror(&second));
    assert_eq!(f.niri().layout.monitors().count(), 1);

    f.add_output(1, (1000, 500));
    f.dispatch();
    assert!(f.niri().is_mirror(&second));
    assert_eq!(f.niri().layout.monitors().count(), 1);

    let first = output(&mut f, "headless-1");
    f.niri().remove_output(&first);
    f.dispatch();
    assert!(!f.niri().is_mirror(&second));
    assert_eq!(f.niri().layout.monitors().count(), 1);
    assert_eq!(f.niri().global_space.outputs().count(), 1);
}

#[test]
fn follows_the_settings() {
    let mut f = set_up();
    f.add_output(1, (1000, 500));
    f.add_output(2, (500, 500));
    let first = output(&mut f, "headless-1");
    let second = output(&mut f, "headless-2");
    let set = |f: &mut Fixture, name: &str, source: Option<&str>| {
        let source = source.map(String::from);
        let mut config = f.niri().config.borrow_mut();
        let output = config.outputs.0.iter_mut().find(|o| o.name == name);
        output.unwrap().mirror = source;
        drop(config);
        f.niri().refresh_mirrors();
        f.dispatch();
    };

    set(&mut f, "headless-2", None);
    assert!(!f.niri().is_mirror(&second));
    assert_eq!(f.niri().layout.monitors().count(), 2);

    // Each other: one of them has to be the desktop.
    set(&mut f, "headless-2", Some("headless-1"));
    set(&mut f, "headless-1", Some("headless-2"));
    assert!(f.niri().is_mirror(&second) != f.niri().is_mirror(&first));
    assert_eq!(f.niri().layout.monitors().count(), 1);

    // Itself, and one that isn't there.
    set(&mut f, "headless-1", Some("headless-1"));
    set(&mut f, "headless-2", Some("DP-9"));
    assert_eq!(f.niri().layout.monitors().count(), 2);
}
