//! lnome's login screen (`lnome-shell --greet`): what GDM's shows, in the lock screen's looks.
//!
//! greetd (Debian's) does the actual logging in, as root; this runs as its powerless `_greetd`
//! user inside a niri of its own (`resources/greeter/`) and only asks it to (`greetd.rs`).
//!
//! Behind it is the chosen person's wallpaper, blurred: lnome leaves a small still of it in
//! [`backgrounds_dir`] for that (niri's `publish_wallpaper`), `<uid>.rgba`; for other desktops
//! `lnome-login` leaves GNOME's picture there, `<uid>.img`. The gear lists every desktop
//! installed, and remembers each person's choice.

use std::collections::HashMap;
use std::fs;
use std::io::Read;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::mpsc::Sender;
use std::time::{Duration, Instant, SystemTime};

use smithay_client_toolkit::compositor::{CompositorHandler, CompositorState};
use smithay_client_toolkit::output::{OutputHandler, OutputState};
use smithay_client_toolkit::reexports::calloop::channel;
use smithay_client_toolkit::reexports::calloop::timer::{TimeoutAction, Timer};
use smithay_client_toolkit::reexports::calloop::EventLoop;
use smithay_client_toolkit::reexports::calloop_wayland_source::WaylandSource;
use smithay_client_toolkit::reexports::client::globals::registry_queue_init;
use smithay_client_toolkit::reexports::client::protocol::{wl_keyboard, wl_output, wl_pointer, wl_seat, wl_shm, wl_surface};
use smithay_client_toolkit::reexports::client::{Connection, QueueHandle};
use smithay_client_toolkit::registry::{ProvidesRegistryState, RegistryState};
use smithay_client_toolkit::seat::keyboard::{KeyEvent, KeyboardHandler, Keysym, Modifiers};
use smithay_client_toolkit::seat::pointer::{
    CursorIcon, PointerData, PointerEvent, PointerEventKind, PointerHandler, ThemeSpec, ThemedPointer,
};
use smithay_client_toolkit::seat::{Capability, SeatHandler, SeatState};
use smithay_client_toolkit::shell::wlr_layer::{
    Anchor, KeyboardInteractivity, Layer, LayerShell, LayerShellHandler, LayerSurface, LayerSurfaceConfigure,
};
use smithay_client_toolkit::shell::WaylandSurface;
use smithay_client_toolkit::shm::slot::SlotPool;
use smithay_client_toolkit::shm::{Shm, ShmHandler};
use smithay_client_toolkit::{
    delegate_compositor, delegate_keyboard, delegate_layer, delegate_output, delegate_pointer, delegate_registry,
    delegate_seat, delegate_shm, registry_handlers,
};
use tiny_skia::{Color, FillRule, FilterQuality, Mask, PathBuilder, Pixmap, PixmapPaint, Rect, Transform};
use tracing::{info, warn};

use crate::dock::{paint, rounded_rect};
use crate::greetd::{self, wipe, Ask, Event};
use crate::icons::IconCache;
use crate::lock::{background, blit, decode_image, parse_snapshot, square};
use crate::sessions::{self, Session, User};
use crate::{ipc, sources, text};

const AVATAR_R: f32 = 64.;
const SMALL_R: f32 = 26.;
const FIELD_W: f32 = 320.;
const FIELD_H: f32 = 44.;
const DOT_R: f32 = 4.5;
const DOT_GAP: f32 = 15.;
const MARGIN: f32 = 28.;
const BUTTON: f32 = 44.;
const ROW_H: f32 = 38.;
const MAX_PASSWORD: usize = 1024;
const FADE: Duration = Duration::from_millis(280);
/// Logged in: how long the clock and the password field take to fade away.
const LEAVE: Duration = Duration::from_millis(120);
/// How long the fade waits for the answer to the password before everything is shown again.
const PATIENCE: Duration = Duration::from_millis(700);
/// Where to tell niri about the handover.
const HANDOVER_FILE: &str = "LNOME_HANDOVER_FILE";
const BTN_LEFT: u32 = 0x110;
const WHITE: [u8; 4] = [255, 255, 255, 255];
/// Bigger pictures than this aren't read.
const MAX_PICTURE: u64 = 64 << 20;

fn dir(env: &str, default: &str) -> PathBuf {
    std::env::var_os(env).map_or_else(|| default.into(), PathBuf::from)
}

/// Everyone may write here, so only a file that belongs to the person it's named after counts.
fn backgrounds_dir() -> PathBuf {
    dir("LNOME_GREETER_BACKGROUNDS", "/var/lib/lnome-greeter/backgrounds")
}

/// This program's own notes: who logged in last, and into what.
fn state_dir() -> PathBuf {
    dir("LNOME_GREET_STATE", "/var/cache/lnome-greeter")
}

#[derive(Clone, Copy, PartialEq)]
enum Status {
    Idle,
    Checking,
    Failed(Instant),
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Hit {
    User(usize),
    Gear,
    Power,
    Row(usize),
    /// The open menu, between its rows.
    Menu,
}

#[derive(Clone, Copy, PartialEq)]
enum Menu {
    Sessions,
    Power,
}

struct Surf {
    layer: LayerSurface,
    output: wl_output::WlOutput,
    width: u32,
    height: u32,
    scale: u32,
    /// The users' blurred wallpapers at this size, by index.
    bgs: HashMap<usize, Pixmap>,
    hits: Vec<(Rect, Hit)>,
    frame_pending: bool,
    dirty: bool,
}

struct Person {
    user: User,
    avatar: Option<Pixmap>,
    wallpaper: Option<Pixmap>,
    session: usize,
}

/// After logging in to lnome: everything but the wallpaper fades away, and that picture stays on
/// the display until the desktop is there (niri's src/handover.rs).
struct Leaving {
    since: Instant,
    /// Under which name the desktop asks for the picture.
    name: String,
    /// greetd starts the session once this program is gone.
    launched: bool,
    /// niri has been told to go.
    told: bool,
}

/// A name nobody can guess, so that nobody else can be there first.
/// It ends with when Enter was pressed (ms of the monotonic clock), for niri's log.
fn handover_name(entered: Option<Instant>) -> Option<String> {
    let mut b = [0u8; 16];
    fs::File::open("/dev/urandom").ok()?.read_exact(&mut b).ok()?;
    let name = b.iter().fold(String::from("lnome-login-"), |s, b| s + &format!("{b:02x}"));
    let mut t = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    // SAFETY: a plain call that fills in `t`.
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut t) };
    let ago = entered.map_or(0, |e| e.elapsed().as_millis() as i64);
    Some(format!("{name}-{}", t.tv_sec * 1000 + t.tv_nsec / 1_000_000 - ago))
}

