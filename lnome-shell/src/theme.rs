//! lnome's theme: FHI's theme files (`[theme]` with `window_bg`, `window_fg`, `panel_bg`, `accent`,
//! `remove`, `opacity`, `scheme`; see `resources/themes/README.md`), shared with lnome's C apps
//! (`lnome-common/theme.h`, which fills in missing keys the same way). Chosen in lnome Settings →
//! Appearance, saved as `[appearance] theme=<id>` in settings.ini.
//!
//! Drawing code asks for colours by role (`surface`, `panel`, `text`, `tint`, `accent` ...), so a
//! light theme turns the white-on-dark look into dark-on-light without any code knowing.

use std::path::PathBuf;
use std::sync::RwLock;

use tiny_skia::Color;

pub const DEFAULT_ID: &str = "gnomelike";

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Theme {
    /// Pop-ups: quick settings, notifications, menus (`window_bg`).
    pub bg: [u8; 3],
    /// Text, icons, and (see-through) hover and outlines (`window_fg`).
    pub fg: [u8; 3],
    /// The top bar's pills and the dock (`panel_bg`).
    pub panel: [u8; 3],
    pub accent: [u8; 3],
    /// Destructive buttons, errors (`remove`).
    pub red: [u8; 3],
    /// 0.2..=1; scales the alpha of every background.
    pub opacity: f32,
    pub dark: bool,
}

/// lnome's look before themes (and with `gnomelike`).
pub const GNOMELIKE: Theme = Theme {
    bg: [38, 38, 44],
    fg: [240, 240, 245],
    panel: [24, 24, 28],
    accent: [53, 132, 228],
    red: [224, 27, 36],
    opacity: 1.,
    dark: true,
};

static CURRENT: RwLock<Theme> = RwLock::new(GNOMELIKE);

pub fn get() -> Theme {
    *CURRENT.read().unwrap_or_else(|e| e.into_inner())
}

/// Makes `t` current; true if that changed anything.
pub fn set(t: Theme) -> bool {
    let mut cur = CURRENT.write().unwrap_or_else(|e| e.into_inner());
    let changed = *cur != t;
    *cur = t;
    changed
}

/// Where `<id>.ini` is looked for, first wins: the user's, FHI's, the installed presets.
pub fn dirs() -> Vec<PathBuf> {
    let config = lnome_monitors::config_home();
    let mut out = vec![config.join("lnome/themes"), config.join("fhi/themes")];
    if let Some(home) = std::env::var_os("HOME") {
        out.push(PathBuf::from(home).join(".local/lnome/share/themes"));
    }
    out.push(PathBuf::from("/usr/share/lnome/themes"));
    out
}

/// Theme `id` (a file name without `.ini`); the default look if there is no such file.
pub fn load(id: &str) -> Theme {
    if id.is_empty() || id.contains('/') {
        return GNOMELIKE;
    }
    for dir in dirs() {
        if let Ok(text) = std::fs::read_to_string(dir.join(format!("{id}.ini"))) {
            return parse(&text);
        }
    }
    tracing::warn!("theme {id:?} not found, using the default look");
    GNOMELIKE
}

pub(crate) fn hex(v: &str) -> Option<[u8; 3]> {
    let h = v.trim().strip_prefix('#')?;
    let n = |s: &str| u8::from_str_radix(s, 16).ok();
    match h.len() {
        6 | 8 => Some([n(&h[0..2])?, n(&h[2..4])?, n(&h[4..6])?]),
        3 | 4 => {
            let d = |i: usize| n(&h[i..i + 1]).map(|x| x * 17);
            Some([d(0)?, d(1)?, d(2)?])
        }
        _ => None,
    }
}

fn luminance(c: [u8; 3]) -> f32 {
    (0.2126 * c[0] as f32 + 0.7152 * c[1] as f32 + 0.0722 * c[2] as f32) / 255.
}

/// `a` moved towards `b` by `t` (0..1).
pub fn mix(a: [u8; 3], b: [u8; 3], t: f32) -> [u8; 3] {
    let m = |x: u8, y: u8| (x as f32 + (y as f32 - x as f32) * t).round().clamp(0., 255.) as u8;
    [m(a[0], b[0]), m(a[1], b[1]), m(a[2], b[2])]
}

