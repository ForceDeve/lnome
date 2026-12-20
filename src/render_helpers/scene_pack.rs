//! lnome: generated wallpapers from packages (`scenes/<id>/scene.glsl`, see
//! lnome-packages/README.md). lnome-wallpaper names the scene (lnome_wallpaper_v1.set_scene, program
//! 100 in the header) after it has compiled and timed it in its own GL context; niri then puts the
//! scene's one function into shaders/scaled_surface.frag, where the built-in scenes are, and
//! compiles that once per scene and GL context.

use std::path::PathBuf;
use std::rc::Rc;

/// A scene's program number in the generated header.
pub const PROGRAM: u32 = 100;

/// The scene's text and what identifies this version of it (for program caches).
#[derive(Debug)]
pub struct Scene {
    pub key: String,
    pub glsl: String,
}

/// The same rule as lnome-common/extras.h.
pub fn id_ok(id: &str) -> bool {
    !id.is_empty()
        && id.len() <= 40
        && id
            .bytes()
            .all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == b'-')
}

fn dirs() -> Vec<PathBuf> {
    let mut out = Vec::new();
    let home = std::env::var_os("HOME").map(PathBuf::from);
    match std::env::var_os("XDG_CONFIG_HOME") {
        Some(c) if !c.is_empty() => out.push(PathBuf::from(c).join("lnome/scenes")),
        _ => out.extend(home.as_ref().map(|h| h.join(".config/lnome/scenes"))),
    }
    out.extend(home.map(|h| h.join(".local/lnome/share/scenes")));
    out.push(PathBuf::from("/usr/share/lnome/scenes"));
    out
}

/// What a scene may not contain: it's one function among niri's, not a shader of its own.
fn check(glsl: &str) -> Result<(), &'static str> {
    const NOT: [&str; 8] = [
        "#",
        "uniform",
        "gl_",
        "texture",
        "discard",
        "main",
        "attribute",
        "varying",
    ];
    if let Some(word) = NOT.iter().find(|w| glsl.contains(**w)) {
        return Err(word);
    }
    if !glsl.contains("vec3 scene(vec2 q)") {
        return Err("vec3 scene(vec2 q)");
    }
    Ok(())
}

/// Finds and reads a scene; None (with a warning) if it isn't there or isn't one.
pub fn load(id: &str) -> Option<Rc<Scene>> {
    if !id_ok(id) {
        warn!("wallpaper scene {id:?}: not a scene name");
        return None;
    }
    let path = dirs()
        .into_iter()
        .map(|d| d.join(id).join("scene.glsl"))
        .find(|p| p.is_file())?;
    let meta = std::fs::metadata(&path).ok()?;
    if meta.len() > 64 * 1024 {
        warn!("wallpaper scene {id}: scene.glsl is larger than 64 KiB");
        return None;
    }
    let glsl = std::fs::read_to_string(&path).ok()?;
    if let Err(word) = check(&glsl) {
        warn!("wallpaper scene {id}: scene.glsl has {word:?} in it");
        return None;
    }
    let modified = meta
        .modified()
        .ok()
        .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
        .map_or(0, |d| d.as_nanos());
    Some(Rc::new(Scene {
        key: format!("{}:{}:{}", path.display(), meta.len(), modified),
        glsl,
    }))
}

/// What a scene can use besides niri's helpers (hash2, vnoise, fbm, stars, hot_ramp).
const PRELUDE: &str = "
// ---- a scene from a package (scene_pack.rs) ----
#define scene_time (g0.y * g1.z)
#define param1 g1.x
#define param2 g1.y
#define param3 g1.w
#define param4 g2.x
#define param5 g2.z
#define param6 g2.w
vec3 scene_color() {
    return vec3(floor(g2.y / 65536.0), mod(floor(g2.y / 256.0), 256.0), mod(g2.y, 256.0)) / 255.0;
}
";

/// shaders/scaled_surface.frag (or a build of it) with the scene in it.
pub fn insert(frag: &str, scene: &Scene) -> Option<String> {
    const AT: &str = "vec3 generate(vec2 q) {\n";
    if !frag.contains(AT) || !frag.contains("//_DEFINES_") {
        return None;
    }
    let with = format!(
        "{PRELUDE}{}\n// ---- end of the scene ----\n\n{AT}#if defined(PACKAGED)\n    return scene(q);\n#endif\n",
        scene.glsl
    );
    Some(
        frag.replacen(AT, &with, 1)
            .replacen("//_DEFINES_", "#define PACKAGED\n//_DEFINES_", 1),
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn checks_and_inserts() {
        let ok = "vec3 scene(vec2 q) { return vec3(q / elem_size, 0.5) * param1; }";
        assert!(check(ok).is_ok());
        for bad in [
            "#define X\nvec3 scene(vec2 q) { return vec3(0.0); }",
            "uniform float x; vec3 scene(vec2 q) { return vec3(x); }",
            "vec3 scene(vec2 q) { discard; }",
            "vec3 other(vec2 q) { return vec3(0.0); }",
        ] {
            assert!(check(bad).is_err(), "{bad}");
        }
        let frag = include_str!("shaders/scaled_surface.frag");
        let scene = Scene {
            key: String::new(),
            glsl: ok.into(),
        };
        let out = insert(frag, &scene).unwrap();
        assert!(out.contains("return scene(q);") && out.contains("#define PACKAGED\n//_DEFINES_"));
        assert!(out.find(ok).unwrap() < out.find("vec3 generate(vec2 q) {").unwrap());
        assert!(!id_ok("../x") && !id_ok("A") && id_ok("rain-2"));
    }
}