/// Programs' own files that every lnome session needs (written by scripts/install-greeter.sh, as
/// root): read from disk while the password is being typed, so they're in memory by then. Only
/// read: nothing is started, and nobody's own files are among them.
fn preload() {
    let list = std::env::var("LNOME_GREET_PRELOAD").unwrap_or_else(|_| "/usr/local/lib/lnome-greeter/preload".into());
    let Ok(list) = fs::read_to_string(list) else { return };
    let _ = std::thread::Builder::new().name("preload".into()).spawn(move || {
        // The login screen itself comes first.
        std::thread::sleep(Duration::from_millis(300));
        let free = fs::read_to_string("/proc/meminfo").ok().and_then(|m| {
            let line = m.lines().find(|l| l.starts_with("MemAvailable:"))?;
            line.split_whitespace().nth(1)?.parse::<u64>().ok()
        });
        // In kB. No more than a quarter of what's free.
        let mut left = free.unwrap_or(0) / 4 * 1024;
        let t = Instant::now();
        let mut files = 0;
        for path in list.lines() {
            use std::os::fd::AsRawFd;
            let opened = fs::OpenOptions::new().read(true).custom_flags(libc::O_NONBLOCK).open(path);
            let Ok(file) = opened else { continue };
            let Ok(meta) = file.metadata() else { continue };
            if !meta.is_file() || meta.len() > left {
                continue;
            }
            left -= meta.len();
            files += 1;
            // SAFETY: a plain call on an open file.
            unsafe { libc::posix_fadvise(file.as_raw_fd(), 0, 0, libc::POSIX_FADV_WILLNEED) };
        }
        info!("asked for {files} files of the desktop in {:?}", t.elapsed());
    });
}

struct Greeter {
    qh: QueueHandle<Self>,
    registry: RegistryState,
    seat: SeatState,
    outputs: OutputState,
    compositor: CompositorState,
    layer_shell: LayerShell,
    shm: Shm,
    pool: SlotPool,
    surfaces: Vec<Surf>,
    keyboard: Option<wl_keyboard::WlKeyboard>,
    pointer: Option<ThemedPointer<PointerData>>,
    mods: Modifiers,
    people: Vec<Person>,
    sessions: Vec<Session>,
    /// What logind lets us do: label, systemctl verb.
    power: Vec<(&'static str, &'static str)>,
    current: usize,
    /// The background that's fading away, and since when.
    fade: Option<(usize, Instant)>,
    menu: Option<Menu>,
    hover: Option<Hit>,
    status: Status,
    /// What to say under the password field: greetd's or PAM's words.
    message: String,
    /// PAM is waiting for an answer to this (else typing a password starts a login).
    prompt: Option<(String, bool)>,
    input: String,
    ask: Sender<Ask>,
    icons: IconCache,
    round: HashMap<(usize, u32), Option<Pixmap>>,
    /// Logged in, and handing the display over to the desktop.
    leaving: Option<Leaving>,
    /// When Enter was pressed, while the answer is checked.
    entered: Option<Instant>,
    /// The answer takes long: everything is shown again.
    back: bool,
    exit: bool,
}

