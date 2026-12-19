//! Where the status widgets get their data. Everything is event-driven except the battery
//! (sysfs, read every 30 s) and the clock (woken once per minute):
//! - volume: `pactl subscribe` (PipeWire's Pulse server) tells when to re-read `wpctl get-volume`
//! - network: NetworkManager's D-Bus signals tell when to re-read its device state with `nmcli`
//! - microphone and speakers (for the pop-ups): the same, and `pactl list sinks`
//! - brightness (for the pop-ups): inotify on sysfs
//! - keyboard layout: niri IPC events (handled in status.rs)

use std::ffi::CString;
use std::fs;
use std::io::{self, BufRead, BufReader, Read, Write};
use std::os::fd::AsRawFd;
use std::os::unix::net::UnixStream;
use std::process::{Command, Stdio};
use std::collections::VecDeque;
use std::sync::Mutex;
use std::thread;
use std::time::{Duration, Instant};

use smithay_client_toolkit::reexports::calloop::channel::Sender;
use tracing::warn;

#[derive(Debug, Clone, PartialEq)]
pub enum Net {
    Unknown,
    Offline,
    Wired,
    Wifi { ssid: String, signal: Option<u8> },
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Charge {
    Charging,
    Discharging,
    Full,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Battery {
    pub percent: u32,
    pub charge: Charge,
    /// Until empty when discharging, until full when charging.
    pub minutes_left: Option<u32>,
}

#[derive(Debug)]
pub enum Update {
    Volume { percent: u32, muted: bool },
    Net(Net),
    Microphone { muted: bool },
    /// Where the sound goes: the device, and which of its outputs.
    Output { device: String, port: String, icon: &'static str },
    /// 0 to 1.
    Brightness(f32),
    KeyboardLight(f32),
}

// ---- clock --------------------------------------------------------------------------------

/// Call once at startup, before any other thread exists (setlocale is not thread-safe).
pub fn init_time_locale() {
    unsafe {
        libc::setlocale(libc::LC_TIME, c"".as_ptr());
        tzset();
    }
}

extern "C" {
    fn tzset();
}

/// Local time formatted with strftime (respects LC_TIME), and the seconds left in this minute.
pub fn local_time(fmt: &str) -> (String, u32) {
    unsafe {
        let t = libc::time(std::ptr::null_mut());
        let mut tm: libc::tm = std::mem::zeroed();
        libc::localtime_r(&t, &mut tm);
        let mut buf = [0u8; 128];
        let cfmt = CString::new(fmt).unwrap_or_default();
        let n = libc::strftime(buf.as_mut_ptr().cast(), buf.len(), cfmt.as_ptr(), &tm);
        let s = String::from_utf8_lossy(&buf[..n]).into_owned();
        (s, 60 - (tm.tm_sec as u32).min(59))
    }
}

// ---- battery ------------------------------------------------------------------------------

pub fn read_battery() -> Option<Battery> {
    let dir = fs::read_dir("/sys/class/power_supply").ok()?.flatten().map(|e| e.path()).find(|p| {
        fs::read_to_string(p.join("type")).is_ok_and(|t| t.trim() == "Battery")
            && fs::read_to_string(p.join("present")).map_or(true, |v| v.trim() == "1")
    })?;
    let num = |name: &str| -> Option<f64> { fs::read_to_string(dir.join(name)).ok()?.trim().parse().ok() };
    let percent = num("capacity")? as u32;
    let status = fs::read_to_string(dir.join("status")).unwrap_or_default();
    let charge = match status.trim() {
        "Charging" => Charge::Charging,
        "Discharging" => Charge::Discharging,
        _ => Charge::Full, // Full, Not charging (charge limit), Unknown
    };
    // energy_* (µWh) with power_now (µW), or charge_* (µAh) with current_now (µA).
    let (now, full, rate) = match (num("energy_now"), num("energy_full"), num("power_now")) {
        (Some(n), Some(f), Some(r)) => (n, f, r),
        _ => (num("charge_now")?, num("charge_full")?, num("current_now")?),
    };
    // On battery, what it really lost lately, not this second's draw (see steady_rate).
    let rate = if charge == Charge::Discharging {
        steady_rate(now, rate)
    } else {
        forget_drain();
        rate
    };
    let minutes_left = (rate > 0.).then(|| {
        let hours = match charge {
            Charge::Discharging => now / rate,
            Charge::Charging => (full - now).max(0.) / rate,
            Charge::Full => 0.,
        };
        (hours * 60.).round() as u32
    });
    let minutes_left = minutes_left.filter(|&m| m > 0 && charge != Charge::Full);
    write_estimate(charge, minutes_left, rate, num("power_now").is_some());
    Some(Battery {
        percent,
        charge,
        minutes_left,
    })
}

/// Readings of the energy (or charge) left while on battery, oldest first.
static DRAIN: Mutex<VecDeque<(Instant, f64)>> = Mutex::new(VecDeque::new());
/// How far back the estimate looks: long enough that a burst of work (or a quiet moment)
/// doesn't swing it by hours, short enough to follow a real change of habit.
const DRAIN_WINDOW: Duration = Duration::from_secs(10 * 60);
/// Below this much history, the battery's own reading is all there is.
const DRAIN_MIN: Duration = Duration::from_secs(2 * 60);

fn forget_drain() {
    DRAIN.lock().unwrap().clear();
}

/// The drain rate the estimate uses: the energy actually lost over the last ten minutes. The
/// battery's power_now is an instant (bursts of work make it jump, a pause makes the estimate
/// spike by hours); until there are two minutes of history it's used, blended in as the history
/// grows.
fn steady_rate(now: f64, instant: f64) -> f64 {
    let mut drain = DRAIN.lock().unwrap();
    let t = Instant::now();
    if drain.back().is_some_and(|&(_, e)| now > e) {
        drain.clear(); // charged in between: start again
    }
    drain.push_back((t, now));
    while drain.front().is_some_and(|&(at, _)| t - at > DRAIN_WINDOW) {
        drain.pop_front();
    }
    let &(t0, e0) = drain.front().unwrap();
    let span = (t - t0).as_secs_f64();
    let lost = e0 - now;
    if span < 1. || lost <= 0. {
        return instant;
    }
    let measured = lost / (span / 3600.);
    let w = (span / DRAIN_MIN.as_secs_f64()).min(1.);
    if instant > 0. {
        measured * w + instant * (1. - w)
    } else {
        measured
    }
}

/// $XDG_RUNTIME_DIR/lnome-battery-estimate, so lnome Settings and the low-battery warning show
/// the same steady number as the top bar: `minutes=` and `watts=` (or nothing when not on
/// battery). Rewritten every 30 s; readers ignore it once it's older than two minutes.
fn write_estimate(charge: Charge, minutes: Option<u32>, rate: f64, energy: bool) {
    let Some(dir) = std::env::var_os("XDG_RUNTIME_DIR") else {
        return;
    };
    let path = std::path::Path::new(&dir).join("lnome-battery-estimate");
    let mut text = String::new();
    if charge == Charge::Discharging {
        if let Some(m) = minutes {
            text.push_str(&format!("minutes={m}\n"));
        }
        if energy && rate > 0. {
            text.push_str(&format!("watts={:.2}\n", rate / 1e6));
        }
    }
    let tmp = path.with_extension("new");
    if fs::write(&tmp, text).is_ok() {
        let _ = fs::rename(&tmp, &path);
    }
}

// ---- volume -------------------------------------------------------------------------------

fn read_volume(node: &str) -> Option<(u32, bool)> {
    let out = Command::new("wpctl").args(["get-volume", node]).output().ok()?;
    // "Volume: 0.45" or "Volume: 0.45 [MUTED]"
    let s = String::from_utf8_lossy(&out.stdout);
    let v: f64 = s.split_whitespace().nth(1)?.parse().ok()?;
    Some(((v * 100.).round() as u32, s.contains("MUTED")))
}

/// Volume, microphone and output device, all from one `pactl subscribe`.
pub fn spawn_sound_watcher(tx: Sender<Update>) {
    // Which device it is takes longer to find out than a volume, so it has a thread of its own and
    // the volume pop-up never waits for it. One waiting change is enough: it reads what's there then.
    let (ask, asked) = std::sync::mpsc::sync_channel::<()>(1);
    let out = tx.clone();
    let _ = thread::Builder::new().name("output-watch".into()).spawn(move || {
        while asked.recv().is_ok() {
            if read_output().is_some_and(|u| out.send(u).is_err()) {
                return;
            }
        }
    });
    let volume = |tx: &Sender<Update>| {
        read_volume("@DEFAULT_AUDIO_SINK@").is_none_or(|(percent, muted)| tx.send(Update::Volume { percent, muted }).is_ok())
    };
    let microphone = |tx: &Sender<Update>| {
        read_volume("@DEFAULT_AUDIO_SOURCE@").is_none_or(|(_, muted)| tx.send(Update::Microphone { muted }).is_ok())
    };
    let _ = thread::Builder::new().name("sound-watch".into()).spawn(move || loop {
        if !volume(&tx) || !microphone(&tx) {
            return;
        }
        let _ = ask.try_send(());
        let child = Command::new("pactl").arg("subscribe").stdout(Stdio::piped()).stderr(Stdio::null()).spawn();
        let mut child = match child {
            Ok(c) => c,
            Err(err) => {
                warn!("cannot run pactl: {err}; not watching the sound");
                return;
            }
        };
        for line in BufReader::new(child.stdout.take().unwrap()).lines() {
            let Ok(line) = line else { break };
            let server = line.contains("on server");
            let sink = server || line.contains("on sink #");
            let source = server || line.contains("on source #");
            if (sink && !volume(&tx)) || (source && !microphone(&tx)) {
                let _ = child.kill();
                return;
            }
            if sink {
                let _ = ask.try_send(()); // "change" on a sink is also every volume step
            }
        }
        let _ = child.wait();
        thread::sleep(Duration::from_secs(5));
    });
}

fn read_output() -> Option<Update> {
    let pactl = |args: &[&str]| Command::new("pactl").args(args).output().ok().map(|o| o.stdout);
    let name = String::from_utf8(pactl(&["get-default-sink"])?).ok()?;
    let sinks: serde_json::Value = serde_json::from_slice(&pactl(&["-f", "json", "list", "sinks"])?).ok()?;
    let sink = sinks.as_array()?.iter().find(|s| s["name"].as_str() == Some(name.trim()))?;
    let device = sink["description"].as_str()?.to_owned();
    let active = sink["active_port"].as_str().unwrap_or("");
    let port = sink["ports"].as_array().and_then(|ports| ports.iter().find(|p| p["name"].as_str() == Some(active)));
    let port = port.and_then(|p| p["description"].as_str()).unwrap_or("").to_owned();
    let what = format!("{active} {port} {device}").to_lowercase();
    let icon = if what.contains("headphone") || what.contains("headset") {
        "audio-headphones-symbolic"
    } else if what.contains("hdmi") || what.contains("displayport") {
        "video-display-symbolic"
    } else {
        "audio-speakers-symbolic"
    };
    Some(Update::Output { device, port, icon })
}

// ---- brightness ---------------------------------------------------------------------------

/// Watches the screen's and the keyboard's lights.
pub fn spawn_light_watcher(tx: Sender<Update>) {
    let find = |class: &str, name: &str| {
        let dir = fs::read_dir(class).ok()?;
        dir.flatten().find(|e| e.file_name().to_string_lossy().contains(name)).map(|e| e.path())
    };
    let sys = std::env::var("LNOME_TEST_SYSFS").unwrap_or_else(|_| "/sys".to_owned());
    let screen = find(&format!("{sys}/class/backlight"), "");
    let keys = find(&format!("{sys}/class/leds"), "kbd_backlight");
    if screen.is_none() && keys.is_none() {
        return;
    }
    let _ = thread::Builder::new().name("light-watch".to_owned()).spawn(move || {
        // SAFETY: plain syscalls; the fd is owned by the File.
        let mut events = unsafe {
            use std::os::fd::FromRawFd;
            let fd = libc::inotify_init1(libc::IN_CLOEXEC);
            if fd < 0 {
                return;
            }
            for dir in [&screen, &keys].into_iter().flatten() {
                // The last two are the kernel's own news: the keys that change it by themselves.
                for file in ["brightness", "actual_brightness", "brightness_hw_changed"] {
                    use std::os::unix::ffi::OsStrExt;
                    if let Ok(path) = CString::new(dir.join(file).as_os_str().as_bytes()) {
                        libc::inotify_add_watch(fd, path.as_ptr(), libc::IN_MODIFY);
                    }
                }
            }
            fs::File::from_raw_fd(fd)
        };
        let level = |dir: &Option<std::path::PathBuf>| -> Option<f32> {
            let num = |f: &str| fs::read_to_string(dir.as_ref()?.join(f)).ok()?.trim().parse::<f32>().ok();
            Some((num("brightness")? / num("max_brightness").filter(|m| *m > 0.)?).clamp(0., 1.))
        };
        let mut was = (None, None);
        loop {
            let now = (level(&screen), level(&keys));
            if now.0 != was.0 && now.0.is_some_and(|l| tx.send(Update::Brightness(l)).is_err()) {
                return;
            }
            if now.1 != was.1 && now.1.is_some_and(|l| tx.send(Update::KeyboardLight(l)).is_err()) {
                return;
            }
            was = now;
            let mut buf = [0u8; 4096];
            if std::io::Read::read(&mut events, &mut buf).is_err() {
                return;
            }
            // brightnessctl's several writes at once.
            thread::sleep(Duration::from_millis(20));
        }
    });
}

// ---- network ------------------------------------------------------------------------------

/// Splits an `nmcli -t` line on unescaped ':'.
fn nm_fields(line: &str) -> Vec<String> {
    let mut out = vec![String::new()];
    let mut chars = line.chars();
    while let Some(c) = chars.next() {
        match c {
            '\\' => {
                if let Some(n) = chars.next() {
                    out.last_mut().unwrap().push(n);
                }
            }
            ':' => out.push(String::new()),
            c => out.last_mut().unwrap().push(c),
        }
    }
    out
}

fn read_net() -> Net {
    let Ok(out) = Command::new("nmcli").args(["-t", "-f", "TYPE,STATE,CONNECTION", "device"]).output() else {
        return Net::Unknown;
    };
    let text = String::from_utf8_lossy(&out.stdout);
    let devices: Vec<Vec<String>> = text.lines().map(nm_fields).collect();
    let connected = |kind: &str| {
        devices.iter().find(|f| f.len() >= 3 && f[0] == kind && f[1] == "connected").map(|f| f[2].clone())
    };
    if let Some(ssid) = connected("wifi") {
        let signal = Command::new("nmcli")
            .args(["-t", "-f", "IN-USE,SIGNAL", "device", "wifi", "list", "--rescan", "no"])
            .output()
            .ok()
            .and_then(|o| {
                String::from_utf8_lossy(&o.stdout)
                    .lines()
                    .find(|l| l.starts_with('*'))
                    .and_then(|l| nm_fields(l).get(1)?.parse().ok())
            });
        return Net::Wifi { ssid, signal };
    }
    if connected("ethernet").is_some() {
        return Net::Wired;
    }
    Net::Offline
}

/// Follows NetworkManager's signals on the system bus. Only that something changed matters, so this
/// speaks just enough D-Bus to be told; nmcli then says what it is now.
pub fn spawn_network_watcher(tx: Sender<Update>) {
    let _ = thread::Builder::new().name("network-watch".into()).spawn(move || loop {
        let bus = nm_signals();
        if tx.send(Update::Net(read_net())).is_err() {
            return;
        }
        match bus {
            Ok(mut bus) => {
                while bus.next().is_ok() {
                    // Connecting is many changes in a row: one look after each bunch.
                    thread::sleep(Duration::from_millis(150));
                    if bus.drain().is_err() || tx.send(Update::Net(read_net())).is_err() {
                        break;
                    }
                }
            }
            Err(err) => warn!("cannot follow the network: {err}"),
        }
        thread::sleep(Duration::from_secs(10)); // no bus, or it went away
    });
}

struct Bus(UnixStream);

fn nm_signals() -> io::Result<Bus> {
    let address = std::env::var("DBUS_SYSTEM_BUS_ADDRESS").unwrap_or_default();
    let path = address.split([';', ',']).find_map(|p| p.strip_prefix("unix:path=")).unwrap_or("/run/dbus/system_bus_socket");
    let mut s = UnixStream::connect(path)?;
    // SAFETY: plain syscall.
    let uid: String = unsafe { libc::getuid() }.to_string().bytes().map(|b| format!("{b:02x}")).collect();
    s.write_all(format!("\0AUTH EXTERNAL {uid}\r\n").as_bytes())?;
    let mut answer = Vec::new();
    let mut b = [0u8];
    while !answer.ends_with(b"\r\n") && answer.len() < 512 {
        s.read_exact(&mut b)?;
        answer.push(b[0]);
    }
    if !answer.starts_with(b"OK ") {
        return Err(io::Error::other("the system bus said no"));
    }
    s.write_all(b"BEGIN\r\n")?;
    s.write_all(&bus_call(1, "Hello", None))?;
    const NM: &str = "org.freedesktop.NetworkManager";
    for (i, (interface, member)) in
        [(".Device", "StateChanged"), ("", "StateChanged"), ("", "DeviceAdded"), ("", "DeviceRemoved")].iter().enumerate()
    {
        let rule = format!("type='signal',sender='{NM}',interface='{NM}{interface}',member='{member}'");
        s.write_all(&bus_call(i as u32 + 2, "AddMatch", Some(&rule)))?;
    }
    Ok(Bus(s))
}

/// A call to the bus itself with no argument or one string, that wants no answer.
fn bus_call(serial: u32, member: &str, arg: Option<&str>) -> Vec<u8> {
    fn pad(v: &mut Vec<u8>, to: usize) {
        v.resize(v.len().next_multiple_of(to), 0);
    }
    fn string(v: &mut Vec<u8>, s: &str) {
        pad(v, 4);
        v.extend((s.len() as u32).to_le_bytes());
        v.extend(s.as_bytes());
        v.push(0);
    }
    let mut body = Vec::new();
    if let Some(a) = arg {
        string(&mut body, a);
    }
    // Little-endian, a method call, flag "no reply", version 1.
    let mut m = vec![b'l', 1, 1, 1];
    m.extend((body.len() as u32).to_le_bytes());
    m.extend(serial.to_le_bytes());
    m.extend([0; 4]); // the fields' length, below
    let bus = "org.freedesktop.DBus";
    for (code, kind, value) in [(1, b'o', "/org/freedesktop/DBus"), (2, b's', bus), (3, b's', member), (6, b's', bus)] {
        pad(&mut m, 8);
        m.extend([code, 1, kind, 0]);
        string(&mut m, value);
    }
    if arg.is_some() {
        pad(&mut m, 8);
        m.extend([8, 1, b'g', 0, 1, b's', 0]); // the signature: one string
    }
    let fields = (m.len() - 16) as u32;
    m[12..16].copy_from_slice(&fields.to_le_bytes());
    pad(&mut m, 8);
    m.extend(body);
    m
}

impl Bus {
    /// Waits for the next signal from NetworkManager (the bus's own messages don't count).
    fn next(&mut self) -> io::Result<()> {
        loop {
            let mut head = [0u8; 16];
            self.0.read_exact(&mut head)?;
            let num = |at: usize| {
                let b = [head[at], head[at + 1], head[at + 2], head[at + 3]];
                (if head[0] == b'l' { u32::from_le_bytes(b) } else { u32::from_be_bytes(b) }) as usize
            };
            let rest = num(12).next_multiple_of(8) + num(4);
            if rest > 128 << 20 {
                return Err(io::ErrorKind::InvalidData.into()); // D-Bus's own limit
            }
            let mut data = vec![0u8; rest];
            self.0.read_exact(&mut data)?;
            let from_nm = data.windows(30).any(|w| w == b"org.freedesktop.NetworkManager");
            if head[1] == 4 && from_nm {
                return Ok(());
            }
        }
    }

    /// Takes what came in already.
    fn drain(&mut self) -> io::Result<()> {
        loop {
            let mut p = libc::pollfd { fd: self.0.as_raw_fd(), events: libc::POLLIN, revents: 0 };
            // SAFETY: one valid pollfd, and no waiting.
            if unsafe { libc::poll(&mut p, 1, 0) } <= 0 {
                return Ok(());
            }
            self.next()?;
        }
    }
}

#[cfg(test)]
mod tests {
    use std::path::Path;

    use super::*;

    #[test]
    fn bus_call_is_well_formed() {
        let m = bus_call(2, "AddMatch", Some("type='signal'"));
        let num = |at: usize| u32::from_le_bytes(m[at..at + 4].try_into().unwrap()) as usize;
        assert_eq!(num(4), 4 + 13 + 1);
        assert_eq!(m.len(), 16 + num(12).next_multiple_of(8) + num(4));
    }

    #[test]
    fn nmcli_escapes() {
        assert_eq!(nm_fields(r"wifi:connected:My\:Net"), ["wifi", "connected", "My:Net"]);
    }

    #[test]
    fn battery_path_exists_or_none() {
        // Must not panic on machines without a battery.
        let _ = read_battery();
        let _ = Path::new("/sys/class/power_supply");
    }
}

// ---- system load ----------------------------------------------------------------------------

/// (idle, total) jiffies over all CPUs, from /proc/stat.
pub fn read_cpu_times() -> Option<(u64, u64)> {
    let stat = fs::read_to_string("/proc/stat").ok()?;
    let line = stat.lines().next()?.strip_prefix("cpu ")?;
    let v: Vec<u64> = line.split_whitespace().filter_map(|x| x.parse().ok()).collect();
    // user nice system idle iowait irq softirq steal (guest time is already in user/nice).
    let total: u64 = v.iter().take(8).sum();
    let idle = v.get(3)? + v.get(4).unwrap_or(&0);
    Some((idle, total))
}

/// RAM in use (MemTotal − MemAvailable) in percent.
pub fn read_ram_percent() -> Option<u32> {
    let info = fs::read_to_string("/proc/meminfo").ok()?;
    let get = |key: &str| -> Option<u64> {
        info.lines().find_map(|l| l.strip_prefix(key)?.trim().split_whitespace().next()?.parse().ok())
    };
    let (total, avail) = (get("MemTotal:")?, get("MemAvailable:")?);
    (total > 0).then(|| ((total.saturating_sub(avail) * 100 + total / 2) / total) as u32)
}

/// Space used on the filesystem holding `path`, in percent (as `df` counts it).
pub fn read_disk_percent(path: &str) -> Option<u32> {
    let c = std::ffi::CString::new(path).ok()?;
    let mut st: libc::statvfs = unsafe { std::mem::zeroed() };
    if unsafe { libc::statvfs(c.as_ptr(), &mut st) } != 0 {
        return None;
    }
    let used = (st.f_blocks - st.f_bfree) as u64;
    let usable = used + st.f_bavail as u64;
    (usable > 0).then(|| ((used * 100 + usable - 1) / usable) as u32)
}
