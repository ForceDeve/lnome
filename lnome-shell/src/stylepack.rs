//! Bar shapes and materials from packages: `shapes/<id>/shape.ini` and `materials/<id>/material.ini`
//! in `~/.config/lnome`, `~/.local/lnome/share` or `/usr/share/lnome` (lnome-packages/README.md says
//! what goes in them). They are descriptions, not code: style.rs draws them. What doesn't parse is
//! left out, so a bad one looks plain at worst.

use std::collections::HashMap;
use std::path::{Path as FsPath, PathBuf};
use std::sync::Mutex;

use tiny_skia::{Path, PathBuilder, Pixmap, Rect};

use crate::theme;

/// A loaded description. They live as long as the program: there are only ever a few.
pub struct Pack<T: 'static>(&'static T);

impl<T> Clone for Pack<T> {
    fn clone(&self) -> Self {
        *self
    }
}
impl<T> Copy for Pack<T> {}
impl<T> PartialEq for Pack<T> {
    fn eq(&self, other: &Self) -> bool {
        std::ptr::eq(self.0, other.0)
    }
}
impl<T> Eq for Pack<T> {}
impl<T> std::fmt::Debug for Pack<T> {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "Pack({:p})", self.0)
    }
}
impl<T> std::ops::Deref for Pack<T> {
    type Target = T;
    fn deref(&self) -> &T {
        self.0
    }
}

fn dirs(kind: &str) -> Vec<PathBuf> {
    let mut out = vec![lnome_monitors::config_home().join("lnome").join(kind)];
    if let Some(home) = std::env::var_os("HOME") {
        out.push(PathBuf::from(home).join(".local/lnome/share").join(kind));
    }
    out.push(PathBuf::from("/usr/share/lnome").join(kind));
    out
}

/// The same rule as lnome-common/extras.h.
fn id_ok(id: &str) -> bool {
    !id.is_empty() && id.len() <= 40 && id.bytes().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit() || c == b'-')
}

type Keys = HashMap<String, String>;

fn parse_keys(text: &str, group: &str) -> Keys {
    let mut inside = false;
    let mut out = Keys::new();
    for line in text.lines().map(str::trim) {
        if let Some(g) = line.strip_prefix('[').and_then(|l| l.strip_suffix(']')) {
            inside = g == group;
        } else if let (true, false, Some((k, v))) = (inside, line.starts_with('#'), line.split_once('=')) {
            out.insert(k.trim().to_owned(), v.trim().to_owned());
        }
    }
    out
}

/// Loads `kind`/`id`, once for as long as its file stays the same.
fn load<T: Send + Sync>(
    cache: &Mutex<Vec<(String, String, Pack<T>)>>,
    kind: &str,
    id: &str,
    parse: impl Fn(&Keys, &FsPath) -> Option<T>,
) -> Option<Pack<T>> {
    if !id_ok(id) {
        return None;
    }
    let one = kind.strip_suffix('s').unwrap_or(kind);
    let (dir, text) = dirs(kind).into_iter().find_map(|d| {
        let dir = d.join(id);
        let file = dir.join(format!("{one}.ini"));
        let small = std::fs::metadata(&file).is_ok_and(|m| m.len() < 64 * 1024);
        Some((dir, small.then(|| std::fs::read_to_string(file).ok())??))
    })?;
    let mut cache = cache.lock().unwrap_or_else(|e| e.into_inner());
    if let Some((_, _, pack)) = cache.iter().find(|(i, t, _)| i == id && *t == text) {
        return Some(*pack);
    }
    let Some(parsed) = parse(&parse_keys(&text, one), &dir) else {
        tracing::warn!("{kind}/{id}: {one}.ini isn't complete, using the default");
        return None;
    };
    let pack = Pack(Box::leak(Box::new(parsed)));
    cache.retain(|(i, _, _)| i != id);
    cache.push((id.to_owned(), text, pack));
    Some(pack)
}

// ---- shapes ----------------------------------------------------------------------------------