pub fn run() -> anyhow::Result<()> {
    text::load_fonts_early();
    let conn = Connection::connect_to_env()?;
    let (globals, queue) = registry_queue_init(&conn)?;
    let qh: QueueHandle<Greeter> = queue.handle();
    let mut event_loop: EventLoop<'static, Greeter> = EventLoop::try_new()?;
    let handle = event_loop.handle();
    WaylandSource::new(conn.clone(), queue).insert(handle.clone()).map_err(|e| anyhow::anyhow!("{e}"))?;

    let (events, from_greetd) = channel::channel();
    let ask = greetd::start(events)?;
    handle
        .insert_source(from_greetd, |event, _, g: &mut Greeter| {
            if let channel::Event::Msg(event) = event {
                g.greetd(event);
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    let data = std::env::var("LNOME_GREET_DATA").unwrap_or_else(|_| "/usr/local/share:/usr/share".into());
    let sessions = sessions::sessions(&data.split(':').map(PathBuf::from).collect::<Vec<_>>());
    info!("desktops: {:?}", sessions.iter().map(|s| &s.name).collect::<Vec<_>>());
    let state = fs::read_to_string(state_dir().join("state")).unwrap_or_default();
    let note = |key: &str| state.lines().find_map(|l| l.split_once('=').filter(|(k, _)| *k == key).map(|(_, v)| v));
    let people: Vec<Person> = users()
        .into_iter()
        .map(|user| {
            let accounts = Accounts::of(user.uid);
            let session = note(&format!("session.{}", user.name))
                .and_then(|key| sessions.iter().position(|s| s.key() == key))
                .or_else(|| accounts.session.as_ref().and_then(|id| sessions.iter().position(|s| s.id == *id)))
                .unwrap_or(0);
            let avatar = accounts
                .icon
                .into_iter()
                .chain([user.home.join(".face")])
                .find_map(|p| read_picture(&p, None))
                .and_then(|(d, _)| decode_image(&d))
                .map(square);
            Person { avatar, wallpaper: wallpaper(user.uid), session, user }
        })
        .collect();
    info!("{} people", people.len());
    let current = note("last").and_then(|n| people.iter().position(|p| p.user.name == n)).unwrap_or(0);

    let shm = Shm::bind(&globals, &qh)?;
    let pool = SlotPool::new(1920 * 1080 * 4, &shm)?;
    let mut g = Greeter {
        qh: qh.clone(),
        registry: RegistryState::new(&globals),
        seat: SeatState::new(&globals, &qh),
        outputs: OutputState::new(&globals, &qh),
        compositor: CompositorState::bind(&globals, &qh)?,
        layer_shell: LayerShell::bind(&globals, &qh)?,
        shm,
        pool,
        surfaces: Vec::new(),
        keyboard: None,
        pointer: None,
        mods: Modifiers::default(),
        people,
        sessions,
        power: Vec::new(),
        current,
        fade: None,
        menu: None,
        hover: None,
        status: Status::Idle,
        message: String::new(),
        prompt: None,
        input: String::new(),
        ask,
        icons: IconCache::new(),
        round: HashMap::new(),
        leaving: None,
        entered: None,
        back: false,
        exit: false,
    };
    preload();

    // Which power buttons there are takes logind a moment.
    let (power_tx, power_rx) = channel::channel();
    std::thread::Builder::new().name("power".into()).spawn(move || {
        let _ = power_tx.send(power_actions());
    })?;
    handle
        .insert_source(power_rx, |event, _, g: &mut Greeter| {
            if let channel::Event::Msg(power) = event {
                g.power = power;
                g.redraw_all();
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    handle
        .insert_source(Timer::from_duration(Duration::from_secs(1)), |_, _, g: &mut Greeter| {
            g.redraw_all();
            let (_, left) = sources::local_time("%S");
            TimeoutAction::ToDuration(Duration::from_secs(left.max(1) as u64))
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    while !g.exit {
        event_loop.dispatch(Duration::from_millis(if g.leaving.is_some() || g.entered.is_some() { 20 } else { 500 }), &mut g)?;
        g.take_long();
        g.leave();
        if let Status::Failed(at) = g.status {
            if at.elapsed() > Duration::from_secs(6) {
                g.status = Status::Idle;
                g.message.clear();
                g.redraw_all();
            }
        }
    }
    Ok(())
}

/// LNOME_GREET_USERS (tests): `name:Full Name:uid`, separated by `;`.
fn users() -> Vec<User> {
    let Ok(list) = std::env::var("LNOME_GREET_USERS") else { return sessions::users() };
    let parse = |u: &str| {
        let mut p = u.split(':');
        let (name, full, uid) = (p.next()?, p.next()?, p.next()?.parse().ok()?);
        Some(User { name: name.into(), full_name: full.into(), uid, home: "/nonexistent".into() })
    };
    list.split(';').filter_map(parse).collect()
}

/// What GNOME and GDM know about somebody.
struct Accounts {
    icon: Option<PathBuf>,
    /// The desktop chosen in GDM.
    session: Option<String>,
}

impl Accounts {
    fn of(uid: u32) -> Self {
        let get = |property: &str| {
            let path = format!("/org/freedesktop/Accounts/User{uid}");
            let out = Command::new("busctl")
                .args(["--system", "--timeout=3", "get-property", "org.freedesktop.Accounts", &path])
                .args(["org.freedesktop.Accounts.User", property])
                .output()
                .ok()?;
            let s = String::from_utf8_lossy(&out.stdout).into_owned();
            Some(s.trim().strip_prefix("s ")?.trim_matches('"').to_owned()).filter(|s| !s.is_empty())
        };
        Self {
            icon: get("IconFile").map(PathBuf::from),
            session: get("Session").or_else(|| get("XSession")),
        }
    }
}

/// A picture file's bytes and age. With `owner`, only if it's theirs (not a link to something).
fn read_picture(path: &Path, owner: Option<u32>) -> Option<(Vec<u8>, SystemTime)> {
    let link = if owner.is_some() { libc::O_NOFOLLOW } else { 0 };
    let f = fs::OpenOptions::new().read(true).custom_flags(link | libc::O_NONBLOCK).open(path).ok()?;
    let m = f.metadata().ok()?;
    if !m.is_file() || m.len() > MAX_PICTURE || owner.is_some_and(|o| o != m.uid()) {
        return None;
    }
    let mut data = Vec::new();
    f.take(MAX_PICTURE).read_to_end(&mut data).ok()?;
    Some((data, m.modified().ok()?))
}

fn wallpaper(uid: u32) -> Option<Pixmap> {
    let dir = backgrounds_dir();
    let still = read_picture(&dir.join(format!("{uid}.rgba")), Some(uid));
    let picture = read_picture(&dir.join(format!("{uid}.img")), Some(uid));
    // The desktop used last.
    let newer = picture.as_ref().is_some_and(|p| still.as_ref().is_none_or(|s| p.1 > s.1));
    let still = || still.as_ref().and_then(|s| parse_snapshot(&s.0));
    let picture = || picture.as_ref().and_then(|p| decode_image(&p.0));
    if newer { picture().or_else(still) } else { still().or_else(picture) }
}

fn power_actions() -> Vec<(&'static str, &'static str)> {
    let can = |method: &str| {
        Command::new("busctl")
            .args(["--system", "--timeout=3", "call", "org.freedesktop.login1", "/org/freedesktop/login1"])
            .args(["org.freedesktop.login1.Manager", method])
            .output()
            .is_ok_and(|o| String::from_utf8_lossy(&o.stdout).contains("\"yes\""))
    };
    [
        ("CanSuspend", ("Suspend", "suspend")),
        ("CanReboot", ("Restart", "reboot")),
        ("CanPowerOff", ("Power Off", "poweroff")),
    ]
    .into_iter()
    .filter_map(|(m, a)| can(m).then_some(a))
    .collect()
}

impl Greeter {
    fn add_surface(&mut self, output: wl_output::WlOutput) {
        if self.surfaces.iter().any(|s| s.output == output) {
            return;
        }
        let scale = self.outputs.info(&output).map_or(1, |i| i.scale_factor.max(1) as u32);
        let surface = self.compositor.create_surface(&self.qh);
        let layer =
            self.layer_shell.create_layer_surface(&self.qh, surface, Layer::Overlay, Some("lnome-greeter"), Some(&output));
        layer.set_anchor(Anchor::TOP | Anchor::BOTTOM | Anchor::LEFT | Anchor::RIGHT);
        layer.set_exclusive_zone(-1);
        layer.set_keyboard_interactivity(KeyboardInteractivity::Exclusive);
        layer.commit();
        self.surfaces.push(Surf {
            layer,
            output,
            width: 0,
            height: 0,
            scale,
            bgs: HashMap::new(),
            hits: Vec::new(),
            frame_pending: false,
            dirty: false,
        });
    }

    fn greetd(&mut self, event: Event) {
        match event {
            Event::Prompt { text, secret } => {
                wipe(&mut self.input);
                self.status = Status::Idle;
                self.entered = None;
                let label = text.trim_end_matches([':', ' ']).to_owned();
                self.prompt = Some((if label.is_empty() { "Password".into() } else { label }, secret));
            }
            Event::Info(text) => self.message = text,
            Event::Failed(text) => {
                warn!("login failed: {}", if text.is_empty() { "wrong password" } else { &text });
                wipe(&mut self.input);
                self.prompt = None;
                self.leaving = None;
                self.entered = None;
                self.message = if text.is_empty() { "Wrong password. Try again.".into() } else { text };
                self.status = Status::Failed(Instant::now());
            }
            Event::Ready => {
                let Some(p) = self.people.get(self.current) else { return };
                let Some(s) = self.sessions.get(p.session) else { return };
                info!("starting {}", s.key());
                let login = std::env::var("LNOME_GREET_LOGIN").unwrap_or_else(|_| "lnome-login".into());
                let kind = if s.wayland { "wayland" } else { "x11" };
                let mut env = vec![
                    format!("XDG_SESSION_TYPE={kind}"),
                    format!("XDG_SESSION_DESKTOP={}", s.id),
                    format!("DESKTOP_SESSION={}", s.id),
                ];
                if !s.desktops.is_empty() {
                    env.push(format!("XDG_CURRENT_DESKTOP={}", s.desktops));
                }
                // Only lnome knows how to take over the picture.
                if s.wayland && s.desktops.split([':', ';']).any(|d| d == "lnome") && std::env::var_os(HANDOVER_FILE).is_some() {
                    if let Some(name) = handover_name(self.entered) {
                        env.push(format!("LNOME_HANDOVER={name}"));
                        // Fading since Enter, unless that took so long that everything came back.
                        let since = self.entered.filter(|_| !self.back).unwrap_or_else(Instant::now);
                        self.leaving = Some(Leaving { since, name, launched: false, told: false });
                    }
                }
                let cmd = vec![login, kind.into(), s.file.to_string_lossy().into_owned()];
                let _ = self.ask.send(Ask::Launch { cmd, env });
                if self.leaving.is_some() {
                    self.menu = None;
                    if let Some(p) = &self.pointer {
                        let _ = p.hide_cursor(); // it would stay in the picture
                    }
                    self.redraw_all();
                }
                return;
            }
            Event::Launched => {
                self.remember();
                match &mut self.leaving {
                    Some(l) => l.launched = true,
                    None => self.exit = true,
                }
                return;
            }
        }
        self.redraw_all();
    }

    /// Once only the wallpaper is left on every screen: niri goes, and leaves it there.
    fn leave(&mut self) {
        let Some(l) = &mut self.leaving else { return };
        let age = l.since.elapsed();
        // greetd waits 5 s for this program to end; niri takes this client down with it. If it
        // doesn't, the login goes on as it does for other desktops.
        if age > Duration::from_secs(3) {
            warn!("niri didn't take over the picture");
            self.exit = true;
            return;
        }
        let drawn = self.surfaces.iter().all(|s| !s.frame_pending && !s.dirty);
        if !l.launched || l.told || age < LEAVE || (!drawn && age < LEAVE * 4) {
            return;
        }
        l.told = true;
        let uid = self.people.get(self.current).map(|p| p.user.uid);
        let (Some(file), Some(uid)) = (std::env::var_os(HANDOVER_FILE), uid) else {
            self.exit = true;
            return;
        };
        if let Err(err) = fs::write(&file, format!("{} {uid}\n", l.name)) {
            warn!("{}: {err}", Path::new(&file).display());
            self.exit = true;
            return;
        }
        ipc::action(niri_ipc::Action::Quit { skip_confirmation: true });
    }

    /// Notes who logged in and everyone's desktop, and tells the start script all went well.
    fn remember(&self) {
        let Some(me) = self.people.get(self.current) else { return };
        let mut out = format!("last={}\n", me.user.name);
        for p in &self.people {
            if let Some(s) = self.sessions.get(p.session) {
                out.push_str(&format!("session.{}={}\n", p.user.name, s.key()));
            }
        }
        let dir = state_dir();
        let res = fs::write(dir.join("state.new"), out)
            .and_then(|()| fs::rename(dir.join("state.new"), dir.join("state")))
            .and_then(|()| fs::write(dir.join("ok"), ""));
        if let Err(err) = res {
            warn!("{}: {err}", dir.display());
        }
    }

    fn select(&mut self, i: usize) {
        if i == self.current || i >= self.people.len() || self.status == Status::Checking {
            return;
        }
        if self.prompt.take().is_some() {
            let _ = self.ask.send(Ask::Cancel);
        }
        wipe(&mut self.input);
        self.message.clear();
        self.status = Status::Idle;
        self.fade = Some((self.current, Instant::now()));
        self.current = i;
        self.redraw_all();
    }

    fn submit(&mut self) {
        let Some(p) = self.people.get(self.current) else { return };
        if self.sessions.is_empty() {
            self.message = "No desktop is installed".into();
            self.status = Status::Failed(Instant::now());
            return;
        }
        let typed = std::mem::take(&mut self.input);
        let ask = if self.prompt.take().is_some() {
            Ask::Answer(typed)
        } else {
            // Nothing typed: PAM may not want a password (or it asks).
            Ask::Begin { user: p.user.name.clone(), password: (!typed.is_empty()).then_some(typed) }
        };
        self.message.clear();
        self.status = Status::Checking;
        self.entered = Some(Instant::now());
        self.back = false;
        if self.ask.send(ask).is_err() {
            self.message = "The login service stopped".into();
            self.status = Status::Failed(Instant::now());
            self.entered = None;
        }
    }

    /// No answer yet: shows the name and "Checking…" again.
    fn take_long(&mut self) {
        if !self.back && self.leaving.is_none() && self.entered.is_some_and(|e| e.elapsed() > PATIENCE) {
            self.back = true;
            self.redraw_all();
        }
    }

    /// How far everything but the wallpaper has faded away (0 to 1). It starts with Enter, not
    /// only once the password is known to be right, so that something happens at once.
    fn gone(&self) -> f32 {
        let since = |t: Instant| (t.elapsed().as_secs_f32() / LEAVE.as_secs_f32()).min(1.);
        match (&self.leaving, self.entered) {
            (Some(l), _) => since(l.since),
            (None, Some(e)) if !self.back => since(e),
            (None, Some(e)) => 1. - since(e + PATIENCE),
            (None, None) => 0.,
        }
    }

    fn rows(&self) -> Vec<String> {
        match self.menu {
            Some(Menu::Sessions) => self.sessions.iter().map(|s| s.name.clone()).collect(),
            Some(Menu::Power) => self.power.iter().map(|p| p.0.to_owned()).collect(),
            None => Vec::new(),
        }
    }

    fn toggle(&mut self, menu: Menu) {
        if self.menu.take() == Some(menu) {
            return;
        }
        self.menu = Some(menu);
        if menu == Menu::Sessions {
            self.hover = self.people.get(self.current).map(|p| Hit::Row(p.session));
        }
    }

    fn choose(&mut self, row: usize) {
        match self.menu.take() {
            Some(Menu::Sessions) if row < self.sessions.len() => {
                if let Some(p) = self.people.get_mut(self.current) {
                    p.session = row;
                }
            }
            Some(Menu::Power) => {
                let Some((_, verb)) = self.power.get(row) else { return };
                info!("systemctl {verb}");
                if std::env::var_os("LNOME_GREET_USERS").is_none() {
                    if let Err(err) = Command::new("systemctl").arg(verb).spawn() {
                        warn!("systemctl: {err}");
                    }
                }
            }
            _ => {}
        }
        self.hover = None;
    }

    fn click(&mut self, hit: Option<Hit>) {
        match hit {
            Some(Hit::Gear) => self.toggle(Menu::Sessions),
            Some(Hit::Power) => self.toggle(Menu::Power),
            Some(Hit::Row(i)) => self.choose(i),
            Some(Hit::Menu) => {}
            Some(Hit::User(i)) => {
                self.menu = None;
                self.select(i);
            }
            None => self.menu = None,
        }
        self.redraw_all();
    }

    fn key(&mut self, ev: &KeyEvent) {
        if self.status == Status::Checking {
            return;
        }
        if self.menu.is_some() {
            let n = self.rows().len();
            let at = if let Some(Hit::Row(i)) = self.hover { Some(i) } else { None };
            match ev.keysym {
                Keysym::Escape | Keysym::F10 => self.menu = None,
                Keysym::Down if n > 0 => self.hover = Some(Hit::Row(at.map_or(0, |i| (i + 1) % n))),
                Keysym::Up if n > 0 => self.hover = Some(Hit::Row(at.map_or(n - 1, |i| (i + n - 1) % n))),
                Keysym::Return | Keysym::KP_Enter => {
                    if let Some(i) = at {
                        self.choose(i);
                    }
                }
                _ => return,
            }
            self.redraw_all();
            return;
        }
        if let Status::Failed(_) = self.status {
            self.status = Status::Idle;
            self.message.clear();
        }
        let n = self.people.len().max(1);
        match ev.keysym {
            Keysym::Return | Keysym::KP_Enter => self.submit(),
            Keysym::F10 => self.toggle(Menu::Sessions),
            Keysym::Left | Keysym::ISO_Left_Tab => self.select((self.current + n - 1) % n),
            Keysym::Right | Keysym::Tab => self.select((self.current + 1) % n),
            Keysym::BackSpace if !self.mods.ctrl => {
                self.input.pop();
            }
            Keysym::BackSpace => wipe(&mut self.input),
            Keysym::Escape => {
                wipe(&mut self.input);
                if self.prompt.take().is_some() {
                    self.message.clear();
                    let _ = self.ask.send(Ask::Cancel);
                }
            }
            Keysym::u | Keysym::U if self.mods.ctrl => wipe(&mut self.input),
            _ => {
                let Some(t) = ev.utf8.as_deref() else { return };
                if self.mods.ctrl || t.is_empty() || t.chars().any(char::is_control) {
                    return;
                }
                if self.input.chars().count() + t.chars().count() <= MAX_PASSWORD {
                    if self.input.is_empty() {
                        // Room for a whole password, so growing doesn't leave copies of it behind.
                        self.input.reserve(MAX_PASSWORD);
                    }
                    self.input.push_str(t);
                }
            }
        }
        self.redraw_all();
    }

    fn redraw_all(&mut self) {
        for i in 0..self.surfaces.len() {
            self.draw(i);
        }
    }

    /// Somebody's picture in a circle, or their initial.
    fn avatar(&mut self, pm: &mut Pixmap, who: usize, cx: f32, cy: f32, r: f32, s: u32, alpha: f32) {
        let sf = s as f32;
        let d = (r * 2. * sf).round() as u32;
        let src = &self.people[who].avatar;
        let round = self.round.entry((who, d)).or_insert_with(|| {
            let src = src.as_ref()?;
            let mut out = Pixmap::new(d, d)?;
            let k = d as f32 / src.width() as f32;
            let paint = PixmapPaint { quality: FilterQuality::Bicubic, ..PixmapPaint::default() };
            out.draw_pixmap(0, 0, src.as_ref(), &paint, Transform::from_scale(k, k), None);
            let mut mask = Mask::new(d, d)?;
            let h = d as f32 / 2.;
            mask.fill_path(&PathBuilder::from_circle(h, h, h)?, FillRule::Winding, true, Transform::identity());
            out.apply_mask(&mask);
            Some(out)
        });
        if let Some(a) = round {
            let (x, y) = (((cx - r) * sf).round() as i32, ((cy - r) * sf).round() as i32);
            let paint = PixmapPaint { opacity: alpha, ..PixmapPaint::default() };
            pm.draw_pixmap(x, y, a.as_ref(), &paint, Transform::identity(), None);
            return;
        }
        let a = (alpha * 255.) as u8;
        if let Some(c) = PathBuilder::from_circle(cx, cy, r) {
            let fill = paint(Color::from_rgba8(120, 120, 135, a));
            pm.fill_path(&c, &fill, FillRule::Winding, Transform::from_scale(sf, sf), None);
        }
        let initial = self.people[who].user.full_name.chars().next();
        let initial: String = initial.map(|c| c.to_uppercase().collect()).unwrap_or_default();
        if let Some(l) = text::cached(&initial, r * 0.875, [255, 255, 255, a], true, sf) {
            blit(pm, &l.pixmap, cx - l.width / 2., cy - l.height / 2., sf);
        }
    }

    /// A round button with a symbolic icon.
    fn button(&mut self, pm: &mut Pixmap, r: Rect, icon: &str, hit: Hit, s: u32) {
        let sf = s as f32;
        let open = matches!((self.menu, hit), (Some(Menu::Sessions), Hit::Gear) | (Some(Menu::Power), Hit::Power));
        let fill = if self.hover == Some(hit) || open { 70 } else { 40 };
        let path = rounded_rect(r, BUTTON / 2.);
        let fill = paint(Color::from_rgba8(255, 255, 255, fill));
        pm.fill_path(&path, &fill, FillRule::Winding, Transform::from_scale(sf, sf), None);
        if let Some(i) = self.icons.get_symbolic_tinted(icon, 20 * s, WHITE) {
            blit(pm, i, r.left() + (BUTTON - 20.) / 2., r.top() + (BUTTON - 20.) / 2., sf);
        }
    }

    fn bg(&mut self, i: usize, who: usize) -> Option<Pixmap> {
        let surf = &mut self.surfaces[i];
        let (pw, ph) = (surf.width * surf.scale, surf.height * surf.scale);
        if surf.bgs.get(&who).is_none_or(|b| b.width() != pw || b.height() != ph) {
            let wallpaper = self.people.get(who).and_then(|p| p.wallpaper.as_ref());
            surf.bgs.insert(who, background(wallpaper, pw, ph)?);
        }
        surf.bgs.get(&who).cloned()
    }

    fn draw(&mut self, i: usize) {
        let surf = &mut self.surfaces[i];
        if surf.width == 0 || surf.height == 0 {
            return;
        }
        if surf.frame_pending {
            surf.dirty = true;
            return;
        }
        let (w, h, s) = (surf.width, surf.height, surf.scale);
        let (pw, ph) = (w * s, h * s);
        let (wf, hf, sf) = (w as f32, h as f32, s as f32);
        let t = Transform::from_scale(sf, sf);
        let cx = wf / 2.;
        let mut hits = Vec::new();

        // The wallpaper; the last one fades away.
        let Some(mut pm) = self.bg(i, self.current) else { return };
        let mut fading = false;
        if let Some((old, since)) = self.fade {
            let k = since.elapsed().as_secs_f32() / FADE.as_secs_f32();
            if k < 1. {
                if let Some(old) = self.bg(i, old) {
                    let k = 1. - k;
                    let paint = PixmapPaint { opacity: k * k * (3. - 2. * k), ..PixmapPaint::default() };
                    pm.draw_pixmap(0, 0, old.as_ref(), &paint, Transform::identity(), None);
                    fading = true;
                }
            } else {
                self.fade = None;
            }
        }

        // Leaving: the rest fades away, down to the wallpaper alone.
        let gone = self.gone();
        let bare = (gone > 0.).then(|| pm.clone());
        if gone > 0. && gone < 1. {
            fading = true;
        }

        // Clock and date.
        let (time, _) = sources::local_time("%H:%M");
        let (date, _) = sources::local_time("%A, %e %B");
        let date = date.split_whitespace().collect::<Vec<_>>().join(" ");
        let mut y = (hf * 0.1).max(40.);
        if let Some(l) = text::cached(&time, 84., WHITE, true, sf) {
            blit(&mut pm, &l.pixmap, cx - l.width / 2., y, sf);
            y += l.height + 4.;
        }
        if let Some(l) = text::cached(&date, 20., [235, 235, 240, 255], false, sf) {
            blit(&mut pm, &l.pixmap, cx - l.width / 2., y, sf);
        }

        if self.people.get(self.current).is_some() {
            let ay = (hf * 0.5 - AVATAR_R - 40.).max(y + 60.);
            self.avatar(&mut pm, self.current, cx, ay + AVATAR_R, AVATAR_R, s, 1.);
            let mut y = ay + AVATAR_R * 2. + 16.;
            if let Some(l) = text::cached(&self.people[self.current].user.full_name, 22., WHITE, true, sf) {
                blit(&mut pm, &l.pixmap, cx - l.width / 2., y, sf);
                y += l.height + 18.;
            }
            self.draw_field(&mut pm, cx, y, sf);
            y += FIELD_H + 14.;

            let msg = match self.status {
                Status::Checking => Some(("Checking…", [235, 235, 240, 255])),
                Status::Failed(_) => Some((self.message.as_str(), [255, 120, 120, 255])),
                Status::Idle if !self.message.is_empty() => Some((self.message.as_str(), [235, 235, 240, 255])),
                Status::Idle if self.mods.caps_lock => Some(("Caps Lock is on", [248, 228, 92, 255])),
                Status::Idle => None,
            };
            if let Some(l) = msg.and_then(|(m, c)| text::cached(m, 15., c, false, sf)) {
                blit(&mut pm, &l.pixmap, cx - l.width / 2., y, sf);
            }

            // Everyone, to choose from.
            let n = self.people.len();
            if n > 1 {
                let step = (SMALL_R * 2. + 56.).min((wf * 0.6) / n as f32);
                let cy = hf - MARGIN - SMALL_R - 30.;
                for who in 0..n {
                    let x = cx + (who as f32 - (n - 1) as f32 / 2.) * step;
                    let here = who == self.current;
                    let lit = here || self.hover == Some(Hit::User(who));
                    if here {
                        if let Some(c) = PathBuilder::from_circle(x, cy, SMALL_R + 4.) {
                            let ring = tiny_skia::Stroke { width: 2., ..Default::default() };
                            pm.stroke_path(&c, &paint(Color::from_rgba8(255, 255, 255, 220)), &ring, t, None);
                        }
                    }
                    self.avatar(&mut pm, who, x, cy, SMALL_R, s, if lit { 1. } else { 0.65 });
                    let ink = [255, 255, 255, if lit { 255 } else { 170 }];
                    if let Some(l) = text::cached(&self.people[who].user.full_name, 12.5, ink, false, sf) {
                        if l.width < step {
                            blit(&mut pm, &l.pixmap, x - l.width / 2., cy + SMALL_R + 8., sf);
                        }
                    }
                    if let Some(r) = Rect::from_xywh(x - step / 2., cy - SMALL_R - 6., step, SMALL_R * 2. + 40.) {
                        hits.push((r, Hit::User(who)));
                    }
                }
            }
        } else if let Some(l) = text::cached("There is nobody to log in", 20., WHITE, false, sf) {
            blit(&mut pm, &l.pixmap, cx - l.width / 2., hf / 2., sf);
        }

        // The gear and the chosen desktop; the power button.
        let by = hf - MARGIN - BUTTON;
        if self.sessions.len() > 1 {
            let r = Rect::from_xywh(wf - MARGIN - BUTTON, by, BUTTON, BUTTON).unwrap();
            self.button(&mut pm, r, "emblem-system-symbolic", Hit::Gear, s);
            let mut left = r.left();
            let chosen = self.people.get(self.current).and_then(|p| self.sessions.get(p.session));
            if let Some(l) = chosen.and_then(|c| text::cached(&c.name, 14., [235, 235, 240, 255], false, sf)) {
                left -= l.width + 12.;
                blit(&mut pm, &l.pixmap, left, by + (BUTTON - l.height) / 2., sf);
            }
            hits.push((Rect::from_ltrb(left, by, r.right(), r.bottom()).unwrap(), Hit::Gear));
        }
        if !self.power.is_empty() {
            let r = Rect::from_xywh(MARGIN, by, BUTTON, BUTTON).unwrap();
            self.button(&mut pm, r, "system-shutdown-symbolic", Hit::Power, s);
            hits.push((r, Hit::Power));
        }
        self.draw_menu(&mut pm, wf, by, sf, &mut hits);

        if let Some(bare) = bare {
            let paint = PixmapPaint { opacity: gone.min(1.), ..PixmapPaint::default() };
            pm.draw_pixmap(0, 0, bare.as_ref(), &paint, Transform::identity(), None);
            hits.clear();
        }

        let Ok((buffer, canvas)) = self.pool.create_buffer(pw as i32, ph as i32, pw as i32 * 4, wl_shm::Format::Abgr8888)
        else {
            return;
        };
        canvas[..pm.data().len()].copy_from_slice(pm.data());
        let surf = &mut self.surfaces[i];
        let wl = surf.layer.wl_surface().clone();
        wl.set_buffer_scale(s as i32);
        wl.damage_buffer(0, 0, pw as i32, ph as i32);
        let _ = buffer.attach_to(&wl);
        wl.frame(&self.qh, wl.clone());
        surf.hits = hits;
        surf.frame_pending = true;
        surf.dirty = fading;
        wl.commit();
    }

    /// One dot per character and the count, or (a question that isn't secret) the text.
    fn draw_field(&self, pm: &mut Pixmap, cx: f32, y: f32, sf: f32) {
        let t = Transform::from_scale(sf, sf);
        let field = Rect::from_xywh(cx - FIELD_W / 2., y, FIELD_W, FIELD_H).unwrap();
        let failed = matches!(self.status, Status::Failed(_));
        let fill = if failed { Color::from_rgba8(224, 27, 36, 70) } else { Color::from_rgba8(255, 255, 255, 46) };
        pm.fill_path(&rounded_rect(field, FIELD_H / 2.), &paint(fill), FillRule::Winding, t, None);
        if self.status == Status::Checking {
            return;
        }
        let (label, secret) = self.prompt.as_ref().map_or(("Password", true), |(l, s)| (l.as_str(), *s));
        let left = |pm: &mut Pixmap, text: &str, ink: [u8; 4]| {
            if let Some(l) = text::render(text, 15., ink, false, sf) {
                blit(pm, &l.pixmap, field.left() + 20., y + (FIELD_H - l.height) / 2., sf);
            }
        };
        let n = self.input.chars().count();
        if n == 0 {
            return left(pm, label, [200, 200, 210, 255]);
        }
        if !secret {
            let end: String = self.input.chars().skip(n.saturating_sub(34)).collect();
            return left(pm, &end, WHITE);
        }
        let count = text::cached(&n.to_string(), 13., [210, 210, 220, 255], false, sf);
        let room = FIELD_W - 40. - count.as_ref().map_or(0., |l| l.width + 16.);
        let shown = n.min(((room / DOT_GAP).floor() as usize).max(1));
        let dot = paint(Color::from_rgba8(255, 255, 255, 240));
        for d in 0..shown {
            let x = field.left() + 20. + DOT_R + d as f32 * DOT_GAP;
            if let Some(c) = PathBuilder::from_circle(x, y + FIELD_H / 2., DOT_R) {
                pm.fill_path(&c, &dot, FillRule::Winding, t, None);
            }
        }
        if let Some(l) = count {
            blit(pm, &l.pixmap, field.right() - 18. - l.width, y + (FIELD_H - l.height) / 2., sf);
        }
    }

    fn draw_menu(&self, pm: &mut Pixmap, wf: f32, bottom: f32, sf: f32, hits: &mut Vec<(Rect, Hit)>) {
        let rows = self.rows();
        if rows.is_empty() {
            return;
        }
        let t = Transform::from_scale(sf, sf);
        let lines: Vec<_> = rows.iter().map(|r| text::cached(r, 14., WHITE, false, sf)).collect();
        let widest = lines.iter().flatten().map(|l| l.width).fold(0., f32::max);
        let (pad, tick) = (6., if self.menu == Some(Menu::Sessions) { 24. } else { 4. });
        let w = (widest + tick + 40. + 2. * pad).max(180.);
        let h = rows.len() as f32 * ROW_H + 2. * pad;
        let x = if self.menu == Some(Menu::Sessions) { wf - MARGIN - w } else { MARGIN };
        let Some(r) = Rect::from_xywh(x, bottom - 10. - h, w, h) else { return };
        let path = rounded_rect(r, 16.);
        pm.fill_path(&path, &paint(Color::from_rgba8(30, 30, 36, 238)), FillRule::Winding, t, None);
        let edge = tiny_skia::Stroke { width: 1., ..Default::default() };
        pm.stroke_path(&path, &paint(Color::from_rgba8(255, 255, 255, 36)), &edge, t, None);
        hits.push((r, Hit::Menu));
        let chosen = self.people.get(self.current).map(|p| p.session);
        for (i, line) in lines.iter().enumerate() {
            let Some(row) = Rect::from_xywh(r.left() + pad, r.top() + pad + i as f32 * ROW_H, w - 2. * pad, ROW_H) else {
                continue;
            };
            if self.hover == Some(Hit::Row(i)) {
                let lit = paint(Color::from_rgba8(255, 255, 255, 34));
                pm.fill_path(&rounded_rect(row, 10.), &lit, FillRule::Winding, t, None);
            }
            if self.menu == Some(Menu::Sessions) && chosen == Some(i) {
                if let Some(c) = PathBuilder::from_circle(row.left() + 17., row.top() + ROW_H / 2., 4.) {
                    pm.fill_path(&c, &paint(crate::theme::accent(255)), FillRule::Winding, t, None);
                }
            }
            if let Some(l) = line {
                blit(pm, &l.pixmap, row.left() + 10. + tick, row.top() + (ROW_H - l.height) / 2., sf);
            }
            hits.push((row, Hit::Row(i)));
        }
    }
}

// ---- protocol handlers ------------------------------------------------------------------

impl LayerShellHandler for Greeter {
    fn closed(&mut self, _: &Connection, _: &QueueHandle<Self>, layer: &LayerSurface) {
        self.surfaces.retain(|s| s.layer.wl_surface() != layer.wl_surface());
    }

    fn configure(&mut self, _: &Connection, _: &QueueHandle<Self>, layer: &LayerSurface, cfg: LayerSurfaceConfigure, _: u32) {
        if let Some(i) = self.surfaces.iter().position(|s| s.layer.wl_surface() == layer.wl_surface()) {
            let surf = &mut self.surfaces[i];
            (surf.width, surf.height) = cfg.new_size;
            surf.bgs.clear();
            surf.frame_pending = false;
            self.draw(i);
        }
    }
}

impl CompositorHandler for Greeter {
    fn scale_factor_changed(&mut self, _: &Connection, _: &QueueHandle<Self>, surface: &wl_surface::WlSurface, f: i32) {
        if let Some(i) = self.surfaces.iter().position(|s| s.layer.wl_surface() == surface) {
            self.surfaces[i].scale = f.max(1) as u32;
            self.surfaces[i].frame_pending = false;
            self.draw(i);
        }
    }

    fn transform_changed(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_surface::WlSurface, _: wl_output::Transform) {}

    fn frame(&mut self, _: &Connection, _: &QueueHandle<Self>, surface: &wl_surface::WlSurface, _: u32) {
        if let Some(i) = self.surfaces.iter().position(|s| s.layer.wl_surface() == surface) {
            self.surfaces[i].frame_pending = false;
            if self.surfaces[i].dirty {
                self.draw(i);
            }
        }
    }

    fn surface_enter(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_surface::WlSurface, _: &wl_output::WlOutput) {}

    fn surface_leave(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_surface::WlSurface, _: &wl_output::WlOutput) {}
}

impl OutputHandler for Greeter {
    fn output_state(&mut self) -> &mut OutputState {
        &mut self.outputs
    }

    fn new_output(&mut self, _: &Connection, _: &QueueHandle<Self>, output: wl_output::WlOutput) {
        self.add_surface(output);
    }

    fn update_output(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_output::WlOutput) {}

    fn output_destroyed(&mut self, _: &Connection, _: &QueueHandle<Self>, output: wl_output::WlOutput) {
        self.surfaces.retain(|s| s.output != output);
    }
}

impl SeatHandler for Greeter {
    fn seat_state(&mut self) -> &mut SeatState {
        &mut self.seat
    }

    fn new_seat(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_seat::WlSeat) {}

    fn new_capability(&mut self, _: &Connection, qh: &QueueHandle<Self>, seat: wl_seat::WlSeat, cap: Capability) {
        if cap == Capability::Keyboard && self.keyboard.is_none() {
            match self.seat.get_keyboard(qh, &seat, None) {
                Ok(k) => self.keyboard = Some(k),
                Err(err) => warn!("no keyboard: {err}"),
            }
        }
        if cap == Capability::Pointer && self.pointer.is_none() {
            let surface = self.compositor.create_surface(qh);
            match self.seat.get_pointer_with_theme(qh, &seat, self.shm.wl_shm(), surface, ThemeSpec::default()) {
                Ok(p) => self.pointer = Some(p),
                Err(err) => warn!("no pointer: {err}"),
            }
        }
    }

    fn remove_capability(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_seat::WlSeat, cap: Capability) {
        if cap == Capability::Keyboard {
            if let Some(k) = self.keyboard.take() {
                k.release();
            }
        }
        if cap == Capability::Pointer {
            if let Some(p) = self.pointer.take() {
                p.pointer().release();
            }
        }
    }

    fn remove_seat(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_seat::WlSeat) {}
}

impl PointerHandler for Greeter {
    fn pointer_frame(&mut self, conn: &Connection, _: &QueueHandle<Self>, _: &wl_pointer::WlPointer, events: &[PointerEvent]) {
        for ev in events {
            let Some(surf) = self.surfaces.iter().find(|s| s.layer.wl_surface() == &ev.surface) else { continue };
            let (x, y) = (ev.position.0 as f32, ev.position.1 as f32);
            let inside = |r: &Rect| x >= r.left() && x < r.right() && y >= r.top() && y < r.bottom();
            // Last drawn, on top.
            let hit = surf.hits.iter().rev().find(|(r, _)| inside(r)).map(|(_, h)| *h);
            match ev.kind {
                PointerEventKind::Enter { .. } | PointerEventKind::Motion { .. } => {
                    if matches!(ev.kind, PointerEventKind::Enter { .. }) {
                        if let Some(p) = &self.pointer {
                            let _ = p.set_cursor(conn, CursorIcon::Default);
                        }
                    }
                    if hit != self.hover {
                        self.hover = hit;
                        self.redraw_all();
                    }
                }
                PointerEventKind::Leave { .. } => {
                    if self.hover.take().is_some() {
                        self.redraw_all();
                    }
                }
                PointerEventKind::Press { button: BTN_LEFT, .. } => self.click(hit),
                _ => {}
            }
        }
    }
}

impl KeyboardHandler for Greeter {
    fn enter(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        _: &wl_keyboard::WlKeyboard,
        _: &wl_surface::WlSurface,
        _: u32,
        _: &[u32],
        _: &[Keysym],
    ) {
    }

    fn leave(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_keyboard::WlKeyboard, _: &wl_surface::WlSurface, _: u32) {}

    fn press_key(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_keyboard::WlKeyboard, _: u32, event: KeyEvent) {
        self.key(&event);
    }

    fn release_key(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_keyboard::WlKeyboard, _: u32, _: KeyEvent) {}

    fn update_modifiers(
        &mut self,
        _: &Connection,
        _: &QueueHandle<Self>,
        _: &wl_keyboard::WlKeyboard,
        _: u32,
        mods: Modifiers,
        _: u32,
    ) {
        let caps_changed = mods.caps_lock != self.mods.caps_lock;
        self.mods = mods;
        if caps_changed {
            self.redraw_all();
        }
    }
}

impl ShmHandler for Greeter {
    fn shm_state(&mut self) -> &mut Shm {
        &mut self.shm
    }
}

impl ProvidesRegistryState for Greeter {
    fn registry(&mut self) -> &mut RegistryState {
        &mut self.registry
    }
    registry_handlers![OutputState, SeatState];
}

delegate_compositor!(Greeter);
delegate_output!(Greeter);
delegate_shm!(Greeter);
delegate_seat!(Greeter);
delegate_keyboard!(Greeter);
delegate_pointer!(Greeter);
delegate_layer!(Greeter);
delegate_registry!(Greeter);
