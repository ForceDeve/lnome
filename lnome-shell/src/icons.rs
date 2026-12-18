//! Icon theme lookup (freedesktop icon theme spec, simplified) and rasterizing to pixmaps.

use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use resvg::usvg;
use tiny_skia::{FilterQuality, Pixmap, PixmapPaint, Transform};
use tracing::{debug, info};

struct SubDir {
    path: String,
    size: u32,
    min: u32,
    max: u32,
    scalable: bool,
}

struct Theme {
    roots: Vec<PathBuf>,
    dirs: Vec<SubDir>,
    inherits: Vec<String>,
}

pub struct IconCache {
    bases: Vec<PathBuf>,
    /// Themes to search, in order (user theme, what it inherits, hicolor).
    chain: Vec<Theme>,
    cache: HashMap<(String, u32), Option<Pixmap>>,
}

impl IconCache {
    pub fn new() -> Self {
        let mut bases = Vec::new();
        if let Some(home) = std::env::var_os("HOME") {
            bases.push(Path::new(&home).join(".icons"));
        }
        bases.extend(crate::apps::data_dirs().into_iter().map(|d| d.join("icons")));

        let user_theme = user_icon_theme().unwrap_or_else(|| "Adwaita".into());
        info!("icon theme: {user_theme}");

        let mut chain = Vec::new();
        let mut queue = vec![user_theme];
        let mut seen = Vec::new();
        while let Some(name) = queue.pop() {
            if seen.contains(&name) {
                continue;
            }
            seen.push(name.clone());
            if let Some(theme) = load_theme(&bases, &name) {
                // Inherited themes are searched after this one, in the listed order.
                queue.extend(theme.inherits.iter().rev().cloned());
                chain.push(theme);
            }
        }
        if !seen.iter().any(|n| n == "hicolor") {
            chain.extend(load_theme(&bases, "hicolor"));
        }

        Self {
            bases,
            chain,
            cache: HashMap::new(),
        }
    }

    /// A symbolic icon (`*-symbolic`) recoloured to the theme's text colour.
    pub fn get_symbolic(&mut self, name: &str, size: u32) -> Option<&Pixmap> {
        self.get_symbolic_tinted(name, size, crate::theme::text())
    }

    /// A symbolic icon recoloured to `rgba`.
    pub fn get_symbolic_tinted(&mut self, name: &str, size: u32, rgba: [u8; 4]) -> Option<&Pixmap> {
        let key = if rgba == [255; 4] {
            (format!("{name}#white"), size)
        } else {
            (format!("{name}#{rgba:?}"), size)
        };
        if !self.cache.contains_key(&key) {
            let tinted = self.get(name, size).cloned().map(|mut pm| {
                for px in pm.data_mut().chunks_exact_mut(4) {
                    // Premultiplied colour keeps the shape (alpha) and drops the theme's colour.
                    let a = px[3] as u32;
                    px[0] = (rgba[0] as u32 * a / 255) as u8;
                    px[1] = (rgba[1] as u32 * a / 255) as u8;
                    px[2] = (rgba[2] as u32 * a / 255) as u8;
                }
                pm
            });
            self.cache.insert(key.clone(), tinted);
        }
        self.cache.get(&key).and_then(Option::as_ref)
    }

    /// Returns the icon rendered as a `size`×`size` pixmap, or `None` if it can't be found.
    pub fn get(&mut self, name: &str, size: u32) -> Option<&Pixmap> {
        let key = (name.to_owned(), size);
        if !self.cache.contains_key(&key) {
            if let Some(svg) = builtin(name) {
                let pm = rasterize(Path::new("builtin.svg"), svg.as_bytes(), &usvg::Options::default(), size);
                self.cache.insert(key.clone(), pm);
                return self.cache.get(&key).and_then(Option::as_ref);
            }
            let pixmap = self.find(name, size).and_then(|p| {
                let pm = self.rasterize(&p, size);
                if pm.is_none() {
                    debug!("could not load icon {p:?}");
                }
                pm
            });
            self.cache.insert(key.clone(), pixmap);
        }
        self.cache.get(&key).and_then(Option::as_ref)
    }

    pub fn find_path(&self, name: &str, size: u32) -> Option<PathBuf> {
        self.find(name, size)
    }

