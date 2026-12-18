use crate::appearance::{Color, WorkspaceShadow, WorkspaceShadowPart, DEFAULT_BACKDROP_COLOR};
use crate::utils::{Flag, MergeWith};
use crate::FloatOrInt;

#[derive(knuffel::Decode, Debug, Clone, PartialEq, Eq)]
pub struct SpawnAtStartup {
    #[knuffel(arguments)]
    pub command: Vec<String>,
}

#[derive(knuffel::Decode, Debug, Clone, PartialEq, Eq)]
pub struct SpawnShAtStartup {
    #[knuffel(argument)]
    pub command: String,
}

#[derive(Debug, PartialEq)]
pub struct Cursor {
    pub xcursor_theme: String,
    pub xcursor_size: u8,
    pub hide_when_typing: bool,
    pub hide_after_inactive_ms: Option<u32>,
    // lnome: a glow and a shadow under the pointer (src/cursor_fx.rs).
    pub glow: Option<CursorGlow>,
    pub shadow: Option<CursorShadow>,
}

impl Default for Cursor {
    fn default() -> Self {
        Self {
            xcursor_theme: String::from("default"),
            xcursor_size: 24,
            hide_when_typing: false,
            hide_after_inactive_ms: None,
            glow: None,
            shadow: None,
        }
    }
}

/// lnome: how the title bar looks that niri draws for programs that can't draw their own
/// (src/ui/title_bar.rs). lnome Settings writes what the theme and the system's settings say, so it
/// looks like lnome's own windows.
#[derive(knuffel::Decode, Debug, Clone, PartialEq)]
pub struct TitleBar {
    #[knuffel(child, default = Self::default().background)]
    pub background: Color,
    #[knuffel(child, default = Self::default().foreground)]
    pub foreground: Color,
    /// Of the buttons, and the line under the bar.
    #[knuffel(child, default = Self::default().border)]
    pub border: Color,
    #[knuffel(child, default = Self::default().button)]
    pub button: Color,
    #[knuffel(child, default = Self::default().button_hover)]
    pub button_hover: Color,
    #[knuffel(child, default = Self::default().button_pressed)]
    pub button_pressed: Color,
    #[knuffel(child, unwrap(argument), default = Self::default().button_radius)]
    pub button_radius: FloatOrInt<0, 64>,
    /// Like GTK's `button-layout`: `left:right`, of `minimize`, `maximize`, `close`.
    #[knuffel(child, unwrap(argument), default = Self::default().layout)]
    pub layout: String,
    /// A Pango font; the title is bold.
    #[knuffel(child, unwrap(argument), default = Self::default().font)]
    pub font: String,
}

impl Default for TitleBar {
    fn default() -> Self {
        // The theme "gnomelike".
        let rgb = |r, g, b| Color::from_rgba8_unpremul(r, g, b, 255);
        Self {
            background: rgb(38, 38, 44),
            foreground: rgb(240, 240, 245),
            border: Color::from_rgba8_unpremul(240, 240, 245, 31),
            button: rgb(52, 52, 58),
            button_hover: rgb(64, 64, 70),
            button_pressed: rgb(82, 82, 88),
            button_radius: FloatOrInt(8.),
            layout: String::from(":minimize,maximize,close"),
            font: String::from("sans 11"),
        }
    }
}

/// lnome: `cursor { glow { color "#3584e4"; radius 48; strength 0.3; } }` — a soft light around
/// the pointer, drawn under it. `off` turns it off (lnome Settings always writes the block).
#[derive(knuffel::Decode, Debug, Clone, PartialEq)]
pub struct CursorGlow {
    #[knuffel(child)]
    pub off: bool,
    #[knuffel(child)]
    pub color: Option<Color>,
    /// Logical pixels from the hotspot to where the light ends.
    #[knuffel(child, unwrap(argument), default = FloatOrInt(48.))]
    pub radius: FloatOrInt<4, 400>,
    /// 0..1: how bright the middle is.
    #[knuffel(child, unwrap(argument), default = FloatOrInt(0.3))]
    pub strength: FloatOrInt<0, 1>,
}

/// lnome: `cursor { shadow { offset 3; strength 0.4; softness 3; } }` — the cursor's own shape,
/// blurred and darkened, a little below and right of it. Only for cursor themes' cursors (not for
/// cursors that apps draw themselves).
#[derive(knuffel::Decode, Debug, Clone, PartialEq)]
pub struct CursorShadow {
    #[knuffel(child)]
    pub off: bool,
    #[knuffel(child, unwrap(argument), default = FloatOrInt(3.))]
    pub offset: FloatOrInt<0, 64>,
    #[knuffel(child, unwrap(argument), default = FloatOrInt(0.4))]
    pub strength: FloatOrInt<0, 1>,
    #[knuffel(child, unwrap(argument), default = FloatOrInt(3.))]
    pub softness: FloatOrInt<0, 32>,
}