/// The `[theme]` group of a theme file. Missing keys: text contrasts with the background, the
/// panel is a little darker than it, accent and red are GNOME's (same rules as theme.h).
pub fn parse(text: &str) -> Theme {
    let mut in_theme = false;
    let (mut bg, mut fg, mut panel, mut accent, mut red) = (None, None, None, None, None);
    let (mut scheme, mut opacity) = (String::new(), 100.);
    for line in text.lines() {
        let line = line.trim();
        if line.starts_with('[') {
            in_theme = line == "[theme]";
            continue;
        }
        let Some((k, v)) = line.split_once('=') else { continue };
        if !in_theme {
            continue;
        }
        // Values may carry a trailing "# comment" (README style); a colour's own '#' is first.
        let v = v.trim();
        let v = match v[1.min(v.len())..].find(" #") {
            Some(i) => v[..i + 1].trim(),
            None => v,
        };
        match k.trim() {
            "window_bg" => bg = hex(v),
            "window_fg" => fg = hex(v),
            "panel_bg" => panel = hex(v),
            "accent" => accent = hex(v),
            "remove" => red = hex(v),
            "scheme" => scheme = v.to_owned(),
            "opacity" => opacity = v.parse::<f32>().unwrap_or(100.),
            _ => {}
        }
    }
    let light_scheme = scheme == "light";
    let bg = bg.unwrap_or(if light_scheme { [250, 250, 251] } else { GNOMELIKE.bg });
    let dark = match scheme.as_str() {
        "dark" => true,
        "light" => false,
        _ => luminance(bg) < 0.5,
    };
    let fg = fg.unwrap_or(if luminance(bg) > 0.5 { [46, 46, 51] } else { GNOMELIKE.fg });
    let panel = panel.unwrap_or_else(|| mix(bg, [0, 0, 0], if dark { 0.37 } else { 0.06 }));
    Theme {
        bg,
        fg,
        panel,
        accent: accent.unwrap_or(GNOMELIKE.accent),
        red: red.unwrap_or(GNOMELIKE.red),
        opacity: (opacity / 100.).clamp(0.2, 1.),
        dark,
    }
}

fn rgba(c: [u8; 3], a: u8) -> Color {
    Color::from_rgba8(c[0], c[1], c[2], a)
}

fn faded(a: u8) -> u8 {
    (a as f32 * get().opacity).round() as u8
}

/// Pop-up background (quick settings, notifications, menus), see-through as the theme says.
// Unused since pop-ups draw in the bar style (style::popup); kept as the theme role.
#[allow(dead_code)]
pub fn surface(a: u8) -> Color {
    rgba(get().bg, faded(a))
}

/// Top bar pills and the dock.
pub fn panel(a: u8) -> Color {
    rgba(get().panel, faded(a))
}

/// A box on a pop-up: the background moved `t` towards the text colour.
pub fn raised(t: f32, a: u8) -> Color {
    let th = get();
    rgba(mix(th.bg, th.fg, t), faded(a))
}

/// Darkened backdrop behind the app grid.
pub fn backdrop(a: u8) -> Color {
    rgba(mix(get().panel, [0, 0, 0], 0.5), faded(a))
}

/// The text colour at alpha `a`: hover, pressed, outlines and tracks (white on dark themes).
pub fn tint(a: u8) -> Color {
    rgba(get().fg, a)
}

pub fn accent(a: u8) -> Color {
    rgba(get().accent, a)
}

pub fn red(a: u8) -> Color {
    rgba(get().red, a)
}

/// Destructive buttons: the red a little deeper.
pub fn red_strong(a: u8) -> Color {
    rgba(mix(get().red, [0, 0, 0], 0.14), a)
}

fn opaque(c: [u8; 3]) -> [u8; 4] {
    [c[0], c[1], c[2], 255]
}

/// Text and symbolic icons.
pub fn text() -> [u8; 4] {
    opaque(get().fg)
}

/// Secondary text (the date, notification bodies).
pub fn text_soft() -> [u8; 4] {
    let th = get();
    opaque(mix(th.fg, th.bg, 0.18))
}

/// Hints and placeholders.
pub fn text_dim() -> [u8; 4] {
    let th = get();
    opaque(mix(th.fg, th.bg, 0.36))
}

/// Error messages.
pub fn text_error() -> [u8; 4] {
    let th = get();
    opaque(mix(th.red, th.fg, if th.dark { 0.45 } else { 0.12 }))
}

/// Text and icons on the accent colour.
pub fn on_accent() -> [u8; 4] {
    if luminance(get().accent) > 0.62 {
        [30, 30, 30, 255]
    } else {
        [255, 255, 255, 255]
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn empty_is_gnomelike() {
        assert_eq!(parse(""), GNOMELIKE);
    }

    #[test]
    fn gnomelike_file_matches_builtin() {
        let t = parse(include_str!("../../resources/themes/gnomelike.ini"));
        assert_eq!(t.bg, GNOMELIKE.bg);
        assert_eq!(t.fg, GNOMELIKE.fg);
        assert_eq!(t.panel, GNOMELIKE.panel);
        assert_eq!(t.accent, GNOMELIKE.accent);
    }

    #[test]
    fn blackhole_fills_in() {
        let t = parse(include_str!("../../resources/themes/blackhole.ini"));
        assert_eq!(t.bg, [4, 4, 4]);
        assert_eq!(t.fg, GNOMELIKE.fg);
        assert_eq!(t.panel, [3, 3, 3]);
        assert_eq!(t.accent, [0x1c, 0x71, 0xd8]);
        assert!((t.opacity - 0.9).abs() < 1e-6);
        assert!(t.dark);
    }

    #[test]
    fn light_and_comments() {
        let t = parse("[theme]\nscheme = light   # light\nwindow_bg = #eee8d5  # bg\n");
        assert!(!t.dark);
        assert_eq!(t.bg, [0xee, 0xe8, 0xd5]);
        assert_eq!(t.fg, [46, 46, 51]);
    }

    #[test]
    fn other_groups_ignored() {
        let t = parse("[fhi]\nwindow_bg=#ffffff\n[theme]\naccent=#ff0000\n");
        assert_eq!(t.bg, GNOMELIKE.bg);
        assert_eq!(t.accent, [255, 0, 0]);
    }
}