    fn find(&self, name: &str, size: u32) -> Option<PathBuf> {
        if name.starts_with('/') {
            return Path::new(name).is_file().then(|| PathBuf::from(name));
        }
        let name = name
            .strip_suffix(".png")
            .or_else(|| name.strip_suffix(".svg"))
            .unwrap_or(name);

        for theme in &self.chain {
            let mut dirs: Vec<&SubDir> = theme.dirs.iter().collect();
            dirs.sort_by_key(|d| distance(d, size));
            for dir in dirs {
                for root in &theme.roots {
                    for ext in ["svg", "png"] {
                        let p = root.join(&dir.path).join(format!("{name}.{ext}"));
                        if p.is_file() {
                            return Some(p);
                        }
                    }
                }
            }
        }
        // Unthemed fallbacks.
        let mut extra: Vec<PathBuf> = self.bases.clone();
        extra.push("/usr/share/pixmaps".into());
        for dir in extra {
            for ext in ["svg", "png"] {
                let p = dir.join(format!("{name}.{ext}"));
                if p.is_file() {
                    return Some(p);
                }
            }
        }
        None
    }
}

fn distance(d: &SubDir, size: u32) -> u32 {
    if d.scalable && (d.min..=d.max).contains(&size) {
        return 0;
    }
    // Prefer larger bitmaps (downscaling looks better than upscaling).
    if d.size >= size {
        d.size - size
    } else {
        (size - d.size) * 2
    }
}

/// The icon theme GNOME uses; falls back to GTK's settings.ini.
fn user_icon_theme() -> Option<String> {
    if let Ok(out) = Command::new("gsettings")
        .args(["get", "org.gnome.desktop.interface", "icon-theme"])
        .output()
    {
        let s = String::from_utf8_lossy(&out.stdout).trim().trim_matches('\'').to_owned();
        if out.status.success() && !s.is_empty() {
            return Some(s);
        }
    }
    let home = std::env::var_os("HOME")?;
    let ini = fs::read_to_string(Path::new(&home).join(".config/gtk-3.0/settings.ini")).ok()?;
    ini.lines()
        .find_map(|l| l.trim().strip_prefix("gtk-icon-theme-name="))
        .map(|v| v.trim().to_owned())
}

fn load_theme(bases: &[PathBuf], name: &str) -> Option<Theme> {
    let roots: Vec<PathBuf> = bases.iter().map(|b| b.join(name)).filter(|p| p.is_dir()).collect();
    let index = roots.iter().find_map(|r| fs::read_to_string(r.join("index.theme")).ok())?;

    let mut sections: HashMap<String, HashMap<String, String>> = HashMap::new();
    let mut current = String::new();
    for line in index.lines() {
        let line = line.trim();
        if let Some(sec) = line.strip_prefix('[').and_then(|l| l.strip_suffix(']')) {
            current = sec.to_owned();
        } else if let Some((k, v)) = line.split_once('=') {
            sections
                .entry(current.clone())
                .or_default()
                .insert(k.trim().to_owned(), v.trim().to_owned());
        }
    }
    let main = sections.get("Icon Theme")?;
    let list = |k: &str| -> Vec<String> {
        main.get(k)
            .map(|v| v.split(',').map(|s| s.trim().to_owned()).filter(|s| !s.is_empty()).collect())
            .unwrap_or_default()
    };
    let mut dir_names = list("Directories");
    dir_names.extend(list("ScaledDirectories"));

    let dirs = dir_names
        .into_iter()
        .filter_map(|path| {
            let sec = sections.get(&path)?;
            let num = |k: &str| sec.get(k).and_then(|v| v.parse::<u32>().ok());
            let size = num("Size")?;
            let scale = num("Scale").unwrap_or(1);
            let kind = sec.get("Type").map(String::as_str).unwrap_or("Threshold");
            Some(SubDir {
                size: size * scale,
                min: num("MinSize").unwrap_or(size) * scale,
                max: num("MaxSize").unwrap_or(size) * scale,
                scalable: kind == "Scalable",
                path,
            })
        })
        .collect();

    Some(Theme {
        roots,
        dirs,
        inherits: list("Inherits"),
    })
}

impl IconCache {
    fn rasterize(&self, path: &Path, size: u32) -> Option<Pixmap> {
        let data = fs::read(path).ok()?;
        let mut opt = usvg::Options::default();
        // Only icons drawn with <text> (rare, e.g. xterm's) need the font database.
        if data.windows(5).any(|w| w == b"<text") {
            opt.fontdb = crate::text::fonts();
        }
        let pm = rasterize(path, &data, &opt, size)?;
        // An icon that draws nothing counts as missing, so the fallback icon is used.
        pm.pixels().iter().any(|p| p.alpha() > 0).then_some(pm)
    }
}

