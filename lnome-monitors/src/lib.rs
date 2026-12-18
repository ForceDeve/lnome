//! Saved monitor layouts in GNOME/mutter's `monitors.xml` format, shared by the compositor
//! (GNOME Settings → Displays) and lnome-shell (applies the layout, puts the dock and top bar on
//! the main display).
//!
//! Layouts are read from `~/.config/lnome/monitors.xml` (written by the compositor when you
//! press Apply in GNOME Settings → Displays) and then from GNOME's own `~/.config/monitors.xml`.
//! The first saved configuration whose monitors are exactly the connected ones wins. Monitors are
//! matched by model and serial, not connector name: GNOME on X11 calls the same port "HDMI-0",
//! GNOME on Wayland "HDMI-1", and the kernel/lnome "HDMI-A-1".

use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;

use niri_ipc::{Output, Transform};

#[derive(Debug, Clone, PartialEq)]
pub struct Spec {
    pub connector: String,
    pub product: String,
    pub serial: String,
}

#[derive(Debug, Clone, PartialEq)]
pub struct MonitorConf {
    pub spec: Spec,
    /// Width, height, refresh rate (Hz).
    pub mode: Option<(u16, u16, f64)>,
    /// Variable refresh rate (lnome's own addition to the format). `None`: not saved.
    pub vrr: Option<bool>,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Logical {
    pub x: i32,
    pub y: i32,
    pub scale: f64,
    pub transform: Transform,
    pub primary: bool,
    /// Connected, but turned off (`<disabled>`): the fields above mean nothing.
    pub off: bool,
    pub monitors: Vec<MonitorConf>,
}

pub type Layout = Vec<Logical>;

pub fn config_home() -> PathBuf {
    std::env::var_os("XDG_CONFIG_HOME")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .unwrap_or_else(|| PathBuf::from(std::env::var_os("HOME").unwrap_or_default()).join(".config"))
}

/// `~/.config/lnome/monitors.xml`: where lnome saves layouts.
pub fn lnome_file() -> PathBuf {
    config_home().join("lnome/monitors.xml")
}

/// Saved layouts, lnome's own first, then GNOME's.
pub fn load_layouts() -> Vec<Layout> {
    let mut layouts = Vec::new();
    for file in [lnome_file(), config_home().join("monitors.xml")] {
        if let Ok(xml) = fs::read_to_string(&file) {
            layouts.extend(parse(&xml));
        }
    }
    layouts
}

/// Inner text of every `<name>…</name>` (these tags never nest in monitors.xml).
fn blocks<'a>(s: &'a str, name: &str) -> Vec<&'a str> {
    let (open, close) = (format!("<{name}>"), format!("</{name}>"));
    let mut out = Vec::new();
    let mut rest = s;
    while let Some(start) = rest.find(&open) {
        let after = &rest[start + open.len()..];
        let Some(end) = after.find(&close) else { break };
        out.push(&after[..end]);
        rest = &after[end + close.len()..];
    }
    out
}

fn tag<'a>(s: &'a str, name: &str) -> Option<&'a str> {
    blocks(s, name).into_iter().next().map(str::trim)
}

fn parse_spec(spec: &str) -> Option<Spec> {
    Some(Spec {
        connector: tag(spec, "connector")?.to_owned(),
        product: tag(spec, "product").unwrap_or_default().to_owned(),
        serial: tag(spec, "serial").unwrap_or_default().to_owned(),
    })
}

pub fn parse(xml: &str) -> Vec<Layout> {
    blocks(xml, "configuration")
        .into_iter()
        .filter_map(|conf| {
            blocks(conf, "logicalmonitor")
                .into_iter()
                .map(|lm| {
                    let transform = tag(lm, "transform").map_or(Transform::Normal, |t| {
                        let flipped = tag(t, "flipped") == Some("yes");
                        match (tag(t, "rotation").unwrap_or("normal"), flipped) {
                            ("left", false) => Transform::_90,
                            ("upside_down", false) => Transform::_180,
                            ("right", false) => Transform::_270,
                            ("left", true) => Transform::Flipped90,
                            ("upside_down", true) => Transform::Flipped180,
                            ("right", true) => Transform::Flipped270,
                            (_, true) => Transform::Flipped,
                            _ => Transform::Normal,
                        }
                    });
                    let monitors = blocks(lm, "monitor")
                        .into_iter()
                        .filter_map(|m| {
                            let spec = tag(m, "monitorspec")?;
                            let mode = tag(m, "mode").and_then(|md| {
                                Some((
                                    tag(md, "width")?.parse().ok()?,
                                    tag(md, "height")?.parse().ok()?,
                                    tag(md, "rate")?.parse().ok()?,
                                ))
                            });
                            Some(MonitorConf {
                                spec: parse_spec(spec)?,
                                mode,
                                vrr: tag(m, "vrr").map(|v| v == "yes"),
                            })
                        })
                        .collect();
                    Some(Logical {
                        x: tag(lm, "x")?.parse().ok()?,
                        y: tag(lm, "y")?.parse().ok()?,
                        scale: tag(lm, "scale").and_then(|s| s.parse().ok()).unwrap_or(1.),
                        transform,
                        primary: tag(lm, "primary") == Some("yes"),
                        off: false,
                        monitors,
                    })
                })
                .chain(blocks(conf, "disabled").into_iter().flat_map(|d| blocks(d, "monitorspec")).map(|spec| {
                    Some(Logical {
                        x: 0,
                        y: 0,
                        scale: 1.,
                        transform: Transform::Normal,
                        primary: false,
                        off: true,
                        monitors: vec![MonitorConf {
                            spec: parse_spec(spec)?,
                            mode: None,
                            vrr: None,
                        }],
                    })
                }))
                .collect::<Option<Layout>>()
        })
        .collect()
}