/// A length that depends on the surface: `px + w * width + h * height`.
#[derive(Debug, Clone, Copy, PartialEq, Default)]
struct Len {
    px: f32,
    w: f32,
    h: f32,
}

impl Len {
    /// `12`, `w`, `0.5h`, `w-12`, `0.5w+0.25h-3`.
    fn parse(s: &str) -> Option<Self> {
        let mut out = Self::default();
        let mut rest = s;
        while !rest.is_empty() {
            let sign = if rest.starts_with('-') { -1. } else { 1. };
            rest = rest.strip_prefix(['-', '+']).unwrap_or(rest);
            let end = rest.find(['-', '+']).unwrap_or(rest.len());
            let (term, after) = rest.split_at(end);
            rest = after;
            let (num, unit) = match term.strip_suffix(['w', 'h']) {
                Some(n) => (n, term.as_bytes()[term.len() - 1]),
                None => (term, b' '),
            };
            let n: f32 = if num.is_empty() && unit != b' ' { 1. } else { num.parse().ok()? };
            if !n.is_finite() || n.abs() > 10000. {
                return None;
            }
            match unit {
                b'w' => out.w += sign * n,
                b'h' => out.h += sign * n,
                _ => out.px += sign * n,
            }
        }
        (!s.is_empty()).then_some(out)
    }

    fn at(self, r: Rect) -> f32 {
        self.px + self.w * r.width() + self.h * r.height()
    }
}

/// An outline in an SVG path's words: `M x y`, `L x y`, `Q cx cy x y`, `C c1x c1y c2x c2y x y`, `Z`.
#[derive(Debug, Clone, PartialEq)]
struct Outline(Vec<(u8, [Len; 6])>);

impl Outline {
    fn parse(s: &str) -> Option<Self> {
        let mut words = s.split([' ', ',']).filter(|w| !w.is_empty());
        let mut out = Vec::new();
        while let Some(word) = words.next() {
            let (cmd, n) = match word {
                "M" => (b'M', 2),
                "L" => (b'L', 2),
                "Q" => (b'Q', 4),
                "C" => (b'C', 6),
                "Z" => (b'Z', 0),
                _ => return None,
            };
            let mut args = [Len::default(); 6];
            for a in args.iter_mut().take(n) {
                *a = Len::parse(words.next()?)?;
            }
            if out.is_empty() != (cmd == b'M' && out.is_empty()) || out.len() >= 400 {
                return None;
            }
            out.push((cmd, args));
        }
        (out.len() >= 3).then_some(Self(out))
    }

    fn path(&self, r: Rect) -> Option<Path> {
        let mut pb = PathBuilder::new();
        for (cmd, a) in &self.0 {
            let x = |i: usize| r.left() + a[i].at(r);
            let y = |i: usize| r.top() + a[i].at(r);
            match cmd {
                b'M' => pb.move_to(x(0), y(1)),
                b'L' => pb.line_to(x(0), y(1)),
                b'Q' => pb.quad_to(x(0), y(1), x(2), y(3)),
                b'C' => pb.cubic_to(x(0), y(1), x(2), y(3), x(4), y(5)),
                _ => pb.close(),
            }
        }
        pb.finish()
    }
}

#[derive(Debug, PartialEq)]
pub struct ShapeDef {
    pill: Outline,
    dock: Option<Outline>,
    menu: Option<Outline>,
    /// Corners of the menus, without an outline of their own.
    menu_radius: f32,
}

impl ShapeDef {
    fn parse(k: &Keys) -> Option<Self> {
        let outline = |key: &str| k.get(key).and_then(|v| Outline::parse(v));
        Some(Self {
            pill: outline("pill")?,
            dock: outline("dock"),
            menu: outline("menu"),
            menu_radius: k.get("menu-radius").and_then(|v| v.parse().ok()).filter(|v| (0. ..=60.).contains(v)).unwrap_or(14.),
        })
    }

    pub fn pill(&self, r: Rect) -> Option<Path> {
        self.pill.path(r)
    }