/// Icons lnome draws itself (none of the installed themes has them).
fn builtin(name: &str) -> Option<&'static str> {
    match name {
        // Caffeine (quick settings, status pill): a cup with steam.
        "lnome-caffeine-symbolic" => Some(concat!(
            r##"<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">"##,
            r##"<path fill="#000" d="M2 7h9v3.5A3.5 3.5 0 0 1 7.5 14h-2A3.5 3.5 0 0 1 2 10.5z"/>"##,
            r##"<path fill="none" stroke="#000" stroke-width="1.5" d="M11 8.25h1.25a1.6 1.6 0 0 1 0 3.2H10.5"/>"##,
            r##"<path fill="none" stroke="#000" stroke-width="1.2" stroke-linecap="round" "##,
            r##"d="M5 1.75c-.9.9.9 1.6 0 2.6M8 1.75c-.9.9.9 1.6 0 2.6"/></svg>"##
        )),
        // Caps Lock: the arrow on the key. Num Lock: a key with a 1 (the pop-ups).
        "lnome-caps-lock-symbolic" => Some(concat!(
            r##"<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">"##,
            r##"<path fill="none" stroke="#000" stroke-width="1.5" stroke-linejoin="round" "##,
            r##"d="M8 1.75 2.5 7.5h3v3.25h5V7.5h3z"/><path fill="#000" d="M5 12.75h6v1.75H5z"/></svg>"##
        )),
        "lnome-num-lock-symbolic" => Some(concat!(
            r##"<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">"##,
            r##"<rect x="1.75" y="1.75" width="12.5" height="12.5" rx="3" fill="none" stroke="#000" stroke-width="1.5"/>"##,
            r##"<path fill="none" stroke="#000" stroke-width="1.5" stroke-linecap="round" stroke-linejoin="round" "##,
            r##"d="M6.5 6 8.25 4.75v6.5"/></svg>"##
        )),
        // The player's buttons (media.rs), which not every theme has.
        "lnome-shuffle-symbolic" => Some(concat!(
            r##"<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">"##,
            r##"<path fill="none" stroke="#000" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" "##,
            r##"d="M1.5 4.5h2c3.5 0 4.500 7 8 7h2.500M1.500 11.500h2c1.200 0 2-.8 2.700-1.900M8.800 6.400c.7-1.100 1.500-1.900 2.700-1.900H14M12 2.500l2 2-2 2M12 9.500l2 2-2 2"/></svg>"##
        )),
        "lnome-repeat-symbolic" => Some(concat!(
            r##"<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">"##,
            r##"<path fill="none" stroke="#000" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" "##,
            r##"d="M2 7.500V6.500a2.500 2.500 0 0 1 2.500-2.500H13.500M11.500 2l2 2-2 2M14 8.500v1a2.500 2.500 0 0 1-2.500 2.500H2.500M4.500 14l-2-2 2-2"/></svg>"##
        )),
        "lnome-repeat-one-symbolic" => Some(concat!(
            r##"<svg xmlns="http://www.w3.org/2000/svg" width="16" height="16" viewBox="0 0 16 16">"##,
            r##"<path fill="none" stroke="#000" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round" "##,
            r##"d="M2 7.500V6.500a2.500 2.500 0 0 1 2.500-2.500H13.500M11.500 2l2 2-2 2M14 8.500v1a2.500 2.500 0 0 1-2.500 2.500H2.500M4.500 14l-2-2 2-2M7.300 7.200l1-.7v3.200"/></svg>"##
        )),
        _ => None,
    }
}

fn rasterize(path: &Path, data: &[u8], opt: &usvg::Options, size: u32) -> Option<Pixmap> {
    let mut out = Pixmap::new(size, size)?;
    let is_svg = path
        .extension()
        .is_some_and(|e| e.eq_ignore_ascii_case("svg") || e.eq_ignore_ascii_case("svgz"));
    if is_svg {
        let tree = usvg::Tree::from_data(data, opt).ok()?;
        let (w, h) = (tree.size().width(), tree.size().height());
        let scale = size as f32 / w.max(h);
        let tx = (size as f32 - w * scale) / 2.;
        let ty = (size as f32 - h * scale) / 2.;
        resvg::render(&tree, Transform::from_row(scale, 0., 0., scale, tx, ty), &mut out.as_mut());
    } else {
        let src = Pixmap::decode_png(data).ok()?;
        let (w, h) = (src.width() as f32, src.height() as f32);
        let scale = size as f32 / w.max(h);
        let paint = PixmapPaint {
            quality: FilterQuality::Bicubic,
            ..Default::default()
        };
        let tx = (size as f32 - w * scale) / 2.;
        let ty = (size as f32 - h * scale) / 2.;
        out.draw_pixmap(0, 0, src.as_ref(), &paint, Transform::from_row(scale, 0., 0., scale, tx, ty), None);
    }
    Some(out)
}