fn no_serial(s: &str) -> bool {
    s.is_empty() || s.trim_start_matches("0x").chars().all(|c| c == '0') || s == "Unknown"
}

/// "HDMI-A-1" (kernel) and "HDMI-1" (mutter) are the same port.
fn same_connector(a: &str, b: &str) -> bool {
    let norm = |s: &str| s.replace("-A-", "-");
    norm(a) == norm(b)
}

pub fn matches(spec: &Spec, out: &Output) -> bool {
    let serial = out.serial.as_deref().unwrap_or("");
    spec.product == out.model && (spec.serial == serial || (no_serial(&spec.serial) && no_serial(serial)))
}

/// One connected output and where the saved layout puts it.
pub struct Placement<'a> {
    pub name: String,
    pub logical: &'a Logical,
    pub conf: &'a MonitorConf,
    /// The output whose picture it shows, if not its own desktop.
    pub mirror: Option<String>,
}

/// Finds the first layout whose monitors are exactly the connected outputs; returns, for each
/// output, its logical monitor and mode. In a logical monitor with more than one, the first is the
/// desktop and the others are its mirrors.
pub fn find<'a>(layouts: &'a [Layout], outputs: &HashMap<String, Output>) -> Option<Vec<Placement<'a>>> {
    'layouts: for layout in layouts {
        // All of them off would leave nothing to undo it with.
        if layout.iter().all(|l| l.off) {
            continue;
        }
        if layout.iter().any(|l| l.monitors.is_empty())
            || layout.iter().map(|l| l.monitors.len()).sum::<usize>() != outputs.len()
        {
            continue;
        }
        let mut used: Vec<&str> = Vec::new();
        let mut result = Vec::new();
        for logical in layout {
            let mut source = None;
            for mc in &logical.monitors {
            let mut candidates: Vec<&Output> =
                outputs.values().filter(|o| !used.contains(&o.name.as_str()) && matches(&mc.spec, o)).collect();
            // Two identical monitors: prefer the one on the same port.
            candidates.sort_by_key(|o| !same_connector(&o.name, &mc.spec.connector));
            let Some(out) = candidates.first() else { continue 'layouts };
            used.push(&out.name);
            result.push(Placement { name: out.name.clone(), logical, conf: mc, mirror: source.clone() });
            source.get_or_insert_with(|| out.name.clone());
            }
        }
        return Some(result);
    }
    None
}

/// The main display ("primary" in GNOME): as saved for the connected monitors, else the laptop
/// panel (mutter's default), else the top-left one.
pub fn primary(layouts: &[Layout], outputs: &HashMap<String, Output>) -> Option<String> {
    if let Some(plan) = find(layouts, outputs) {
        let main = plan.iter().find(|p| p.logical.primary && p.mirror.is_none() && outputs[&p.name].logical.is_some());
        if let Some(p) = main {
            return Some(p.name.clone());
        }
    }
    let mut names: Vec<&Output> = outputs.values().filter(|o| o.logical.is_some()).collect();
    names.sort_by_key(|o| {
        let panel = ["eDP", "LVDS", "DSI"].iter().any(|p| o.name.starts_with(p));
        let pos = o.logical.as_ref().map_or((0, 0), |l| (l.x, l.y));
        (!panel, pos.0, pos.1)
    });
    names.first().map(|o| o.name.clone())
}

#[cfg(test)]
mod tests {
    use niri_ipc::LogicalOutput;

    use super::*;