    pub fn dock(&self, r: Rect) -> Option<Path> {
        self.dock.as_ref()?.path(r)
    }

    pub fn menu(&self, r: Rect) -> Path {
        let short = r.width().min(r.height());
        let own = self.menu.as_ref().and_then(|o| o.path(r));
        own.unwrap_or_else(|| crate::dock::rounded_rect(r, self.menu_radius.min(short / 2.)))
    }
}

pub fn shape(id: &str) -> Option<Pack<ShapeDef>> {
    static CACHE: Mutex<Vec<(String, String, Pack<ShapeDef>)>> = Mutex::new(Vec::new());
    load(&CACHE, "shapes", id, |k, _| ShapeDef::parse(k))
}

// ---- materials -------------------------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq)]
enum Base {
    Panel,
    Accent,
    Text,
    Own([u8; 3]),
}

/// `#rrggbb`, or `panel` / `accent` / `text` (the theme's), with `/percent` for how solid it is.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Ink {
    base: Base,
    alpha: f32,
}

impl Ink {
    fn parse(s: &str) -> Option<Self> {
        let (name, alpha) = match s.split_once('/') {
            Some((n, a)) => (n, a.trim_end_matches('%').parse::<f32>().ok()? / 100.),
            None => (s, 1.),
        };
        let base = match name.trim() {
            "panel" => Base::Panel,
            "accent" => Base::Accent,
            "text" => Base::Text,
            hex => Base::Own(theme::hex(hex)?),
        };
        (0. ..=1.).contains(&alpha).then_some(Self { base, alpha })
    }

    pub fn rgb(&self) -> [u8; 3] {
        let th = theme::get();
        match self.base {
            Base::Panel => th.panel,
            Base::Accent => th.accent,
            Base::Text => th.fg,
            Base::Own(c) => c,
        }
    }

    pub fn rgba(&self, times: f32) -> [u8; 4] {
        let c = self.rgb();
        [c[0], c[1], c[2], (self.alpha * times * 255.).round().clamp(0., 255.) as u8]
    }
}

pub struct MaterialDef {
    /// Text and icons on it; `None`: the theme's.
    pub text: Option<[u8; 3]>,
    /// Colours along `angle` (degrees; 0 = from the top down, 90 = left to right).
    pub fill: Vec<(f32, Ink)>,
    pub angle: f32,
    /// Repeated over the fill, one picture pixel per logical pixel.
    pub texture: Option<Pixmap>,
    pub texture_strength: f32,
    /// 0..1: lighter towards the top.
    pub sheen: f32,
    /// 0..1: fine random speckles.
    pub grain: f32,
    /// Lines along the edge, the widest first.
    pub rim: Vec<(Ink, f32)>,
    /// A light where the pointer is: its colour, how far it reaches (px).
    pub light: Option<(Ink, f32)>,
}

impl MaterialDef {
    fn parse(k: &Keys, dir: &FsPath) -> Option<Self> {
        let num = |key: &str, max: f32, def: f32| {
            k.get(key).and_then(|v| v.parse::<f32>().ok()).filter(|v| (0. ..=max).contains(v)).unwrap_or(def)
        };
        // `fill=#aa8844` or `fill=0 #ffffff, 50 accent/80, 100 #000000`
        let stops: Vec<&str> = k.get("fill")?.split(',').map(str::trim).collect();
        let mut fill = Vec::new();
        for s in stops.iter().take(12) {
            fill.push(match s.split_once(' ') {
                Some((at, ink)) => (at.parse::<f32>().ok().filter(|v| (0. ..=100.).contains(v))? / 100., Ink::parse(ink.trim())?),
                None => (0., Ink::parse(s)?),
            });
        }
        fill.sort_by(|a, b| a.0.total_cmp(&b.0));
        let mut rim = Vec::new();
        for s in k.get("rim").into_iter().flat_map(|v| v.split(',')).take(6) {
            let (ink, width) = s.trim().split_once(' ').unwrap_or((s.trim(), "1"));
            rim.push((Ink::parse(ink)?, width.trim().parse::<f32>().ok().filter(|w| (0.2..=12.).contains(w))?));
        }
        rim.sort_by(|a, b| b.1.total_cmp(&a.1));
        Some(Self {
            text: k.get("text").and_then(|v| theme::hex(v)),
            fill,
            angle: num("angle", 360., 0.),
            texture: k.get("texture").and_then(|file| texture(dir, file)),
            texture_strength: num("texture-strength", 100., 100.) / 100.,
            sheen: num("sheen", 100., 0.) / 100.,
            grain: num("grain", 100., 0.) / 100.,
            rim,
            light: k.get("light").and_then(|v| Ink::parse(v)).map(|ink| (ink, num("light-size", 300., 60.).max(8.))),
        })
    }
}