#[derive(knuffel::Decode, Debug, PartialEq)]
pub struct CursorPart {
    #[knuffel(child, unwrap(argument))]
    pub xcursor_theme: Option<String>,
    #[knuffel(child, unwrap(argument))]
    pub xcursor_size: Option<u8>,
    #[knuffel(child)]
    pub hide_when_typing: Option<Flag>,
    #[knuffel(child, unwrap(argument))]
    pub hide_after_inactive_ms: Option<u32>,
    #[knuffel(child)]
    pub glow: Option<CursorGlow>,
    #[knuffel(child)]
    pub shadow: Option<CursorShadow>,
}

impl MergeWith<CursorPart> for Cursor {
    fn merge_with(&mut self, part: &CursorPart) {
        merge_clone!((self, part), xcursor_theme, xcursor_size);
        merge!((self, part), hide_when_typing);
        merge_clone_opt!((self, part), hide_after_inactive_ms, glow, shadow);
    }
}

#[derive(knuffel::Decode, Debug, Clone, PartialEq)]
pub struct ScreenshotPath(#[knuffel(argument)] pub Option<String>);

impl Default for ScreenshotPath {
    fn default() -> Self {
        Self(Some(String::from(
            "~/Pictures/Screenshots/Screenshot from %Y-%m-%d %H-%M-%S.png",
        )))
    }
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct HotkeyOverlay {
    pub skip_at_startup: bool,
    pub hide_not_bound: bool,
}

#[derive(knuffel::Decode, Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct HotkeyOverlayPart {
    #[knuffel(child)]
    pub skip_at_startup: Option<Flag>,
    #[knuffel(child)]
    pub hide_not_bound: Option<Flag>,
}

impl MergeWith<HotkeyOverlayPart> for HotkeyOverlay {
    fn merge_with(&mut self, part: &HotkeyOverlayPart) {
        merge!((self, part), skip_at_startup, hide_not_bound);
    }
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct ConfigNotification {
    pub disable_failed: bool,
}

#[derive(knuffel::Decode, Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct ConfigNotificationPart {
    #[knuffel(child)]
    pub disable_failed: Option<Flag>,
}

impl MergeWith<ConfigNotificationPart> for ConfigNotification {
    fn merge_with(&mut self, part: &ConfigNotificationPart) {
        merge!((self, part), disable_failed);
    }
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct Clipboard {
    pub disable_primary: bool,
}

#[derive(knuffel::Decode, Debug, Default, Clone, Copy, PartialEq, Eq)]
pub struct ClipboardPart {
    #[knuffel(child)]
    pub disable_primary: Option<Flag>,
}

impl MergeWith<ClipboardPart> for Clipboard {
    fn merge_with(&mut self, part: &ClipboardPart) {
        merge!((self, part), disable_primary);
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Overview {
    pub zoom: f64,
    pub backdrop_color: Color,
    pub workspace_shadow: WorkspaceShadow,
}

impl Default for Overview {
    fn default() -> Self {
        Self {
            zoom: 0.5,
            backdrop_color: DEFAULT_BACKDROP_COLOR,
            workspace_shadow: WorkspaceShadow::default(),
        }
    }
}

#[derive(knuffel::Decode, Debug, Clone, Copy, PartialEq)]
pub struct OverviewPart {
    #[knuffel(child, unwrap(argument))]
    pub zoom: Option<FloatOrInt<0, 1>>,
    #[knuffel(child)]
    pub backdrop_color: Option<Color>,
    #[knuffel(child)]
    pub workspace_shadow: Option<WorkspaceShadowPart>,
}

impl MergeWith<OverviewPart> for Overview {
    fn merge_with(&mut self, part: &OverviewPart) {
        merge!((self, part), zoom, workspace_shadow);
        merge_clone!((self, part), backdrop_color);
    }
}

#[derive(knuffel::Decode, Debug, Default, Clone, PartialEq, Eq)]
pub struct Environment(#[knuffel(children)] pub Vec<EnvironmentVariable>);

#[derive(knuffel::Decode, Debug, Clone, PartialEq, Eq)]
pub struct EnvironmentVariable {
    #[knuffel(node_name)]
    pub name: String,
    #[knuffel(argument)]
    pub value: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct XwaylandSatellite {
    pub off: bool,
    pub path: String,
}

impl Default for XwaylandSatellite {
    fn default() -> Self {
        Self {
            off: false,
            path: String::from("xwayland-satellite"),
        }
    }
}

#[derive(knuffel::Decode, Debug, Clone, PartialEq, Eq)]
pub struct XwaylandSatellitePart {
    #[knuffel(child)]
    pub off: bool,
    #[knuffel(child)]
    pub on: bool,
    #[knuffel(child, unwrap(argument))]
    pub path: Option<String>,
}

impl MergeWith<XwaylandSatellitePart> for XwaylandSatellite {
    fn merge_with(&mut self, part: &XwaylandSatellitePart) {
        self.off |= part.off;
        if part.on {
            self.off = false;
        }

        merge_clone!((self, part), path);
    }
}