    const GNOME: &str = r#"<monitors version="2">
  <configuration>
    <logicalmonitor><x>0</x><y>0</y><scale>1</scale><primary>yes</primary>
      <monitor><monitorspec><connector>HDMI-1</connector><vendor>SAM</vendor><product>LF24T35</product><serial>H4ZN904635</serial></monitorspec>
        <mode><width>1920</width><height>1080</height><rate>60.000</rate></mode></monitor></logicalmonitor>
    <logicalmonitor><x>1920</x><y>0</y><scale>1</scale>
      <monitor><monitorspec><connector>eDP-1</connector><vendor>BOE</vendor><product>0x0838</product><serial>0x00000000</serial></monitorspec>
        <mode><width>1920</width><height>1080</height><rate>59.998</rate></mode></monitor></logicalmonitor>
  </configuration>
  <configuration>
    <logicalmonitor><x>0</x><y>0</y><scale>1</scale>
      <transform><rotation>left</rotation><flipped>no</flipped></transform>
      <monitor><monitorspec><connector>eDP-1</connector><vendor>BOE</vendor><product>0x0838</product><serial>0x00000000</serial></monitorspec>
        <mode><width>1920</width><height>1080</height><rate>59.998</rate></mode></monitor></logicalmonitor>
  </configuration>
</monitors>"#;

    fn output(name: &str, model: &str, serial: Option<&str>, x: i32) -> (String, Output) {
        let o = Output {
            name: name.into(),
            make: String::new(),
            model: model.into(),
            serial: serial.map(Into::into),
            physical_size: None,
            modes: Vec::new(),
            current_mode: None,
            is_custom_mode: false,
            vrr_supported: false,
            vrr_enabled: false,
            logical: Some(LogicalOutput {
                x,
                y: 0,
                width: 1920,
                height: 1080,
                scale: 1.,
                transform: Transform::Normal,
            }),
            mirror_of: None,
        };
        (name.to_owned(), o)
    }

    #[test]
    fn parses_and_matches_by_model_and_serial() {
        let layouts = parse(GNOME);
        assert_eq!(layouts.len(), 2);
        assert_eq!(layouts[1][0].transform, Transform::_90);
        assert!(layouts[0][0].primary && !layouts[0][1].primary);

        // Both monitors connected, with kernel connector names: first configuration.
        let outputs = HashMap::from([
            output("HDMI-A-1", "LF24T35", Some("H4ZN904635"), 1920),
            output("eDP-1", "0x0838", None, 0),
        ]);
        let plan = find(&layouts, &outputs).unwrap();
        let samsung = plan.iter().find(|p| p.name == "HDMI-A-1").unwrap();
        assert_eq!((samsung.logical.x, samsung.logical.y), (0, 0));
        assert!(plan.iter().all(|p| p.mirror.is_none()));
        assert_eq!(primary(&layouts, &outputs).as_deref(), Some("HDMI-A-1"));

        // Laptop alone: the second configuration.
        let outputs = HashMap::from([output("eDP-1", "0x0838", None, 0)]);
        let plan = find(&layouts, &outputs).unwrap();
        assert_eq!(plan[0].logical.transform, Transform::_90);

        // The laptop panel saved as off: still matches both monitors.
        let off = parse(
            "<configuration><logicalmonitor><x>0</x><y>0</y><scale>1</scale><primary>yes</primary>\
             <monitor><monitorspec><connector>HDMI-1</connector><product>LF24T35</product><serial>H4ZN904635</serial></monitorspec>\
             <vrr>yes</vrr></monitor></logicalmonitor>\
             <disabled><monitorspec><connector>eDP-1</connector><product>0x0838</product><serial>0x0</serial></monitorspec></disabled>\
             </configuration>",
        );
        let outputs = HashMap::from([
            output("HDMI-A-1", "LF24T35", Some("H4ZN904635"), 1920),
            output("eDP-1", "0x0838", None, 0),
        ]);
        let plan = find(&off, &outputs).unwrap();
        for p in plan {
            assert_eq!(p.logical.off, p.name == "eDP-1");
            assert_eq!(p.conf.vrr, (p.name == "HDMI-A-1").then_some(true));
        }

        // The Samsung shows the laptop's picture.
        let mirrored = parse(
            "<configuration><logicalmonitor><x>0</x><y>0</y><scale>1</scale><primary>yes</primary>\
             <monitor><monitorspec><connector>eDP-1</connector><product>0x0838</product><serial>0x0</serial></monitorspec></monitor>\
             <monitor><monitorspec><connector>HDMI-1</connector><product>LF24T35</product><serial>H4ZN904635</serial></monitorspec></monitor>\
             </logicalmonitor></configuration>",
        );
        let plan = find(&mirrored, &outputs).unwrap();
        let of = |n: &str| plan.iter().find(|p| p.name == n).unwrap().mirror.clone();
        assert_eq!(of("eDP-1"), None);
        assert_eq!(of("HDMI-A-1").as_deref(), Some("eDP-1"));
        assert_eq!(primary(&mirrored, &outputs).as_deref(), Some("eDP-1"));

        // An unknown monitor: no saved layout; the laptop panel is the main display.
        let outputs = HashMap::from([output("DP-1", "OTHER", Some("1"), 0), output("eDP-1", "X", None, 1920)]);
        assert!(find(&layouts, &outputs).is_none());
        assert_eq!(primary(&layouts, &outputs).as_deref(), Some("eDP-1"));
    }
}