/// A picture of the material's own folder, at most 1024 × 1024.
fn texture(dir: &FsPath, file: &str) -> Option<Pixmap> {
    if file.contains('/') || !file.ends_with(".png") {
        return None;
    }
    let path = dir.join(file);
    // The size is in the header: look before decoding.
    let data = std::fs::metadata(&path).ok().filter(|m| m.len() < 4 << 20).and_then(|_| std::fs::read(&path).ok())?;
    let side = |at: usize| Some(u32::from_be_bytes(data.get(at..at + 4)?.try_into().ok()?));
    let small = |v: u32| (1..=1024).contains(&v);
    (small(side(16)?) && small(side(20)?)).then(|| Pixmap::decode_png(&data).ok()).flatten()
}

pub fn material(id: &str) -> Option<Pack<MaterialDef>> {
    static CACHE: Mutex<Vec<(String, String, Pack<MaterialDef>)>> = Mutex::new(Vec::new());
    load(&CACHE, "materials", id, MaterialDef::parse)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn lengths_and_outlines() {
        assert_eq!(Len::parse("w-12"), Some(Len { px: -12., w: 1., h: 0. }));
        assert_eq!(Len::parse("0.5w+0.25h-3"), Some(Len { px: -3., w: 0.5, h: 0.25 }));
        assert_eq!(Len::parse("-h"), Some(Len { px: 0., w: 0., h: -1. }));
        for bad in ["", "x", "1e99", "w w", "nan", "--"] {
            assert_eq!(Len::parse(bad), None, "{bad}");
        }
        let o = Outline::parse("M 0 0 L w 0 L w h L 0 h Z").unwrap();
        let p = o.path(Rect::from_xywh(10., 5., 100., 28.).unwrap()).unwrap();
        assert_eq!(p.bounds(), Rect::from_xywh(10., 5., 100., 28.).unwrap());
        for bad in ["", "L 0 0 Z", "M 0 0", "M 0 0 L 1", "M 0 0 L 1 1 X", "Z Z Z"] {
            assert!(Outline::parse(bad).is_none(), "{bad}");
        }
        assert!(Outline::parse(&"M 0 0 ".repeat(1000)).is_none());
    }

    #[test]
    fn materials() {
        let keys = |t: &str| parse_keys(t, "material");
        let dir = FsPath::new("/nonexistent");
        let m = MaterialDef::parse(&keys("[material]\nfill=100 #000000, 0 accent/50\nrim=#ffffff/40 1, accent 4\nlight=text\nsheen=900\n"), dir).unwrap();
        assert_eq!((m.fill[0].0, m.fill[1].0), (0., 1.));
        assert_eq!(m.rim[0].1, 4.);
        assert_eq!((m.sheen, m.light.is_some()), (0., true)); // out of range: none
        for bad in ["[material]\n", "[material]\nfill=blue", "[material]\nfill=0 #fff, x #000", "[material]\nfill=#fff\nrim=#fff 99", "[other]\nfill=#fff"] {
            assert!(MaterialDef::parse(&keys(bad), dir).is_none(), "{bad}");
        }
        assert!(!id_ok("../x") && !id_ok("") && id_ok("copper-2"));
    }
}
