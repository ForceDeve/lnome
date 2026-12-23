//! lnome-shell: lnome's desktop shell, a Wayland layer-shell client.
//!
//! For now it holds the auto-hiding side dock. It runs as its own small process (software
//! rendering, no GTK), talks to the compositor over niri's IPC, and a crash here never takes
//! the compositor down.

mod appedit;
mod appgrid;
mod apps;
mod caffeine;
mod cover;
mod dock;
mod greet;
mod greetd;
mod icons;
mod ipc;
mod lock;
mod media;
mod menu;
mod motion;
mod monitors;
mod notify;
mod osd;
mod pam;
mod quick;
mod sessions;
mod settings;
mod sources;
mod status;
mod style;
mod stylepack;
mod text;
mod theme;
mod widgets;

use std::sync::Arc;
use std::time::{Duration, Instant};

use smithay_client_toolkit::compositor::{CompositorHandler, CompositorState, Region};
use smithay_client_toolkit::output::{OutputHandler, OutputState};
use smithay_client_toolkit::reexports::calloop::channel::{self, Channel};
use smithay_client_toolkit::reexports::calloop::timer::{TimeoutAction, Timer};
use smithay_client_toolkit::reexports::calloop::generic::Generic;
use smithay_client_toolkit::reexports::calloop::{EventLoop, Interest, LoopHandle, Mode, PostAction, RegistrationToken};
use smithay_client_toolkit::reexports::calloop_wayland_source::WaylandSource;
use smithay_client_toolkit::reexports::client::globals::registry_queue_init;
use smithay_client_toolkit::reexports::client::protocol::{wl_keyboard, wl_output, wl_pointer, wl_seat, wl_shm, wl_surface};
use smithay_client_toolkit::reexports::client::{Connection, QueueHandle};
use smithay_client_toolkit::registry::{ProvidesRegistryState, RegistryState};
use smithay_client_toolkit::seat::pointer::{
    CursorIcon, PointerData, PointerEvent, PointerEventKind, PointerHandler, ThemeSpec, ThemedPointer,
};
use smithay_client_toolkit::seat::keyboard::{KeyEvent, KeyboardHandler, Keysym, Modifiers};
use smithay_client_toolkit::seat::{Capability, SeatHandler, SeatState};
use smithay_client_toolkit::shell::wlr_layer::{
    Anchor, KeyboardInteractivity, Layer, LayerShell, LayerShellHandler, LayerSurface, LayerSurfaceConfigure,
};
use smithay_client_toolkit::reexports::protocols::xdg::shell::client::xdg_positioner;
use smithay_client_toolkit::shell::xdg::popup::{Popup, PopupConfigure, PopupHandler};
use smithay_client_toolkit::shell::xdg::window::{Window, WindowConfigure, WindowHandler};
use smithay_client_toolkit::shell::xdg::{XdgPositioner, XdgShell};
use smithay_client_toolkit::shell::WaylandSurface;
use smithay_client_toolkit::shm::slot::SlotPool;
use smithay_client_toolkit::shm::{Shm, ShmHandler};
use smithay_client_toolkit::{
    delegate_compositor, delegate_layer, delegate_output, delegate_pointer, delegate_registry, delegate_seat,
    delegate_keyboard, delegate_shm, delegate_xdg_popup, delegate_xdg_shell, registry_handlers,
};
use tiny_skia::{Pixmap, PixmapMut};
use tracing::{debug, info, warn};

use crate::appgrid::{AppGrid, Outcome, Prepared};
use crate::dock::{Dock, MenuAction, Side};
use crate::icons::IconCache;
use crate::menu::Menu;
use crate::status::Status;

/// How long the slide in/out takes.
const ANIM: Duration = Duration::from_millis(160);
/// How long the dock stays after the pointer leaves it.
/// Width of the invisible strip at the screen edge that reveals the hidden dock.
const TRIGGER_W: i32 = 2;
/// The hidden top bar's strip along the top edge that brings it back.
const BAR_TRIGGER_H: i32 = 2;

const BTN_LEFT: u32 = 0x110;
const BTN_RIGHT: u32 = 0x111;
const BTN_MIDDLE: u32 = 0x112;

struct Shell {
    registry: RegistryState,
    seat: SeatState,
    outputs: OutputState,
    shm: Shm,
    compositor: CompositorState,
    layer: LayerSurface,
    pool: SlotPool,
    pointer: Option<ThemedPointer<PointerData>>,
    wl_seat: Option<wl_seat::WlSeat>,
    xdg_shell: XdgShell,
    /// The open right-click menu, if any.
    menu: Option<Menu>,

    layer_shell: LayerShell,
    /// Pending "apply the saved monitor layout" (debounced output hotplug).
    monitor_timer: Option<RegistrationToken>,
    keyboard: Option<wl_keyboard::WlKeyboard>,
    /// The app grid while it is open.
    app_grid: Option<AppGrid>,
    /// What niri knows of the dock's icons.
    window_places: String,
    /// The app grid's apps, layout, icons and names, prepared on a worker thread so opening is
    /// instant. Refreshed in the background after each use.
    grid_data: Option<Arc<Prepared>>,
    tidying: bool,
    grid_worker: std::sync::mpsc::Sender<u32>,

    // Top status widgets.
    status: Status,
    status_layer: LayerSurface,
    status_width: u32,
    status_configured: bool,
    /// Windows and workspaces, to know when one reaches under the top bar (cover.rs).
    cover: cover::Cover,
    /// The top bar hiding like the dock while a window is under its pills (`update_bar`): how far
    /// it's shown (0..1), where it's going, the slide's last step and timer, the hide timer.
    bar_shown: f32,
    bar_want: bool,
    bar_tick: Option<Instant>,
    bar_anim: Option<RegistrationToken>,
    bar_hide_timer: Option<RegistrationToken>,
    /// The output the top bar is on (its surface's enter event), for when niri chose it.
    bar_output: Option<String>,
    qh: QueueHandle<Shell>,
    handle: LoopHandle<'static, Shell>,

    configured: bool,
    width: u32,
    height: u32,
    scale: u32,

    dock: Dock,
    /// 0 = hidden, 1 = shown.
    shown: f32,
    want_shown: bool,
    last_tick: Option<Instant>,
    frame_pending: bool,
    hover: Option<usize>,
    /// Pointer position over the dock surface, to keep the hover right when items change.
    pointer_pos: Option<(f64, f64)>,
    /// Connector the dock and top bar are on (the main display); `None` = niri's choice.
    placed_on: Option<String>,
    /// Whether the dock and the top bar are on their display yet. Until then they draw nothing:
    /// at login they come up once, where they belong (niri keeps the screens dark meanwhile).
    placed: bool,
    hide_timer: Option<RegistrationToken>,
    /// Input region currently set: true = whole panel, false = edge strip.
    input_is_panel: Option<bool>,
    /// `LNOME_DOCK_AUTOHIDE=0` keeps the dock always shown (until the settings app has a switch).
    autohide: bool,
    /// The timers of the recording's time and of the CPU, RAM and disk numbers are running.
    rec_ticking: bool,
    stats_ticking: bool,
    /// ~/.config/lnome/settings.ini, reloaded when it changes.
    settings: settings::Settings,
    /// Quick settings / power menu (from the status pill).
    quick: quick::Quick,
    /// Notifications (lnome-notifyd's state), their pop-ups, and the list (from the clock/bell).
    notes: notify::Notes,
    toasts: notify::Toasts,
    toast_timer: Option<RegistrationToken>,
    center: notify::Center,
    note_icons: IconCache,
    /// The small pop-up (volume, Caps Lock…), and what it last knew of things.
    osd: osd::Osd,
    osd_timer: Option<RegistrationToken>,
    osd_seen: OsdSeen,
    /// What's playing: the pill in the left corner, its panel, the notification menu's right side.
    media: media::Media,
    /// The top bar's last frame, for drawing only the pill's small visualiser again.
    bar_still: Option<Pixmap>,
    /// That visualiser's frame niri hasn't asked for the next of yet, since when.
    bars_waiting: Option<Instant>,
    /// Nobody can see the top bar (the screen is off or locked, a window is full screen): the small
    /// visualiser waits.
    bars_unseen: bool,
    /// Once a second while a player is open: how far the song is.
    media_clock: Option<RegistrationToken>,
    /// Every frame while a record turns or a long name slides where it can be seen.
    media_tick: Option<RegistrationToken>,
    /// The wheel turned over the pill, up or down, just now: the volume that comes back is shown.
    media_wheel: Option<(bool, Instant)>,
    /// The program that shows the desktop's widgets, while there are any.
    widgets: widgets::Widgets,
}

/// What the small pop-ups compare new values with: the first value of anything isn't news.
#[derive(Default)]
struct OsdSeen {
    locks: Option<(bool, bool)>,
    muted: Option<bool>,
    output: Option<(String, String)>,
    brightness: Option<f32>,
    /// The screen's brightness before it was dimmed for nobody being there.
    undimmed: Option<f32>,
    keyboard_light: Option<f32>,
    net: Option<String>,
    power_mode: Option<String>,
}

fn main() -> anyhow::Result<()> {
    // Before any thread exists: setlocale isn't thread-safe.
    sources::init_time_locale();

    // Pictures (covers, a menu as large as the screen) go back to the system as soon as they're
    // dropped. Left alone, the C library would raise this limit to the largest one it has seen, and
    // keep their memory between smaller pieces that are still in use.
    // SAFETY: a plain call into the C library.
    unsafe { libc::mallopt(libc::M_MMAP_THRESHOLD, 512 * 1024) };

    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env()
                .unwrap_or_else(|_| "lnome_shell=info".into()),
        )
        .init();

    // Dev helper: `lnome-shell --icon NAME [SIZE]` resolves and renders one icon to /tmp-ish path.
    let args: Vec<String> = std::env::args().collect();
    // `--monitor-plan`: print what the saved monitor layout would change, without applying it.
    if args.get(1).map(String::as_str) == Some("--monitor-plan") {
        monitors::apply_saved_layout(true);
        return Ok(());
    }
    // The lock screen, as its own process (`lnome-lock` runs `lnome-shell --lock -f`).
    if args.get(1).map(String::as_str) == Some("--lock") {
        let daemonize = args.iter().any(|a| a == "-f" || a == "--daemonize");
        return lock::run(daemonize);
    }
    // The login screen, started by greetd (resources/greeter).
    if args.get(1).map(String::as_str) == Some("--greet") {
        if args.iter().any(|a| a == "--check") {
            return Ok(()); // for the installer: yes, this lnome-shell has a login screen
        }
        return greet::run();
    }
    // Dev check of the PAM setup: reads a password from stdin, prints whether it's right.
    if args.get(1).map(String::as_str) == Some("--check-password") {
        let mut pw = String::new();
        // Don't echo the password on a terminal.
        // SAFETY: termios calls on stdin; the old settings are restored right after.
        let old = unsafe {
            let mut t: libc::termios = std::mem::zeroed();
            (libc::tcgetattr(0, &mut t) == 0).then(|| {
                let mut quiet = t;
                quiet.c_lflag &= !libc::ECHO;
                libc::tcsetattr(0, libc::TCSANOW, &quiet);
                eprint!("Password: ");
                t
            })
        };
        std::io::stdin().read_line(&mut pw)?;
        if let Some(t) = old {
            unsafe { libc::tcsetattr(0, libc::TCSANOW, &t) };
            eprintln!();
        }
        let pw = pw.trim_end_matches('\n').as_bytes().to_vec();
        match pam::authenticate(pw) {
            Ok(()) => println!("ok (PAM service {})", pam::service()),
            Err(e) => println!("rejected: {e} (PAM service {})", pam::service()),
        }
        return Ok(());
    }
    // Client mode: open/close the notification list (tests, shortcuts).
    if args.get(1).map(String::as_str) == Some("--toggle-notifications") {
        let mut sock = std::os::unix::net::UnixStream::connect(control_socket_path())?;
        std::io::Write::write_all(&mut sock, b"toggle-notifications\n")?;
        return Ok(());
    }
    // Client mode: open/close the now-playing pill's panel (tests, shortcuts).
    if args.get(1).map(String::as_str) == Some("--toggle-player") {
        let mut sock = std::os::unix::net::UnixStream::connect(control_socket_path())?;
        std::io::Write::write_all(&mut sock, b"toggle-player\n")?;
        return Ok(());
    }
    // Client mode: ask the running shell to open/close the app grid (Super+D).
    // Client mode: open/close quick settings (keyboard shortcuts, tests).
    // `--toggle-quick wifi|bluetooth|output|profile|caffeine|power` also opens that submenu (tests).
    if args.get(1).map(String::as_str) == Some("--toggle-quick") {
        let mut sock = std::os::unix::net::UnixStream::connect(control_socket_path())?;
        let sub = args.get(2).map_or(String::new(), |s| format!(" {s}"));
        std::io::Write::write_all(&mut sock, format!("toggle-quick{sub}\n").as_bytes())?;
        return Ok(());
    }
    // A small pop-up, from a script: `--osd KIND ICON TEXT` ("custom" is always a KIND);
    // `--osd-sample KIND` shows what one looks like.
    if let Some(cmd @ ("--osd" | "--osd-sample")) = args.get(1).map(String::as_str) {
        let mut sock = std::os::unix::net::UnixStream::connect(control_socket_path())?;
        let line = args[2..].join(" ").replace('\n', " ");
        std::io::Write::write_all(&mut sock, format!("{} {line}\n", &cmd[2..]).as_bytes())?;
        return Ok(());
    }
    if args.get(1).map(String::as_str) == Some("--toggle-apps") {
        let mut sock = std::os::unix::net::UnixStream::connect(control_socket_path())?;
        std::io::Write::write_all(&mut sock, b"toggle-apps\n")?;
        return Ok(());
    }
    // Switch between floating and tiling windows (Super+Shift+T).
    if args.get(1).map(String::as_str) == Some("--toggle-tiling") {
        let mut sock = std::os::unix::net::UnixStream::connect(control_socket_path())?;
        std::io::Write::write_all(&mut sock, b"toggle-tiling\n")?;
        return Ok(());
    }
    if args.get(1).map(String::as_str) == Some("--icon") {
        let name = args.get(2).map(String::as_str).unwrap_or("application-x-executable");
        let size = args.get(3).and_then(|s| s.parse().ok()).unwrap_or(48);
        let mut icons = icons::IconCache::new();
        println!("path: {:?}", icons.find_path(name, size));
        let out = std::env::var("LNOME_ICON_OUT").unwrap_or_else(|_| "icon.png".into());
        match icons.get(name, size) {
            Some(pm) => {
                pm.save_png(&out)?;
                println!("rendered to {out}");
            }
            None => println!("not found / not loadable"),
        }
        return Ok(());
    }

    text::load_fonts_early();
    let conn = Connection::connect_to_env()?;

    // At login niri answers only once the graphics card is set up: whatever doesn't need it is
    // done before the first question.
    let mut dock = Dock::new();
    {
        let s = settings::Settings::load();
        dock.side = s.dock_side;
        dock.icon_size = s.dock_icon_size;
    }
    // LNOME_SHELL_SAFE=1 (set by lnome-shell-run after a crash): start with the default settings,
    // in case one of them caused it. The next change in lnome Settings loads settings.ini again.
    let initial = if std::env::var("LNOME_SHELL_SAFE").is_ok_and(|v| v == "1") {
        info!("started after a crash: using default settings until settings.ini changes");
        settings::Settings::parse("")
    } else {
        settings::Settings::load()
    };
    theme::set(theme::load(&initial.theme));
    style::set(initial.style);
    motion::set(initial.motion);
    let status = Status::new();
    let (toasts, center, osd) = (notify::Toasts::new(), notify::Center::new(), osd::Osd::new());
    let note_icons = IconCache::new();
    let autohide = dock_autohide(&initial);
    let (_, _) = (text::cached("0", 13., [255; 4], true, 1.), sources::local_time("%H:%M"));

    let (globals, queue) = registry_queue_init::<Shell>(&conn)?;
    let qh = queue.handle();

    let mut event_loop: EventLoop<'static, Shell> = EventLoop::try_new()?;
    let handle = event_loop.handle();
    WaylandSource::new(conn.clone(), queue)
        .insert(handle.clone())
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    let (tx, rx): (_, Channel<niri_ipc::Event>) = channel::channel();
    ipc::spawn_event_thread(tx)?;
    handle
        .insert_source(rx, |event, _, shell: &mut Shell| {
            if let channel::Event::Msg(ev) = event {
                let cover_changed = shell.cover.on_event(&ev);
                shell.osd_event(&ev);
                if shell.status.on_event(&ev) {
                    shell.draw_status();
                }
                shell.tick_recording();
                if cover_changed {
                    shell.update_bar();
                }
                if shell.dock.on_event(ev) {
                    shell.hover = shell.pointer_pos.and_then(|(x, y)| shell.dock.hit((shell.width, shell.height), x, y));
                    shell.input_is_panel = None; // panel height may have changed
                    shell.redraw_if_visible();
                }
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    let compositor = CompositorState::bind(&globals, &qh)?;
    let layer_shell = LayerShell::bind(&globals, &qh)?;
    let shm = Shm::bind(&globals, &qh)?;
    let xdg_shell = XdgShell::bind(&globals, &qh)?;

    // On whichever output niri picks for now; moved to the main display once the outputs are
    // known (see `place_on`).
    let layer = dock_layer(&layer_shell, &compositor, &qh, None, &dock);
    // Quick settings: state reads and changes run on a worker thread.
    let (quick_tx, quick_rx) = channel::channel::<quick::Reply>();
    handle
        .insert_source(quick_rx, |event, _, shell: &mut Shell| {
            if let channel::Event::Msg(reply) = event {
                if shell.quick.on_reply(reply) {
                    shell.draw_quick();
                }
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;
    let quick = quick::Quick::new(quick::spawn_worker(quick_tx));
    // Notifications: lnome-notifyd's state, on a reader thread.
    let (notes_tx, notes_rx) = channel::channel::<Option<notify::Snapshot>>();
    let notes = notify::Notes::new(notify::spawn_client(notes_tx));
    let (media_tx, media_rx) = channel::channel::<media::Event>();
    let media = media::Media::new(media_tx, initial.nowplaying.clone());
    let status_layer = status_layer(&layer_shell, &compositor, &qh, None, reserve_top(&initial));

    let pool = SlotPool::new((dock.thickness() * 1080 * 4) as usize, &shm)?;

    // App grid worker: prepares icons and names off the main thread.
    let (grid_worker, grid_requests) = std::sync::mpsc::channel::<u32>();
    let (grid_tx, grid_rx) = channel::channel::<Arc<Prepared>>();
    std::thread::Builder::new().name("app-grid".into()).spawn(move || {
        let mut prev: Option<Arc<Prepared>> = None;
        while let Ok(mut scale) = grid_requests.recv() {
            // Only the latest request matters.
            while let Ok(s) = grid_requests.try_recv() {
                scale = s;
            }
            let t = Instant::now();
            // A fresh icon cache each time: icons of known apps come from `prev`, so the cache
            // would only keep a second copy of them.
            let data = Arc::new(appgrid::prepare(scale, prev.as_deref(), &mut IconCache::new()));
            debug!("app grid prepared in {:?}", t.elapsed());
            prev = Some(data.clone());
            if grid_tx.send(data).is_err() {
                break;
            }
        }
    })?;
    handle
        .insert_source(grid_rx, |event, _, shell: &mut Shell| {
            if let channel::Event::Msg(data) = event {
                shell.grid_data = Some(data);
                shell.tidy_soon();
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    let mut shell = Shell {
        registry: RegistryState::new(&globals),
        seat: SeatState::new(&globals, &qh),
        outputs: OutputState::new(&globals, &qh),
        shm,
        compositor,
        layer,
        pool,
        pointer: None,
        wl_seat: None,
        xdg_shell,
        menu: None,
        layer_shell,
        monitor_timer: None,
        keyboard: None,
        app_grid: None,
        window_places: String::new(),
        grid_data: None,
        tidying: false,
        grid_worker,
        status,
        status_layer,
        status_width: 0,
        status_configured: false,
        cover: cover::Cover::default(),
        bar_shown: 1.,
        bar_want: true,
        bar_tick: None,
        bar_anim: None,
        bar_hide_timer: None,
        bar_output: None,
        qh: qh.clone(),
        handle,
        configured: false,
        width: dock.thickness(),
        height: 0,
        scale: 1,
        dock,
        shown: 0.,
        want_shown: false,
        last_tick: None,
        frame_pending: false,
        hover: None,
        pointer_pos: None,
        placed_on: None,
        placed: false,
        hide_timer: None,
        input_is_panel: None,
        autohide,
        settings: initial.clone(),
        quick,
        notes,
        toasts,
        toast_timer: None,
        center,
        note_icons,
        osd,
        osd_timer: None,
        osd_seen: OsdSeen::default(),
        media,
        bar_still: None,
        bars_waiting: None,
        bars_unseen: false,
        media_clock: None,
        media_tick: None,
        media_wheel: None,
        widgets: widgets::Widgets::default(),
        rec_ticking: false,
        stats_ticking: false,
    };
    shell
        .handle
        .insert_source(media_rx, |event, _, shell: &mut Shell| {
            if let channel::Event::Msg(event) = event {
                shell.on_media(event);
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;
    shell
        .handle
        .insert_source(notes_rx, |event, _, shell: &mut Shell| {
            if let channel::Event::Msg(snap) = event {
                shell.on_notes(snap);
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;
    shell.dock.show_dots = initial.dock_running_dots;
    shell.quick.set_nightlight(initial.nightlight);
    shell.status.cfg = initial;
    shell.media_settings();
    if !shell.autohide {
        shell.want_shown = true;
        shell.shown = 1.;
    }

    // Status widget data: volume and network watchers, battery and clock timers.
    let (utx, urx) = channel::channel();
    sources::spawn_sound_watcher(utx.clone());
    sources::spawn_network_watcher(utx.clone());
    sources::spawn_light_watcher(utx.clone());
    sources::spawn_power_watcher(utx);
    shell
        .handle
        .insert_source(urx, |event, _, shell: &mut Shell| {
            if let channel::Event::Msg(update) = event {
                shell.osd_update(&update);
                if let sources::Update::PowerMode(mode) = &update {
                    if shell.quick.set_kernel_profile(mode) {
                        shell.draw_quick();
                    }
                }
                if shell.status.on_update(update) {
                    shell.draw_status();
                    shell.quick.set_volume(shell.status.volume());
                    shell.draw_quick();
                }
            }
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;
    let (_, secs) = sources::local_time("%S");
    shell
        .handle
        .insert_source(Timer::from_duration(Duration::from_secs(secs as u64)), |_, _, shell: &mut Shell| {
            shell.draw_status();
            let (_, secs) = sources::local_time("%S");
            let next = if shell.settings.clock_seconds && shell.settings.topbar { 1 } else { secs };
            TimeoutAction::ToDuration(Duration::from_secs(next as u64))
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;
    shell.tick_stats();
    shell
        .handle
        .insert_source(Timer::from_duration(Duration::from_secs(30)), |_, _, shell: &mut Shell| {
            if shell.status.refresh_battery() {
                shell.draw_status();
            }
            TimeoutAction::ToDuration(Duration::from_secs(30))
        })
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    // Restore the saved tiling mode (niri starts in floating mode).
    if quick::saved_tiling() {
        quick::send_tiling(true);
    }

    // Control socket for `lnome-shell --toggle-apps`.
    let path = control_socket_path();
    let _ = std::fs::remove_file(&path);
    let listener = std::os::unix::net::UnixListener::bind(&path)?;
    listener.set_nonblocking(true)?;
    shell
        .handle
        .insert_source(
            Generic::new(listener, Interest::READ, Mode::Level),
            |_, listener, shell: &mut Shell| {
                while let Ok((stream, _)) = listener.accept() {
                    let mut line = String::new();
                    let _ = stream.set_nonblocking(false);
                    let _ = stream.set_read_timeout(Some(Duration::from_millis(200)));
                    let _ = std::io::BufRead::read_line(&mut std::io::BufReader::new(stream), &mut line);
                    match line.trim() {
                        "toggle-apps" => shell.toggle_app_grid(),
                        "toggle-tiling" => {
                            shell.quick.toggle_tiling();
                            if shell.quick.is_open() {
                                shell.draw_quick();
                            }
                        }
                        "toggle-quick" => shell.toggle_quick(None),
                        "toggle-player" => shell.toggle_player(None),
                        "toggle-notifications" => {
                            let which = if shell.settings.notify_pill { status::Seg::Notify } else { status::Seg::Clock };
                            shell.toggle_center(None, which);
                        }
                        cmd if cmd.starts_with("toggle-quick ") => {
                            if !shell.quick.is_open() {
                                shell.toggle_quick(None);
                            }
                            shell.quick.open_sub(&cmd["toggle-quick ".len()..]);
                            shell.draw_quick();
                        }
                        cmd if cmd.starts_with("osd ") => match osd::Msg::parse(&cmd["osd ".len()..]) {
                            Some(msg) => {
                                if msg.kind == osd::Kind::Charger && shell.status.refresh_battery() {
                                    shell.draw_status();
                                }
                                shell.show_osd(msg);
                            }
                            None => warn!("not a pop-up: {cmd:?}"),
                        },
                        cmd if cmd.starts_with("osd-sample ") => {
                            if let Some(kind) = osd::Kind::from_id(&cmd["osd-sample ".len()..]) {
                                shell.show_osd(kind.sample());
                            }
                        }
                        other => warn!("unknown control command {other:?}"),
                    }
                }
                Ok(PostAction::Continue)
            },
        )
        .map_err(|e| anyhow::anyhow!("{e}"))?;

    // GNOME Settings → Displays saves ~/.config/lnome/monitors.xml (via the compositor); a new
    // main display there moves the dock and top bar.
    if let Some(dir) = lnome_monitors::lnome_file().parent() {
        let _ = std::fs::create_dir_all(dir);
        match watch_dir(dir) {
            Ok(file) => {
                let _ = shell.handle.insert_source(
                    Generic::new(file, Interest::READ, Mode::Level),
                    |_, file, shell: &mut Shell| {
                        let mut buf = [0u8; 4096];
                        let (mut monitors, mut settings, mut widgets) = (false, false, false);
                        while let Ok(n) = std::io::Read::read(&mut &**file, &mut buf) {
                            if n == 0 {
                                break;
                            }
                            monitors |= buf[..n].windows(12).any(|w| w == b"monitors.xml");
                            settings |= buf[..n].windows(12).any(|w| w == b"settings.ini");
                            widgets |= buf[..n].windows(11).any(|w| w == b"widgets.ini");
                        }
                        if monitors {
                            shell.schedule_monitor_layout();
                        }
                        if settings {
                            shell.reload_settings();
                        }
                        if widgets {
                            shell.update_widgets();
                        }
                        Ok(PostAction::Continue)
                    },
                );
            }
            Err(err) => warn!("cannot watch {dir:?}: {err}"),
        }
    }

    // Apps installed or removed: the dock's names and icons, and the app grid, at once (not at the
    // next login, or the second opening of the grid).
    let (apps_tx, apps_rx) = channel::channel::<()>();
    crate::apps::spawn_watcher(apps_tx);
    let _ = shell.handle.insert_source(apps_rx, |event, _, shell: &mut Shell| {
        if let channel::Event::Msg(()) = event {
            debug!("apps changed: reloading");
            shell.dock.reload_apps();
            shell.redraw_if_visible();
            let _ = shell.grid_worker.send(shell.scale);
        }
    });

    // Prepare the app grid a little after login, so the first Super+D is instant too.
    let _ = shell.handle.insert_source(Timer::from_duration(Duration::from_secs(3)), |_, _, shell: &mut Shell| {
        let _ = shell.grid_worker.send(shell.scale);
        TimeoutAction::Drop
    });

    info!("lnome-shell running");
    loop {
        event_loop.dispatch(None, &mut shell)?;
    }
}

/// inotify on `dir` for files written or renamed into it.
fn watch_dir(dir: &std::path::Path) -> std::io::Result<std::fs::File> {
    use std::os::fd::FromRawFd;
    use std::os::unix::ffi::OsStrExt;
    let path = std::ffi::CString::new(dir.as_os_str().as_bytes())?;
    // SAFETY: plain syscalls; the fd is owned by the returned File.
    unsafe {
        let fd = libc::inotify_init1(libc::IN_NONBLOCK | libc::IN_CLOEXEC);
        if fd < 0 {
            return Err(std::io::Error::last_os_error());
        }
        let file = std::fs::File::from_raw_fd(fd);
        if libc::inotify_add_watch(fd, path.as_ptr(), libc::IN_CLOSE_WRITE | libc::IN_MOVED_TO) < 0 {
            return Err(std::io::Error::last_os_error());
        }
        Ok(file)
    }
}

/// `LNOME_DOCK_AUTOHIDE=0|1` overrides the setting (for testing).
fn dock_autohide(s: &settings::Settings) -> bool {
    std::env::var("LNOME_DOCK_AUTOHIDE").map_or(s.dock_autohide, |v| v != "0")
}

/// Whether the top bar's strip is kept free of windows (`LNOME_WIDGETS_RESERVE=0` overrides).
fn reserve_top(s: &settings::Settings) -> bool {
    s.topbar && s.topbar_reserve && std::env::var("LNOME_WIDGETS_RESERVE").map_or(true, |v| v != "0")
}

fn dock_layer(
    layer_shell: &LayerShell,
    compositor: &CompositorState,
    qh: &QueueHandle<Shell>,
    output: Option<&wl_output::WlOutput>,
    dock: &Dock,
) -> LayerSurface {
    let surface = compositor.create_surface(qh);
    let layer = layer_shell.create_layer_surface(qh, surface, Layer::Top, Some("lnome-dock"), output);
    dock_edge(&layer, dock);
    layer.set_exclusive_zone(0); // auto-hiding: windows go under it
    layer.set_keyboard_interactivity(KeyboardInteractivity::None);
    layer.commit();
    layer
}

/// Puts the dock's surface along its edge of the screen.
fn dock_edge(layer: &LayerSurface, dock: &Dock) {
    let (anchor, w, h) = match dock.side {
        Side::Left => (Anchor::LEFT | Anchor::TOP | Anchor::BOTTOM, dock.thickness(), 0),
        Side::Right => (Anchor::RIGHT | Anchor::TOP | Anchor::BOTTOM, dock.thickness(), 0),
        Side::Bottom => (Anchor::BOTTOM | Anchor::LEFT | Anchor::RIGHT, 0, dock.thickness()),
    };
    layer.set_anchor(anchor);
    layer.set_size(w, h);
}

fn status_layer(
    layer_shell: &LayerShell,
    compositor: &CompositorState,
    qh: &QueueHandle<Shell>,
    output: Option<&wl_output::WlOutput>,
    reserve: bool,
) -> LayerSurface {
    let surface = compositor.create_surface(qh);
    let layer = layer_shell.create_layer_surface(qh, surface, Layer::Top, Some("lnome-status"), output);
    layer.set_anchor(Anchor::TOP | Anchor::LEFT | Anchor::RIGHT);
    layer.set_size(0, status::STRIP_H);
    layer.set_exclusive_zone(if reserve { status::STRIP_H as i32 } else { 0 });
    layer.set_keyboard_interactivity(KeyboardInteractivity::None);
    layer.commit();
    layer
}

/// `r` (logical) of a surface is new.
fn damage(surface: &wl_surface::WlSurface, scale: u32, r: tiny_skia::Rect) {
    let (s, pad) = (scale as i32, 2);
    let (x, y) = (r.left().floor() as i32 - pad, r.top().floor() as i32 - pad);
    surface.damage_buffer(x * s, y * s, (r.width().ceil() as i32 + 2 * pad + 1) * s, (r.height().ceil() as i32 + 2 * pad + 1) * s);
}

/// `$XDG_RUNTIME_DIR/lnome-shell-<wayland display>.sock`
fn control_socket_path() -> std::path::PathBuf {
    let dir = std::env::var_os("XDG_RUNTIME_DIR").unwrap_or_else(|| "/tmp".into());
    let display = std::env::var("WAYLAND_DISPLAY").unwrap_or_else(|_| "wayland-0".into());
    std::path::Path::new(&dir).join(format!("lnome-shell-{display}.sock"))
}

impl Shell {
    fn schedule_monitor_layout(&mut self) {
        if std::env::var_os("LNOME_MONITOR_LAYOUT").is_some_and(|v| v == "0") {
            if !self.placed {
                self.place_on(None, true);
            }
            return;
        }
        if let Some(t) = self.monitor_timer.take() {
            self.handle.remove(t);
        }
        // At login the outputs are all there at once: no need to wait for more.
        let wait = if self.placed { Duration::from_secs(1) } else { Duration::ZERO };
        self.monitor_timer = self
            .handle
            .insert_source(Timer::from_duration(wait), |_, _, shell: &mut Shell| {
                shell.monitor_timer = None;
                let main = monitors::apply_saved_layout(false);
                let first = !shell.placed;
                shell.place_on(main, first);
                TimeoutAction::Drop
            })
            .ok();
    }

    /// Puts the dock and top bar on the output named `name` (like GNOME, they live on the main
    /// display only), re-creating them if they're elsewhere. `None`: let niri choose.
    fn place_on(&mut self, name: Option<String>, force: bool) {
        if name == self.placed_on && !force {
            return;
        }
        let output = match &name {
            Some(n) => {
                let found = self
                    .outputs
                    .outputs()
                    .find(|o| self.outputs.info(o).and_then(|i| i.name).as_deref() == Some(n.as_str()));
                if found.is_none() && self.placed {
                    debug!("main display {n} not announced yet");
                    return; // try again on the next output event
                }
                found
            }
            None => None,
        };
        let name = name.filter(|_| output.is_some()); // not there (yet): niri's choice, and look again
        info!("dock and top bar on {}", name.as_deref().unwrap_or("niri's choice"));
        self.menu = None;
        self.layer = dock_layer(&self.layer_shell, &self.compositor, &self.qh, output.as_ref(), &self.dock);
        self.status_layer =
            status_layer(&self.layer_shell, &self.compositor, &self.qh, output.as_ref(), reserve_top(&self.settings));
        self.configured = false;
        self.status_configured = false;
        self.input_is_panel = None;
        self.frame_pending = false;
        self.hover = None;
        self.pointer_pos = None;
        self.placed_on = name;
        self.placed = true;
        self.bars_waiting = None;
        self.bars_unseen = false;
        self.update_widgets();
    }

    fn toggle_app_grid(&mut self) {
        if self.app_grid.is_some() {
            self.close_app_grid(); // dropping it destroys the surface
            return;
        }
        self.menu = None;
        let layer = self.layer_shell.create_layer_surface(
            &self.qh,
            self.compositor.create_surface(&self.qh),
            Layer::Overlay,
            Some("lnome-apps"),
            None,
        );
        layer.set_anchor(Anchor::TOP | Anchor::BOTTOM | Anchor::LEFT | Anchor::RIGHT);
        layer.set_size(0, 0);
        layer.set_exclusive_zone(-1); // cover the whole screen, including the status strip
        layer.set_keyboard_interactivity(KeyboardInteractivity::Exclusive);
        layer.commit();
        let data = match &self.grid_data {
            Some(d) if d.scale == self.scale => d.clone(),
            // Not prepared yet (just after login): do it here, once.
            _ => {
                let d = Arc::new(appgrid::prepare(self.scale, None, &mut IconCache::new()));
                self.grid_data = Some(d.clone());
                d
            }
        };
        self.app_grid = Some(AppGrid::new(layer, data));
    }

    /// Gives the memory of what was just shown back to the system, once it's gone for good: pictures
    /// as large as the screen, which the C library would keep for later.
    fn tidy_soon(&mut self) {
        if self.tidying {
            return;
        }
        self.tidying = self
            .handle
            .insert_source(Timer::from_duration(Duration::from_secs(2)), |_, _, shell: &mut Shell| {
                shell.tidying = false;
                // SAFETY: a plain call into the C library, which locks for itself.
                unsafe { libc::malloc_trim(0) };
                TimeoutAction::Drop
            })
            .is_ok();
    }

    /// Closes the grid and refreshes its data in the background (new apps, changed layout).
    fn close_app_grid(&mut self) {
        if self.app_grid.is_some() {
            // Its right-click menu is a child of the grid's surface: gone first.
            self.menu = None;
        }
        if let Some(mut grid) = self.app_grid.take() {
            grid.finish();
            if grid.edited() {
                // Arranged: show it like that next time (it's being saved; a later refresh reads it).
                self.grid_data = Some(grid.data());
            } else {
                let _ = self.grid_worker.send(self.scale);
            }
        }
    }

    /// Sends the grid's frame to the compositor, at most once per display refresh.
    fn present_app_grid(&mut self) {
        let Some(grid) = &mut self.app_grid else { return };
        if !grid.configured {
            return;
        }
        if grid.frame_pending {
            grid.needs_present = true;
            return;
        }
        grid.needs_present = false;
        let scale = grid.scale();
        grid.slide_on();
        let mut pool = grid.pool.take();
        let Some(pm) = grid.frame() else { return };
        let (pw, ph) = (pm.width() as i32, pm.height() as i32);
        // A pool never shrinks, so this one, as large as the screen, goes when the grid closes.
        if pool.is_none() {
            pool = SlotPool::new((pw * ph * 4) as usize, &self.shm).ok();
        }
        let Some(mut pool) = pool else { return };
        // ABGR8888 is tiny-skia's RGBA byte order: a plain copy.
        let Ok((buffer, canvas)) = pool.create_buffer(pw, ph, pw * 4, wl_shm::Format::Abgr8888) else {
            return;
        };
        // The pool rounds buffers up (to 64 bytes), so the canvas can be longer than the image.
        canvas[..pm.data().len()].copy_from_slice(pm.data());
        let surface = grid.layer.wl_surface().clone();
        surface.set_buffer_scale(scale as i32);
        for r in grid.take_damage() {
            surface.damage_buffer(r.x(), r.y(), r.width() as i32, r.height() as i32);
        }
        let _ = buffer.attach_to(&surface);
        surface.frame(&self.qh, surface.clone());
        grid.frame_pending = true;
        grid.layer.commit();
        grid.pool = Some(pool);
    }

    fn grid_outcome(&mut self, outcome: Outcome) {
        match outcome {
            Outcome::Nothing => {}
            Outcome::Redraw => self.present_app_grid(),
            Outcome::Close => self.close_app_grid(),
            Outcome::Launch(command) => {
                self.close_app_grid();
                info!("launching: {command}");
                ipc::action(niri_ipc::Action::SpawnSh { command });
            }
        }
    }

    fn set_wanted(&mut self, show: bool) {
        if let Some(token) = self.hide_timer.take() {
            self.handle.remove(token);
        }
        if self.want_shown != show {
            self.want_shown = show;
            self.last_tick = Some(Instant::now());
            self.draw();
        }
    }

    /// Whether the top bar hides while a window is under it: lnome Settings → Top Bar, only with
    /// "Keep windows below it" off (else no window gets there).
    fn bar_autohides(&self) -> bool {
        self.settings.topbar && self.settings.topbar_hide && !reserve_top(&self.settings)
    }

    /// Whether a window on the bar's output reaches under one of its pills.
    fn bar_covered(&self) -> bool {
        let output = self.placed_on.clone().or_else(|| self.bar_output.clone());
        self.cover.covers(output.as_deref(), &self.status.pill_rects())
    }

    fn bar_should_hide(&self) -> bool {
        self.bar_autohides()
            && self.status.pointer.is_none()
            && self.quick.open.is_none()
            && self.center.open.is_none()
            && self.media.panel.open.is_none()
            && self.bar_covered()
    }

    /// Hides the top bar (after the dock's hide delay, so a window passing by doesn't flash it)
    /// while a window is under its pills, so they don't sit on its close and minimise buttons; shows
    /// it when the pointer touches the top edge, a pop-up of it opens, or nothing is under it.
    fn update_bar(&mut self) {
        if !self.bar_should_hide() {
            if let Some(token) = self.bar_hide_timer.take() {
                self.handle.remove(token);
            }
            self.set_bar(true);
        } else if self.bar_want && self.bar_hide_timer.is_none() {
            self.bar_hide_timer = self
                .handle
                .insert_source(Timer::from_duration(self.settings.dock_hide_delay), |_, _, shell: &mut Shell| {
                    shell.bar_hide_timer = None;
                    if shell.bar_should_hide() {
                        shell.set_bar(false);
                    }
                    TimeoutAction::Drop
                })
                .ok();
        }
    }

    /// `update_bar` from the event loop, once the caller has finished closing a pop-up.
    fn update_bar_later(&mut self) {
        let _ = self.handle.insert_idle(|shell: &mut Shell| shell.update_bar());
    }

    fn set_bar(&mut self, show: bool) {
        if self.bar_want == show {
            return;
        }
        self.bar_want = show;
        self.bar_tick = Some(Instant::now());
        self.animate_bar();
    }

    /// One step of the top bar's slide (as long as the dock's), then the next in a frame's time.
    fn animate_bar(&mut self) {
        let now = Instant::now();
        let dt = self.bar_tick.map_or(0., |t| (now - t).as_secs_f32());
        self.bar_tick = Some(now);
        let target = if self.bar_want { 1. } else { 0. };
        let step = dt / ANIM.as_secs_f32();
        self.bar_shown = if self.bar_shown < target {
            (self.bar_shown + step).min(target)
        } else {
            (self.bar_shown - step).max(target)
        };
        self.draw_status();
        if self.bar_shown == target {
            self.update_bars();
        }
        if self.bar_shown != target && self.bar_anim.is_none() {
            self.bar_anim = self
                .handle
                .insert_source(Timer::from_duration(Duration::from_millis(16)), |_, _, shell: &mut Shell| {
                    shell.bar_anim = None;
                    shell.animate_bar();
                    TimeoutAction::Drop
                })
                .ok();
        }
    }

    /// Applies a changed settings.ini (lnome Settings writes it on every change).
    /// The recording's elapsed time, next to the clock: every second while there is a recording.
    fn tick_recording(&mut self) {
        if self.rec_ticking || !self.status.recording() {
            return;
        }
        let timer = Timer::from_duration(Duration::from_secs(1));
        let started = self.handle.insert_source(timer, |_, _, shell: &mut Shell| {
            shell.draw_status();
            shell.rec_ticking = shell.status.recording();
            if shell.rec_ticking {
                TimeoutAction::ToDuration(Duration::from_secs(1))
            } else {
                TimeoutAction::Drop
            }
        });
        self.rec_ticking = started.is_ok();
    }

    /// CPU / RAM / disk in the status pill: every two seconds while any is turned on in lnome Settings.
    fn tick_stats(&mut self) {
        if self.stats_ticking || !self.status.wants_stats() {
            return;
        }
        let started = self.handle.insert_source(Timer::immediate(), |_, _, shell: &mut Shell| {
            if shell.status.refresh_stats() {
                shell.draw_status();
                shell.draw_quick();
            }
            // Once more after they're turned off, which takes the numbers away.
            shell.stats_ticking = shell.status.wants_stats();
            if shell.stats_ticking {
                TimeoutAction::ToDuration(Duration::from_secs(2))
            } else {
                TimeoutAction::Drop
            }
        });
        self.stats_ticking = started.is_ok();
    }

    fn reload_settings(&mut self) {
        let new = settings::Settings::load();
        // The theme file itself may have changed (lnome Settings' theme builder saves it, then
        // settings.ini), so it's read again even when settings.ini says the same.
        let theme_changed = theme::set(theme::load(&new.theme));
        if theme_changed {
            info!("theme {:?}", new.theme);
        }
        if new == self.settings {
            if theme_changed {
                self.draw_status();
                self.redraw_if_visible();
                self.draw_quick();
            }
            return;
        }
        info!("settings changed");
        let preview = new.popups.preview(&self.settings.popups);
        style::set(new.style);
        motion::set(new.motion);
        self.settings = new.clone();
        self.dock.show_dots = new.dock_running_dots;
        self.quick.set_nightlight(new.nightlight);
        let moved = (self.dock.side, self.dock.icon_size) != (new.dock_side, new.dock_icon_size);
        if moved {
            (self.dock.side, self.dock.icon_size) = (new.dock_side, new.dock_icon_size);
            self.menu = None;
            self.hover = None;
            self.pointer_pos = None;
            self.dock.pointer = None;
            dock_edge(&self.layer, &self.dock);
            self.layer.commit();
        }
        self.status.cfg = new.clone();
        self.tick_stats();
        self.media_settings();
        let autohide = dock_autohide(&new);
        if autohide != self.autohide {
            self.autohide = autohide;
            if autohide {
                self.schedule_hide();
            } else {
                if let Some(token) = self.hide_timer.take() {
                    self.handle.remove(token);
                }
                self.set_wanted(true);
            }
        }
        self.status_layer.set_exclusive_zone(if reserve_top(&new) { status::STRIP_H as i32 } else { 0 });
        self.status_layer.commit();
        self.draw_status();
        self.update_bar();
        self.input_is_panel = None;
        self.redraw_if_visible();
        if !self.settings.popups.enabled {
            self.osd_gone();
        }
        if let Some(msg) = preview {
            self.osd_now(msg);
        }
        if moved {
            // A look at it where it is now.
            self.set_wanted(true);
            self.draw();
            self.hide_in(self.settings.dock_hide_delay.max(Duration::from_millis(1500)));
        }
    }

    fn schedule_hide(&mut self) {
        self.hide_in(self.settings.dock_hide_delay);
    }

    fn hide_in(&mut self, delay: Duration) {
        if !self.autohide || self.menu.is_some() {
            return;
        }
        if let Some(token) = self.hide_timer.take() {
            self.handle.remove(token);
        }
        let token = self
            .handle
            .insert_source(Timer::from_duration(delay), |_, _, shell: &mut Shell| {
                shell.hide_timer = None;
                shell.set_wanted(false);
                TimeoutAction::Drop
            })
            .ok();
        self.hide_timer = token;
    }

    /// Opens the right-click menu for dock item `index` next to it, grabbing the pointer so a
    /// click anywhere else closes it.
    fn open_menu(&mut self, index: usize, serial: u32) {
        self.menu = None;
        let entries = self.dock.menu_entries(index);
        if entries.is_empty() {
            return;
        }
        let (Some(seat), Ok(positioner)) = (self.wl_seat.clone(), XdgPositioner::new(&self.xdg_shell)) else {
            return;
        };
        let (rows, w, h) = menu::layout(entries, self.scale);
        let cell = self.dock.cell_rect((self.width, self.height), index);
        positioner.set_size(w as i32, h as i32);
        positioner.set_anchor_rect(
            cell.left() as i32,
            cell.top() as i32,
            cell.width().max(1.) as i32,
            cell.height().max(1.) as i32,
        );
        use xdg_positioner::{Anchor as At, ConstraintAdjustment as Fit, Gravity as To};
        let (at, to, offset, fit) = match self.dock.side {
            Side::Left => (At::Right, To::Right, (8, 0), Fit::SlideY | Fit::FlipX),
            Side::Right => (At::Left, To::Left, (-8, 0), Fit::SlideY | Fit::FlipX),
            Side::Bottom => (At::Top, To::Top, (0, -8), Fit::SlideX | Fit::FlipY),
        };
        positioner.set_anchor(at);
        positioner.set_gravity(to);
        positioner.set_offset(offset.0, offset.1);
        positioner.set_constraint_adjustment(fit);
        let surface = self.compositor.create_surface(&self.qh);
        let Ok(popup) = Popup::from_surface(None, &positioner, &self.qh, surface, &self.xdg_shell) else {
            warn!("could not create the menu popup");
            return;
        };
        self.layer.get_popup(popup.xdg_popup());
        popup.xdg_popup().grab(&seat, serial);
        popup.wl_surface().commit();
        self.menu = Some(Menu::new(popup, rows, w, h));
    }

    /// Right-click on an app in the app drawer: open it, or pin it to the dock / unpin it, without
    /// having to start it first. The menu sits next to the app's icon, over the drawer.
    fn open_grid_menu(&mut self, (id, exec, cell): (String, String, tiny_skia::Rect), serial: u32) {
        self.menu = None;
        let Some(grid) = &self.app_grid else { return };
        let pin = if self.dock.is_pinned(&id) { "Unpin from Dock" } else { "Pin to Dock" };
        let entries = vec![("Open".to_string(), MenuAction::Launch(exec)), (pin.to_string(), MenuAction::TogglePin(id))];
        let (Some(seat), Ok(positioner)) = (self.wl_seat.clone(), XdgPositioner::new(&self.xdg_shell)) else {
            return;
        };
        let (rows, w, h) = menu::layout(entries, self.scale);
        positioner.set_size(w as i32, h as i32);
        positioner.set_anchor_rect(
            cell.left() as i32,
            cell.top() as i32,
            cell.width().max(1.) as i32,
            cell.height().max(1.) as i32,
        );
        use xdg_positioner::{Anchor as At, ConstraintAdjustment as Fit, Gravity as To};
        positioner.set_anchor(At::Bottom);
        positioner.set_gravity(To::Bottom);
        positioner.set_offset(0, -8);
        positioner.set_constraint_adjustment(Fit::SlideX | Fit::FlipY | Fit::SlideY);
        let surface = self.compositor.create_surface(&self.qh);
        let Ok(popup) = Popup::from_surface(None, &positioner, &self.qh, surface, &self.xdg_shell) else {
            warn!("could not create the app menu popup");
            return;
        };
        grid.layer.get_popup(popup.xdg_popup());
        popup.xdg_popup().grab(&seat, serial);
        popup.wl_surface().commit();
        self.menu = Some(Menu::new(popup, rows, w, h));
    }

    /// Opens quick settings by growing the status pill into the panel, or closes it.
    /// `serial`: of the click that opened it, for the grab that closes it on an outside click.
    /// Without one (opened from the command line) it stays until toggled again.
    fn toggle_quick(&mut self, serial: Option<u32>) {
        if self.quick.is_shown() {
            self.quick.close();
            self.draw_quick();
            return;
        }
        // Clicked again on its way back into the pill: out again from there.
        let from = self.quick.progress();
        if self.quick.is_open() {
            self.quick_gone();
        }
        if self.center.is_open() {
            // Gone at once: only one grabbing popup may exist.
            self.center.close();
            self.center_gone();
        }
        self.player_gone();
        self.menu = None;
        let (Some(seat), Ok(positioner), Some(pill)) =
            (self.wl_seat.clone(), XdgPositioner::new(&self.xdg_shell), self.status.status_pill())
        else {
            return;
        };
        self.quick.set_volume(self.status.volume());
        let (w, h) = self.quick.popup_size(pill.width());
        positioner.set_size(w, h);
        // The popup's top-right corner sits on the pill's: the pill is the panel's header.
        let (right, top) = (pill.right().round() as i32, pill.top().round() as i32);
        positioner.set_anchor_rect(right - 1, top, 1, 1);
        positioner.set_anchor(xdg_positioner::Anchor::TopRight);
        positioner.set_gravity(xdg_positioner::Gravity::BottomLeft);
        positioner.set_constraint_adjustment(xdg_positioner::ConstraintAdjustment::SlideX);
        // Keyboard focus for Esc and the Wi-Fi password while it's open.
        self.status_layer.set_keyboard_interactivity(KeyboardInteractivity::OnDemand);
        self.status_layer.commit();
        let surface = self.compositor.create_surface(&self.qh);
        let Ok(popup) = Popup::from_surface(None, &positioner, &self.qh, surface, &self.xdg_shell) else {
            warn!("could not create the quick settings popup");
            return;
        };
        self.status_layer.get_popup(popup.xdg_popup());
        if let Some(serial) = serial {
            popup.xdg_popup().grab(&seat, serial);
        }
        popup.wl_surface().commit();
        self.quick.begin(popup, pill.width(), from);
    }

    /// A menu on its way out takes no more clicks or keys.
    fn let_go(&mut self, popup: &Popup) {
        if let Ok(region) = Region::new(&self.compositor) {
            popup.wl_surface().set_input_region(Some(region.wl_region()));
        }
        self.status_layer.set_keyboard_interactivity(KeyboardInteractivity::None);
        self.status_layer.commit();
    }

    /// The popup is gone (collapsed, or dismissed by the compositor).
    fn quick_gone(&mut self) {
        self.tidy_soon();
        self.update_bar_later();
        self.quick.destroyed();
        if !self.center.is_open() {
            self.status_layer.set_keyboard_interactivity(KeyboardInteractivity::None);
            self.status_layer.commit();
        }
        self.draw_status();
    }

    // ---- notifications ----

    /// A new state from lnome-notifyd (`None`: it went away).
    fn on_notes(&mut self, snap: Option<notify::Snapshot>) {
        let was_dnd = self.notes.dnd == Some(true);
        let new = self.notes.apply(snap);
        let dnd = self.notes.dnd == Some(true);
        for id in new {
            let critical = self.notes.item(id).is_some_and(|i| i.urgency == 2);
            // With the list open they're right there; with Do Not Disturb only critical ones pop up.
            let quiet = self.notes.item(id).is_some_and(|i| i.quiet);
            if (!dnd || critical) && !quiet && !self.center.is_shown() {
                self.toasts.push(id, self.settings.notify_secs, critical);
            }
        }
        if dnd && !was_dnd {
            self.toasts.leave_all();
        }
        self.toasts.sync(&self.notes);
        if self.center.is_shown() && self.notes.badge().unread > 0 {
            self.notes.send("read"); // it's open: they're seen
        }
        self.status.notify = self.notes.badge();
        if self.quick.set_dnd(self.notes.dnd) {
            self.draw_quick();
        }
        self.draw_status();
        self.update_toasts();
        self.draw_center();
    }

    fn note_act(&mut self, act: notify::NoteAct) {
        match act {
            notify::NoteAct::None => {}
            notify::NoteAct::Redraw => {
                self.draw_toasts();
                self.draw_center();
            }
            // The new state comes back from the daemon.
            notify::NoteAct::Send(cmd) => self.notes.send(&cmd),
            notify::NoteAct::SendClose(cmd) => {
                self.notes.send(&cmd);
                self.center.close();
                self.draw_center();
            }
            notify::NoteAct::Close => {
                self.center.close();
                self.draw_center();
            }
            notify::NoteAct::Media(btn, at) => {
                self.media.press(btn, at);
                self.draw_center();
            }
        }
    }

    /// Creates the pop-ups' surface when there are some, removes it when there are none.
    fn update_toasts(&mut self) {
        if self.toasts.is_empty() {
            if self.toasts.layer.take().is_some() {
                self.toasts.configured = false;
                self.toasts.frame_pending = false;
            }
            if let Some(t) = self.toast_timer.take() {
                self.handle.remove(t);
            }
            return;
        }
        if self.toasts.layer.is_none() {
            // On the output niri picks (the focused one), just under the top bar.
            let surface = self.compositor.create_surface(&self.qh);
            let layer = self.layer_shell.create_layer_surface(&self.qh, surface, Layer::Overlay, Some("lnome-notifications"), None);
            layer.set_anchor(Anchor::TOP);
            layer.set_size(notify::TOAST_SURF_W, notify::TOAST_SURF_H);
            layer.set_margin(if self.settings.topbar { status::STRIP_H as i32 } else { 4 }, 0, 0, 0);
            layer.set_exclusive_zone(-1);
            layer.set_keyboard_interactivity(KeyboardInteractivity::None);
            if let Ok(region) = Region::new(&self.compositor) {
                layer.wl_surface().set_input_region(Some(region.wl_region())); // nothing until drawn
            }
            layer.commit();
            self.toasts.layer = Some(layer);
            self.toasts.configured = false;
            self.toasts.frame_pending = false;
            return; // drawn once configured
        }
        self.draw_toasts();
    }

    fn schedule_toasts(&mut self, after: Duration) {
        if let Some(t) = self.toast_timer.take() {
            self.handle.remove(t);
        }
        self.toast_timer = self
            .handle
            .insert_source(Timer::from_duration(after), |_, _, shell: &mut Shell| {
                shell.toast_timer = None;
                shell.toasts_frame();
                TimeoutAction::Drop
            })
            .ok();
    }

    fn draw_toasts(&mut self) {
        let scale = self.scale;
        let Some(layer) = &self.toasts.layer else { return };
        if !self.toasts.configured {
            return;
        }
        if self.toasts.frame_pending {
            self.toasts.dirty = true;
            return;
        }
        let surface = layer.wl_surface().clone();
        let heights = self.toasts.heights(&self.notes, scale);
        self.toasts.tick(heights);
        let Some((pm, cards)) = self.toasts.draw(&self.notes, &mut self.note_icons, scale) else { return };
        let (pw, ph) = (pm.width() as i32, pm.height() as i32);
        let Ok((buffer, canvas)) = self.pool.create_buffer(pw, ph, pw * 4, wl_shm::Format::Abgr8888) else {
            return;
        };
        canvas[..pm.data().len()].copy_from_slice(pm.data());
        // Only the cards take input; the rest of the strip lets clicks through.
        if let Ok(region) = Region::new(&self.compositor) {
            for r in cards {
                region.add(r.left() as i32, r.top() as i32, r.width().ceil() as i32, r.height().ceil() as i32);
            }
            surface.set_input_region(Some(region.wl_region()));
        }
        surface.set_buffer_scale(scale as i32);
        surface.damage_buffer(0, 0, pw, ph);
        let _ = buffer.attach_to(&surface);
        surface.commit();
        self.toasts.frame_pending = true;
        self.toasts.dirty = false;
        // Timer-paced like the other popups (about one display frame).
        self.schedule_toasts(Duration::from_millis(16));
    }

    /// One frame after a draw, or when a pop-up is due to leave.
    fn toasts_frame(&mut self) {
        self.toasts.frame_pending = false;
        let heights = self.toasts.heights(&self.notes, self.scale);
        self.toasts.tick(heights);
        if self.toasts.is_empty() {
            self.update_toasts();
        } else if self.toasts.animating() || self.toasts.dirty {
            self.draw_toasts();
        } else if let Some(wait) = self.toasts.next_wake() {
            self.schedule_toasts(wait + Duration::from_millis(5));
        }
    }

    // ---- the small pop-up ----

    /// Shows `msg`, if lnome Settings says so.
    fn show_osd(&mut self, msg: osd::Msg) {
        if self.settings.popups.wants(msg.kind, self.notes.dnd == Some(true)) {
            self.osd_now(msg);
        }
    }

    fn osd_now(&mut self, msg: osd::Msg) {
        let cfg = self.settings.popups.clone();
        self.osd.show(&cfg, msg);
        let Some(size) = self.osd.wanted_size(&cfg, self.scale) else { return };
        // A surface can't change layers.
        if self.osd.on.is_some_and(|l| l != cfg.layer()) {
            self.osd.layer = None;
        }
        let new = self.osd.layer.is_none();
        if new {
            // On the output niri picks: the focused one.
            let surface = self.compositor.create_surface(&self.qh);
            let layer = self.layer_shell.create_layer_surface(&self.qh, surface, cfg.layer(), Some("lnome-osd"), None);
            layer.set_keyboard_interactivity(KeyboardInteractivity::None);
            // Clicks go through it.
            if let Ok(region) = Region::new(&self.compositor) {
                layer.wl_surface().set_input_region(Some(region.wl_region()));
            }
            self.osd.layer = Some(layer);
            self.osd.on = Some(cfg.layer());
            self.osd.configured = false;
        }
        if let Some(layer) = &self.osd.layer {
            let strip = if self.settings.topbar && !reserve_top(&self.settings) { status::STRIP_H as i32 } else { 0 };
            cfg.place(layer, strip);
            if new || size != self.osd.size {
                layer.set_size(size.0, size.1);
                self.osd.size = size;
            }
            if new {
                layer.commit(); // drawn once configured
                return;
            }
        }
        self.osd_frame();
    }

    fn osd_gone(&mut self) {
        self.tidy_soon();
        if let Some(t) = self.osd_timer.take() {
            self.handle.remove(t);
        }
        self.osd.hide();
    }

    /// Draws the pop-up as it is now, and comes back for the next frame.
    fn osd_frame(&mut self) {
        if !self.osd.configured {
            return;
        }
        if let Some(t) = self.osd_timer.take() {
            self.handle.remove(t);
        }
        let Some(wait) = self.osd.tick(&self.settings.popups) else {
            self.osd_gone();
            return;
        };
        if let (Some(pm), Some(layer)) = (self.osd.draw(&self.settings.popups, self.scale), &self.osd.layer) {
            let (pw, ph) = (pm.width() as i32, pm.height() as i32);
            if let Ok((buffer, canvas)) = self.pool.create_buffer(pw, ph, pw * 4, wl_shm::Format::Abgr8888) {
                canvas[..pm.data().len()].copy_from_slice(pm.data());
                let surface = layer.wl_surface();
                surface.set_buffer_scale(self.scale as i32);
                surface.damage_buffer(0, 0, pw, ph);
                let _ = buffer.attach_to(surface);
                surface.commit();
            }
        }
        self.osd_timer = self
            .handle
            .insert_source(Timer::from_duration(wait), |_, _, shell: &mut Shell| {
                shell.osd_timer = None;
                shell.osd_frame();
                TimeoutAction::Drop
            })
            .ok();
    }

    /// News from the watchers, before the status pill gets it.
    fn osd_update(&mut self, update: &sources::Update) {
        use osd::{Kind, Msg};
        use sources::{Net, Update};
        // Quick settings show it themselves, and are likely what's changing it.
        let seen_there = self.quick.is_shown();
        let seen = &mut self.osd_seen;
        let msg = match update {
            Update::Volume { percent, muted } => {
                let was = self.status.volume();
                (was.is_some_and(|w| w != (*percent, *muted)) && !seen_there).then(|| Msg {
                    off: *muted,
                    ..Msg::level(Kind::Volume, osd::volume_icon(*percent, *muted), *percent as f32 / 100.)
                })
            }
            // Not its volume: calls change that all the time by themselves.
            Update::Microphone { muted } => seen.muted.replace(*muted).filter(|was| was != muted && !seen_there).map(|_| {
                if *muted {
                    Msg::text(Kind::Microphone, "microphone-sensitivity-muted-symbolic", "Microphone off")
                } else {
                    Msg::text(Kind::Microphone, "microphone-sensitivity-high-symbolic", "Microphone on")
                }
            }),
            Update::Output { device, port, icon } => {
                let now = (device.clone(), port.clone());
                let was = seen.output.replace(now.clone());
                was.filter(|was| *was != now && !seen_there).map(|was| {
                    // Headphones into the same sound card, or another one.
                    let name = if was.0 == *device && !port.is_empty() { port } else { device };
                    Msg::text(Kind::Output, icon, name)
                })
            }
            Update::Brightness(level) => {
                let dimmed = std::env::var_os("XDG_RUNTIME_DIR")
                    .is_some_and(|d| std::path::Path::new(&d).join("lnome/undimmed-brightness").exists());
                let was = seen.brightness.replace(*level);
                if dimmed {
                    seen.undimmed = seen.undimmed.or(was);
                    None
                } else if seen.undimmed.take().is_some_and(|u| (u - level).abs() < 0.005) {
                    None // back from being dimmed
                } else {
                    was.filter(|w| w != level && !seen_there).map(|_| Msg::level(Kind::Brightness, "display-brightness-symbolic", *level))
                }
            }
            Update::KeyboardLight(level) => seen
                .keyboard_light
                .replace(*level)
                .filter(|w| w != level)
                .map(|_| Msg::level(Kind::KeyboardLight, "keyboard-brightness-symbolic", *level)),
            // Fn+Q on Legions, or power-profiles-daemon (quick settings show that one themselves).
            Update::PowerMode(mode) => seen
                .power_mode
                .replace(mode.clone())
                .filter(|was| was != mode && !seen_there)
                .map(|_| osd::power_mode(mode)),
            Update::Net(net) => {
                let (icon, text) = match net {
                    Net::Unknown => return,
                    Net::Offline => ("network-offline-symbolic", "Offline".to_owned()),
                    Net::Wired => ("network-wired-symbolic", "Wired connection".to_owned()),
                    Net::Wifi { ssid, .. } => ("network-wireless-symbolic", format!("Connected to {ssid}")),
                };
                seen.net.replace(text.clone()).filter(|was| *was != text && !seen_there).map(|_| Msg::text(Kind::Network, icon, &text))
            }
        };
        if let Some(msg) = msg {
            self.show_osd(msg);
        }
    }

    /// News from niri (the status pill gets it after this).
    fn osd_event(&mut self, event: &niri_ipc::Event) {
        match event {
            niri_ipc::Event::KeyboardLocksChanged { caps_lock, num_lock } => {
                let Some(was) = self.osd_seen.locks.replace((*caps_lock, *num_lock)) else { return };
                if was.0 != *caps_lock {
                    self.show_osd(osd::caps_lock(*caps_lock));
                } else if was.1 != *num_lock {
                    self.show_osd(osd::num_lock(*num_lock));
                }
            }
            niri_ipc::Event::KeyboardLayoutSwitched { idx } => {
                let name = self.status.layout_name(*idx as usize).map(str::to_owned);
                if let Some(name) = name {
                    self.show_osd(osd::Msg::text(osd::Kind::Layout, "input-keyboard-symbolic", &name));
                }
            }
            _ => {}
        }
    }

    /// Opens the notification list by growing the clock (or bell) pill into it, or closes it.
    fn toggle_center(&mut self, serial: Option<u32>, which: status::Seg) {
        if self.center.is_shown() {
            self.center.close();
            self.draw_center();
            return;
        }
        let same = self.center.open.as_ref().is_some_and(|o| o.which == which);
        let from = if same { self.center.progress() } else { 0. };
        if self.center.is_open() {
            self.center_gone();
        }
        if self.quick.is_open() {
            // Gone at once: only one grabbing popup may exist.
            self.quick.close();
            self.quick_gone();
        }
        self.player_gone();
        self.menu = None;
        let (Some(seat), Ok(positioner), Some(pill)) =
            (self.wl_seat.clone(), XdgPositioner::new(&self.xdg_shell), self.status.pill_of(which))
        else {
            return;
        };
        let wide = self.settings.nowplaying.menu && self.media.track.is_some();
        let (w, h) = notify::Center::popup_size(pill.width(), wide);
        positioner.set_size(w, h);
        // Centred on the pill, its top on the pill's: the pill is the panel's header.
        positioner.set_anchor_rect(pill.left().round() as i32, pill.top().round() as i32, pill.width().round().max(1.) as i32, 1);
        positioner.set_anchor(xdg_positioner::Anchor::Top);
        positioner.set_gravity(xdg_positioner::Gravity::Bottom);
        positioner.set_constraint_adjustment(xdg_positioner::ConstraintAdjustment::SlideX);
        self.status_layer.set_keyboard_interactivity(KeyboardInteractivity::OnDemand);
        self.status_layer.commit();
        let surface = self.compositor.create_surface(&self.qh);
        let Ok(popup) = Popup::from_surface(None, &positioner, &self.qh, surface, &self.xdg_shell) else {
            warn!("could not create the notification list popup");
            return;
        };
        self.status_layer.get_popup(popup.xdg_popup());
        if let Some(serial) = serial {
            popup.xdg_popup().grab(&seat, serial);
        }
        popup.wl_surface().commit();
        self.center.begin(popup, pill.width(), which, self.notes.dnd == Some(true), wide, from);
        self.run_media_clock();
        // Opened: everything counts as seen, and the pop-ups go into it.
        if self.notes.badge().unread > 0 {
            self.notes.send("read");
        }
        self.toasts.leave_all();
        self.draw_toasts();
    }

    fn center_gone(&mut self) {
        self.tidy_soon();
        self.update_bar_later();
        self.center.destroyed();
        self.update_bars();
        if !self.quick.is_open() {
            self.status_layer.set_keyboard_interactivity(KeyboardInteractivity::None);
            self.status_layer.commit();
        }
        self.draw_status();
    }

    fn draw_center(&mut self) {
        if self.center.open.is_some() && !self.bar_want {
            self.set_bar(true);
        }
        let scale = self.scale;
        let Some(open) = &mut self.center.open else { return };
        if !open.configured {
            return;
        }
        if open.frame_pending {
            open.dirty = true;
            return;
        }
        let which = open.which;
        let shown = self.center.is_shown();
        let header = self.status.render_pill(which, scale);
        let Some((pm, panel)) = self.center.draw(&self.notes, &mut self.note_icons, scale, header, &self.media) else { return };
        let (pw, ph) = (pm.width() as i32, pm.height() as i32);
        let Ok((buffer, canvas)) = self.pool.create_buffer(pw, ph, pw * 4, wl_shm::Format::Abgr8888) else {
            return;
        };
        canvas[..pm.data().len()].copy_from_slice(pm.data());
        let Some(open) = &mut self.center.open else { return };
        if let Some(mut c) = PixmapMut::from_bytes(&mut canvas[..pm.data().len()], pm.width(), pm.height()) {
            self.media.moving_into(&mut c, scale as f32, &open.moving);
        }
        let surface = open.popup.wl_surface().clone();
        if let Ok(region) = Region::new(&self.compositor) {
            if shown {
                region.add(panel.left() as i32, panel.top() as i32, panel.width().ceil() as i32, panel.height().ceil() as i32);
            }
            surface.set_input_region(Some(region.wl_region()));
        }
        surface.set_buffer_scale(scale as i32);
        surface.damage_buffer(0, 0, pw, ph);
        open.frame_pending = true;
        open.dirty = false;
        let epoch = self.center.epoch();
        let _ = self.handle.insert_source(Timer::from_duration(Duration::from_millis(16)), move |_, _, shell: &mut Shell| {
            if shell.center.epoch() == epoch {
                shell.center_frame();
            }
            TimeoutAction::Drop
        });
        let _ = buffer.attach_to(&surface);
        surface.commit();
        // The pill under it goes as it comes: else it shows through.
        let first = self.center.open.as_mut().is_some_and(|o| !std::mem::replace(&mut o.drawn, true));
        if first {
            self.draw_status();
        }
    }

    fn center_frame(&mut self) {
        let Some(open) = &mut self.center.open else { return };
        open.frame_pending = false;
        let dirty = open.dirty;
        let dnd = self.notes.dnd == Some(true);
        let animating = self.center.animating(dnd);
        if animating && self.center.tick(dnd) {
            self.center_gone();
        } else if animating || dirty {
            self.draw_center();
            self.update_bars();
        }
    }

    fn quick_act(&mut self, act: quick::Act) {
        match act {
            quick::Act::None => {}
            quick::Act::Redraw => self.draw_quick(),
            quick::Act::Close => {
                self.quick.close();
                self.draw_quick();
            }
            quick::Act::Spawn(command) => {
                info!("quick settings: {command}");
                ipc::action(niri_ipc::Action::SpawnSh { command });
                self.quick.close();
                self.draw_quick();
            }
            quick::Act::SwitchLayout => {
                self.status.click(status::Seg::Layout, BTN_LEFT);
            }
            quick::Act::Dnd(on) => {
                self.notes.send(if on { "dnd 1" } else { "dnd 0" });
                self.draw_quick();
            }
            quick::Act::Caffeine(on) => {
                caffeine::set(on);
                self.status.caffeine = on;
                self.draw_status();
                self.draw_quick();
            }
        }
    }

    fn draw_quick(&mut self) {
        if self.quick.open.is_some() && !self.bar_want {
            self.set_bar(true);
        }
        let scale = self.scale;
        let Some(open) = &mut self.quick.open else { return };
        if !open.configured {
            return;
        }
        if open.frame_pending {
            // At most one draw per frame: pointer motion can come far faster than that.
            open.dirty = true;
            return;
        }
        let started = Instant::now();
        let header = self.status.render_header(scale, self.quick.header_hover());
        let Some((pm, panel)) = self.quick.draw(scale, header) else { return };
        debug!("quick settings drawn in {:?}", started.elapsed());
        let (pw, ph) = (pm.width() as i32, pm.height() as i32);
        let Ok((buffer, canvas)) = self.pool.create_buffer(pw, ph, pw * 4, wl_shm::Format::Abgr8888) else {
            return;
        };
        // The pool rounds buffers up (to 64 bytes), so the canvas can be longer than the image.
        canvas[..pm.data().len()].copy_from_slice(pm.data());
        let dragging = self.quick.dragging();
        let shown = self.quick.is_shown();
        let Some(open) = &mut self.quick.open else { return };
        let surface = open.popup.wl_surface().clone();
        // Clicks outside the visible panel fall through (and close it, through the grab).
        if let Ok(region) = Region::new(&self.compositor) {
            if dragging {
                // Dragging a slider: keep the pointer even when it overshoots the panel.
                region.add(0, 0, (pw as u32).div_ceil(scale) as i32, (ph as u32).div_ceil(scale) as i32);
            } else if shown {
                region.add(panel.left() as i32, panel.top() as i32, panel.width().ceil() as i32, panel.height().ceil() as i32);
            }
            surface.set_input_region(Some(region.wl_region()));
        }
        surface.set_buffer_scale(scale as i32);
        surface.damage_buffer(0, 0, pw, ph);
        // The next draw waits one display frame (60 Hz). Paced by a timer rather than frame
        // callbacks: niri sends layer-shell popups frame callbacks only about once a second.
        open.frame_pending = true;
        open.dirty = false;
        let epoch = self.quick.epoch();
        let _ = self.handle.insert_source(Timer::from_duration(Duration::from_millis(16)), move |_, _, shell: &mut Shell| {
            if shell.quick.epoch() == epoch {
                shell.quick_frame();
            }
            TimeoutAction::Drop
        });
        let _ = buffer.attach_to(&surface);
        surface.commit();
        // The pill under it goes as it comes: else it shows through.
        let first = self.quick.open.as_mut().is_some_and(|o| !std::mem::replace(&mut o.drawn, true));
        if first {
            self.draw_status();
        }
    }

    /// One display frame after a draw: advance the animations, draw again if needed.
    fn quick_frame(&mut self) {
        let Some(open) = &mut self.quick.open else { return };
        open.frame_pending = false;
        let dirty = open.dirty;
        let animating = self.quick.animating();
        if animating && self.quick.tick() {
            self.quick_gone();
        } else if animating || dirty {
            self.draw_quick();
        }
    }

    fn close_menu(&mut self) {
        if self.menu.take().is_some() && self.pointer_pos.is_none() {
            self.schedule_hide();
        }
    }

    fn draw_menu(&mut self) {
        let scale = self.scale;
        let Some(menu) = &self.menu else { return };
        if !menu.configured {
            return;
        }
        let Some(pm) = menu.draw(scale) else { return };
        let (pw, ph) = (pm.width(), pm.height());
        let Ok((buffer, canvas)) =
            self.pool.create_buffer(pw as i32, ph as i32, pw as i32 * 4, wl_shm::Format::Argb8888)
        else {
            return;
        };
        for (dst, src) in canvas.chunks_exact_mut(4).zip(pm.data().chunks_exact(4)) {
            dst.copy_from_slice(&[src[2], src[1], src[0], src[3]]);
        }
        let surface = menu.popup.wl_surface();
        surface.set_buffer_scale(scale as i32);
        surface.damage_buffer(0, 0, pw as i32, ph as i32);
        let _ = buffer.attach_to(surface);
        surface.commit();
    }

    fn draw_status(&mut self) {
        if !self.placed || !self.status_configured || self.status_width == 0 {
            return;
        }
        let s = self.scale;
        let (w, h) = (self.status_width, status::STRIP_H);
        let Some(mut pm) = Pixmap::new(w * s, h * s) else { return };
        self.status.media = self.media.pill().cloned();
        self.status.media_open = self.media.panel.open.as_ref().is_some_and(|o| o.frame_pending || o.still.is_some());
        self.status.centre_open = self.center.open.as_ref().filter(|o| o.drawn).map(|o| o.which);
        self.status.right_open = self.quick.open.as_ref().is_some_and(|o| o.drawn);
        self.status.draw(&mut pm, s, w);
        // Sliding up out of view (`update_bar`): the strip moves up by whole pixels.
        if self.bar_shown < 1. {
            let e = 1. - (1. - self.bar_shown).powi(3);
            let row = (w * s * 4) as usize;
            let data = pm.data_mut();
            let rows = data.len() / row.max(1);
            let dy = ((((1. - e) * h as f32) * s as f32).round() as usize).min(rows);
            data.copy_within(dy * row.., 0);
            let len = data.len();
            data[len - dy * row..].fill(0);
        }
        let (pw, ph) = (pm.width(), pm.height());
        let Ok((buffer, canvas)) =
            self.pool.create_buffer(pw as i32, ph as i32, pw as i32 * 4, wl_shm::Format::Abgr8888)
        else {
            return;
        };
        let len = pm.data().len();
        canvas[..len].copy_from_slice(pm.data());
        self.bar_still = None;
        if !self.status.media_moving.is_empty() && self.bar_shown >= 1. {
            if let Some(mut c) = PixmapMut::from_bytes(&mut canvas[..len], pw, ph) {
                self.media.moving_into(&mut c, s as f32, &self.status.media_moving);
            }
            self.bar_still = Some(pm);
        }
        let surface = self.status_layer.wl_surface();
        // Only the pills take input; clicks elsewhere on the strip go through. Hidden over a window:
        // only the top edge, which brings it back; shown over one: the whole strip, so moving from
        // pill to pill doesn't count as leaving.
        if let Ok(region) = Region::new(&self.compositor) {
            if self.bar_autohides() && !self.bar_want {
                region.add(0, 0, w as i32, BAR_TRIGGER_H);
            } else if self.bar_autohides() && self.bar_covered() {
                region.add(0, 0, w as i32, h as i32);
            } else {
                for r in self.status.pill_rects() {
                    region.add(r.left() as i32, r.top() as i32, r.width().ceil() as i32, r.height().ceil() as i32);
                }
            }
            surface.set_input_region(Some(region.wl_region()));
        }
        surface.set_buffer_scale(s as i32);
        surface.damage_buffer(0, 0, pw as i32, ph as i32);
        let _ = buffer.attach_to(surface);
        self.status_layer.commit();
        self.update_bars(); // the pill may have come or gone
    }

    // ---- what's playing ----

    fn media_settings(&mut self) {
        let cfg = &self.settings.nowplaying;
        let on = (cfg.pill && self.settings.topbar) || cfg.menu;
        let other = (self.media.cfg.tall, self.media.cfg.volume, self.media.cfg.look) != (cfg.tall, cfg.volume, cfg.look);
        self.media.cfg = cfg.clone();
        self.media.run(on);
        if !on || other {
            // (Or another size: it opens anew.)
            self.player_gone();
        }
        self.media.set_bars(false); // at the new rate, if it's wanted
        self.update_bars();
    }

    fn on_media(&mut self, event: media::Event) {
        if !self.media.running() {
            return; // turned off just now
        }
        match event {
            media::Event::Track(track) => {
                let louder = self.media.set_track(track);
                if self.media_wheel.is_some_and(|(_, t)| t.elapsed() > Duration::from_secs(1)) {
                    self.media_wheel = None;
                }
                if let (true, Some(v)) = (louder && self.media_wheel.is_some(), self.media.track.as_ref().and_then(|t| t.volume)) {
                    let icon = osd::volume_icon((v * 100.).round() as u32, false);
                    self.show_osd(osd::Msg::level(osd::Kind::Volume, icon, v));
                }
                if self.media.panel.is_shown() || self.center.open.as_ref().is_some_and(|o| o.wide) {
                    self.media.want_level();
                }
                self.draw_status();
                self.draw_player();
                if self.center.open.as_ref().is_some_and(|o| o.wide) {
                    self.draw_center();
                }
                self.update_bar();
                self.update_bars();
            }
            media::Event::Bars(bars) => {
                self.media.bars = bars;
                if self.media_tick.is_none() {
                    self.draw_moving();
                }
            }
            media::Event::NoVolume => {
                // Then the computer's.
                if let Some((up, _)) = self.media_wheel.take() {
                    self.status.scroll(status::Seg::Volume, up);
                }
            }
        }
    }

    /// Whether something moves in the pill, on the screen.
    fn pill_moves(&self) -> bool {
        !self.status.media_moving.is_empty() && self.bar_want && self.bar_shown >= 1. && !self.bars_unseen
    }

    /// The visualiser runs only while something plays and it can be seen.
    fn update_bars(&mut self) {
        let shown = (self.status.media_moving.has_sound() && self.pill_moves())
            || self.media.panel.is_shown()
            || (self.center.is_shown() && self.center.open.as_ref().is_some_and(|o| o.wide));
        let on = shown && self.media.playing();
        self.media.set_bars(on);
        self.run_media_tick();
    }

    /// Whether something moves that the sound doesn't drive.
    fn media_runs(&self) -> bool {
        let playing = self.media.playing();
        (self.pill_moves() && self.status.media_moving.runs(playing))
            || self.media.panel.open.as_ref().is_some_and(|o| o.moving.runs(playing))
            || self.center.open.as_ref().is_some_and(|o| o.moving.runs(playing))
    }

    fn run_media_tick(&mut self) {
        if self.media_tick.is_some() || !self.media_runs() {
            return;
        }
        self.media.turn();
        let every = Duration::from_micros(1_000_000 / self.media.cfg.fps.max(1) as u64);
        let tick = move |_: Instant, _: &mut (), shell: &mut Shell| {
            if !shell.media_runs() {
                shell.media.rest();
                shell.media_tick = None;
                return TimeoutAction::Drop;
            }
            shell.media.turn();
            shell.draw_moving();
            TimeoutAction::ToDuration(every)
        };
        self.media_tick = self.handle.insert_source(Timer::from_duration(every), tick).ok();
    }

    /// What moves again, over the last frame of what it's in.
    fn draw_moving(&mut self) {
        let s = self.scale;
        let open = &self.media.panel.open;
        let panel = open.as_ref().and_then(|o| Some((o.popup.wl_surface().clone(), o.still.as_ref()?, &o.moving, o.frame_pending)));
        let open = &self.center.open;
        let center = open.as_ref().and_then(|o| Some((o.popup.wl_surface().clone(), o.still.as_ref()?, &o.moving, o.frame_pending)));
        for (surface, still, moving, pending) in [panel, center].into_iter().flatten() {
            if pending || moving.is_empty() {
                continue; // a whole new one is on its way
            }
            let (w, h) = (still.width(), still.height());
            let Ok((buffer, canvas)) = self.pool.create_buffer(w as i32, h as i32, w as i32 * 4, wl_shm::Format::Abgr8888) else {
                continue;
            };
            let canvas = &mut canvas[..still.data().len()];
            canvas.copy_from_slice(still.data());
            if let Some(mut c) = PixmapMut::from_bytes(canvas, w, h) {
                self.media.moving_into(&mut c, s as f32, moving);
            }
            for r in moving.rects() {
                damage(&surface, s, r);
            }
            let _ = buffer.attach_to(&surface);
            surface.commit();
        }
        if self.pill_moves() {
            self.draw_pill_moving();
        }
    }

    fn draw_pill_moving(&mut self) {
        if self.bars_waiting.is_some() {
            return;
        }
        let s = self.scale;
        let (Some(still), moving) = (&self.bar_still, &self.status.media_moving) else { return };
        let (w, h) = (still.width(), still.height());
        let Ok((buffer, canvas)) = self.pool.create_buffer(w as i32, h as i32, w as i32 * 4, wl_shm::Format::Abgr8888) else {
            return;
        };
        let canvas = &mut canvas[..still.data().len()];
        canvas.copy_from_slice(still.data());
        if let Some(mut c) = PixmapMut::from_bytes(canvas, w, h) {
            self.media.moving_into(&mut c, s as f32, moving);
        }
        let surface = self.status_layer.wl_surface().clone();
        for r in moving.rects() {
            damage(&surface, s, r);
        }
        surface.frame(&self.qh, surface.clone());
        self.bars_waiting = Some(Instant::now());
        let _ = buffer.attach_to(&surface);
        surface.commit();
    }

    /// niri wants the top bar's next frame. It asks at once while the bar can be seen, about once a
    /// second when it can't (and for nothing while the screen is off).
    fn bars_frame(&mut self) {
        let Some(since) = self.bars_waiting.take() else { return };
        let unseen = since.elapsed() > Duration::from_millis(400);
        if unseen != self.bars_unseen {
            self.bars_unseen = unseen;
            self.update_bars();
        }
        if unseen {
            self.draw_pill_moving(); // how fast this one is asked after tells whether it's seen again
        }
    }

    fn wheel_on_pill(&mut self, up: bool) {
        let now = Instant::now();
        match self.media.cfg.wheel {
            media::Wheel::Volume => {
                self.media_wheel = Some((up, now));
                self.media.nudge_volume(up);
            }
            media::Wheel::System => self.status.scroll(status::Seg::Volume, up),
            media::Wheel::Song => {
                // One song for one turn, however many events that is.
                if self.media_wheel.is_none_or(|(_, t)| t.elapsed() > Duration::from_millis(500)) {
                    self.media.press(if up { media::Btn::Prev } else { media::Btn::Next }, 0.);
                }
                self.media_wheel = Some((up, now));
            }
            media::Wheel::Nothing => {}
        }
    }

    fn toggle_player(&mut self, serial: Option<u32>) {
        if self.media.panel.is_shown() {
            self.media.panel.close();
            self.draw_player();
            return;
        }
        let from = self.media.panel.progress();
        self.player_gone();
        if self.quick.is_open() {
            self.quick.close();
            self.quick_gone();
        }
        if self.center.is_open() {
            self.center_gone();
        }
        self.menu = None;
        let (Some(seat), Ok(positioner), Some(pill)) =
            (self.wl_seat.clone(), XdgPositioner::new(&self.xdg_shell), self.status.pill_of(status::Seg::Media))
        else {
            return;
        };
        let (w, h) = media::Panel::size(pill.width(), &self.media.cfg);
        positioner.set_size(w, h);
        // Its top left corner on the pill's: it grows out of it.
        positioner.set_anchor_rect(pill.left().round() as i32, pill.top().round() as i32, pill.width().round().max(1.) as i32, 1);
        positioner.set_anchor(xdg_positioner::Anchor::TopLeft);
        positioner.set_gravity(xdg_positioner::Gravity::BottomRight);
        positioner.set_constraint_adjustment(xdg_positioner::ConstraintAdjustment::SlideX);
        self.status_layer.set_keyboard_interactivity(KeyboardInteractivity::OnDemand);
        self.status_layer.commit();
        let surface = self.compositor.create_surface(&self.qh);
        let Ok(popup) = Popup::from_surface(None, &positioner, &self.qh, surface, &self.xdg_shell) else {
            warn!("could not create the player's popup");
            return;
        };
        self.status_layer.get_popup(popup.xdg_popup());
        if let Some(serial) = serial {
            popup.xdg_popup().grab(&seat, serial);
        }
        popup.wl_surface().commit();
        self.media.panel.begin(popup, pill.width(), from);
        self.media.slide_again();
        self.media.want_level();
        self.run_media_clock();
        self.update_bars();
    }

    fn player_gone(&mut self) {
        if self.media.panel.open.is_none() {
            return;
        }
        self.tidy_soon();
        self.update_bar_later();
        self.media.panel.destroyed();
        self.update_bars();
        if !self.quick.is_open() && !self.center.is_open() {
            self.status_layer.set_keyboard_interactivity(KeyboardInteractivity::None);
            self.status_layer.commit();
        }
        self.draw_status();
    }

    fn draw_player(&mut self) {
        if self.media.panel.open.is_some() && !self.bar_want {
            self.set_bar(true);
        }
        let Some(open) = &mut self.media.panel.open else { return };
        if !open.configured {
            return;
        }
        if open.frame_pending {
            open.dirty = true;
            return;
        }
        let scale = self.scale;
        let shown = self.media.panel.is_shown();
        let pill = self.status.render_media(scale);
        let Some((pm, panel)) = self.media.draw_open(&mut self.note_icons, scale, pill) else { return };
        let (pw, ph) = (pm.width() as i32, pm.height() as i32);
        let Ok((buffer, canvas)) = self.pool.create_buffer(pw, ph, pw * 4, wl_shm::Format::Abgr8888) else {
            return;
        };
        let canvas = &mut canvas[..pm.data().len()];
        canvas.copy_from_slice(pm.data());
        if let (Some(o), Some(mut c)) = (&self.media.panel.open, PixmapMut::from_bytes(canvas, pm.width(), pm.height())) {
            self.media.moving_into(&mut c, scale as f32, &o.moving);
        }
        let Some(open) = &mut self.media.panel.open else { return };
        let surface = open.popup.wl_surface().clone();
        if let Ok(region) = Region::new(&self.compositor) {
            if shown {
                region.add(0, 0, panel.width().ceil() as i32, panel.height().ceil() as i32);
            }
            surface.set_input_region(Some(region.wl_region()));
        }
        surface.set_buffer_scale(scale as i32);
        surface.damage_buffer(0, 0, pw, ph);
        open.frame_pending = true;
        open.dirty = false;
        let epoch = self.media.panel.epoch();
        let _ = self.handle.insert_source(Timer::from_duration(Duration::from_millis(16)), move |_, _, shell: &mut Shell| {
            if shell.media.panel.epoch() == epoch {
                shell.player_frame();
            }
            TimeoutAction::Drop
        });
        let _ = buffer.attach_to(&surface);
        surface.commit();
        if !self.status.media_open {
            self.draw_status(); // without the pill, now that this is over it
        }
    }

    fn player_frame(&mut self) {
        let Some(open) = &mut self.media.panel.open else { return };
        open.frame_pending = false;
        let dirty = open.dirty;
        let animating = self.media.panel.animating();
        if animating && self.media.panel.tick() {
            self.player_gone();
        } else if animating || dirty {
            self.draw_player();
            self.update_bars();
        }
    }

    /// How far the song is, every second while a player is open.
    fn run_media_clock(&mut self) {
        if self.media_clock.is_some() {
            return;
        }
        let tick = |_: Instant, _: &mut (), shell: &mut Shell| {
            let wide = shell.center.open.as_ref().is_some_and(|o| o.wide);
            if shell.media.panel.open.is_none() && !wide {
                shell.media_clock = None;
                return TimeoutAction::Drop;
            }
            if shell.media.playing() {
                shell.draw_player();
                if wide {
                    shell.draw_center();
                }
            }
            TimeoutAction::ToDuration(Duration::from_secs(1))
        };
        self.media_clock = self.handle.insert_source(Timer::from_duration(Duration::from_secs(1)), tick).ok();
    }

    /// The desktop's widgets run only while there are any.
    fn update_widgets(&mut self) {
        if self.placed {
            let output = self.placed_on.clone().or_else(|| self.bar_output.clone());
            self.widgets.update(output.as_deref());
        }
    }

    /// The icons moved, or other windows have one: niri shrinks minimized windows into them.
    fn tell_places(&mut self) {
        if !self.configured || self.height == 0 {
            return;
        }
        let places = self.dock.window_places((self.width, self.height));
        if places != self.window_places {
            self.window_places = places.clone();
            ipc::action(niri_ipc::Action::SetWindowIcons { places });
        }
    }

    fn redraw_if_visible(&mut self) {
        self.tell_places();
        if self.shown > 0. && !self.frame_pending {
            self.draw();
        }
    }

    fn update_input_region(&mut self) {
        let panel = self.want_shown;
        if self.input_is_panel == Some(panel) {
            return;
        }
        let Ok(region) = Region::new(&self.compositor) else { return };
        let add = |out| {
            let r = self.dock.input_rect((self.width, self.height), out, TRIGGER_W as f32);
            region.add(r.left().floor() as i32, r.top().floor() as i32, r.width().ceil() as i32, r.height().ceil() as i32);
        };
        add(false); // the whole edge keeps it out, also beyond the icons
        if panel {
            add(true);
        }
        self.layer.wl_surface().set_input_region(Some(region.wl_region()));
        self.input_is_panel = Some(panel);
    }

    fn draw(&mut self) {
        if !self.placed || !self.configured || self.height == 0 {
            return;
        }
        let qh = self.qh.clone();

        // Advance the slide animation.
        let now = Instant::now();
        let dt = self.last_tick.map_or(0., |t| (now - t).as_secs_f32());
        self.last_tick = Some(now);
        let step = dt / ANIM.as_secs_f32();
        let target = if self.want_shown { 1. } else { 0. };
        self.shown = if self.shown < target {
            (self.shown + step).min(target)
        } else {
            (self.shown - step).max(target)
        };
        // The icons growing toward the pointer, a click's dip, a starting app's blink.
        let icons_moving = self.shown > 0. && self.dock.animate(self.hover);
        let animating = self.shown != target || icons_moving;

        // The panel layout depends on the item count, so refresh the input region on changes.
        self.input_is_panel = self.input_is_panel.filter(|_| !animating);
        self.update_input_region();

        let s = self.scale;
        let (pw, ph) = (self.width * s, self.height * s);
        let pm = if self.shown > 0. {
            // Ease out cubic.
            let e = 1. - (1. - self.shown).powi(3);
            let offset = (1. - e) * self.dock.thickness() as f32;
            self.dock.draw(s, (self.width, self.height), offset, self.hover)
        } else {
            Pixmap::new(pw, ph)
        };
        let Some(pm) = pm else { return };

        let stride = pw as i32 * 4;
        let Ok((buffer, canvas)) =
            self.pool.create_buffer(pw as i32, ph as i32, stride, wl_shm::Format::Argb8888)
        else {
            warn!("could not allocate a buffer");
            return;
        };
        // tiny-skia is premultiplied RGBA; wl_shm ARGB8888 is premultiplied BGRA in memory.
        for (dst, src) in canvas.chunks_exact_mut(4).zip(pm.data().chunks_exact(4)) {
            dst.copy_from_slice(&[src[2], src[1], src[0], src[3]]);
        }

        let surface = self.layer.wl_surface();
        surface.set_buffer_scale(s as i32);
        surface.damage_buffer(0, 0, pw as i32, ph as i32);
        if animating {
            surface.frame(&qh, surface.clone());
            self.frame_pending = true;
        }
        let _ = buffer.attach_to(surface);
        self.layer.commit();
    }

}

impl CompositorHandler for Shell {
    fn scale_factor_changed(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_surface::WlSurface, factor: i32) {
        self.scale = factor.max(1) as u32;
        self.draw();
        self.draw_status();
    }

    fn transform_changed(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_surface::WlSurface, _: wl_output::Transform) {}

    fn frame(&mut self, _: &Connection, _: &QueueHandle<Self>, surface: &wl_surface::WlSurface, _: u32) {
        if let Some(grid) = &mut self.app_grid {
            if grid.layer.wl_surface() == surface {
                grid.frame_pending = false;
                if grid.needs_present || grid.sliding() {
                    self.present_app_grid();
                }
                return;
            }
        }
        if surface == self.status_layer.wl_surface() {
            self.bars_frame();
            return;
        }
        if surface != self.layer.wl_surface() {
            return;
        }
        self.frame_pending = false;
        self.draw();
    }

    fn surface_enter(&mut self, _: &Connection, _: &QueueHandle<Self>, surface: &wl_surface::WlSurface, output: &wl_output::WlOutput) {
        if surface == self.status_layer.wl_surface() {
            self.bar_output = self.outputs.info(output).and_then(|i| i.name);
            self.update_widgets();
            self.update_bar();
        }
    }

    fn surface_leave(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_surface::WlSurface, _: &wl_output::WlOutput) {}
}

impl LayerShellHandler for Shell {
    fn closed(&mut self, _: &Connection, _: &QueueHandle<Self>, layer: &LayerSurface) {
        if self.app_grid.as_ref().is_some_and(|g| g.layer.wl_surface() == layer.wl_surface()) {
            self.close_app_grid();
            return;
        }
        if self.osd.layer.as_ref().is_some_and(|l| l.wl_surface() == layer.wl_surface()) {
            self.osd_gone();
            return;
        }
        if self.toasts.layer.as_ref().is_some_and(|l| l.wl_surface() == layer.wl_surface()) {
            // Its output went away: made again (on another one) for the next pop-up.
            self.toasts.layer = None;
            self.toasts.configured = false;
            self.toasts.frame_pending = false;
            return;
        }
        // The dock or top bar's output went away: put them back right away (niri's choice) and
        // on the main display once the new layout is applied.
        info!("layer surface closed by the compositor; re-creating");
        self.place_on(None, true);
        self.schedule_monitor_layout();
    }

    fn configure(&mut self, _: &Connection, _: &QueueHandle<Self>, layer: &LayerSurface, cfg: LayerSurfaceConfigure, _: u32) {
        if let Some(grid) = &mut self.app_grid {
            if grid.layer.wl_surface() == layer.wl_surface() {
                (grid.width, grid.height) = cfg.new_size;
                grid.configured = true;
                grid.full();
                self.present_app_grid();
                return;
            }
        }
        if self.osd.layer.as_ref().is_some_and(|l| l.wl_surface() == layer.wl_surface()) {
            self.osd.configured = true;
            self.osd_frame();
            return;
        }
        if self.toasts.layer.as_ref().is_some_and(|l| l.wl_surface() == layer.wl_surface()) {
            self.toasts.configured = true;
            self.draw_toasts();
            return;
        }
        if layer.wl_surface() == self.status_layer.wl_surface() {
            self.status_width = cfg.new_size.0;
            self.status_configured = true;
            self.draw_status();
            return;
        }
        let (w, h) = cfg.new_size;
        if w > 0 && w != self.width {
            self.width = w;
            self.input_is_panel = None;
        }
        if h > 0 && h != self.height {
            self.height = h;
            self.input_is_panel = None;
        }
        self.configured = true;
        self.tell_places();
        self.draw();
    }
}

impl SeatHandler for Shell {
    fn seat_state(&mut self) -> &mut SeatState {
        &mut self.seat
    }

    fn new_seat(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_seat::WlSeat) {}

    fn new_capability(&mut self, _: &Connection, qh: &QueueHandle<Self>, seat: wl_seat::WlSeat, cap: Capability) {
        self.wl_seat.get_or_insert_with(|| seat.clone());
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

impl KeyboardHandler for Shell {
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

    fn leave(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_keyboard::WlKeyboard, surface: &wl_surface::WlSurface, _: u32) {
        // Focus moved elsewhere (e.g. another window was activated): close the grid.
        if self.app_grid.as_ref().is_some_and(|g| g.layer.wl_surface() == surface) {
            self.close_app_grid();
        }
    }

    fn press_key(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_keyboard::WlKeyboard, _: u32, event: KeyEvent) {
        if self.quick.is_shown() {
            let act = self.quick.key(event.keysym, event.utf8.as_deref());
            self.quick_act(act);
            return;
        }
        if self.center.is_shown() {
            let act = self.center.key(event.keysym);
            self.note_act(act);
            return;
        }
        if self.media.panel.is_shown() {
            match event.keysym {
                Keysym::Escape => self.toggle_player(None),
                Keysym::space => self.media.press(media::Btn::Toggle, 0.),
                Keysym::Left => self.media.press(media::Btn::Prev, 0.),
                Keysym::Right => self.media.press(media::Btn::Next, 0.),
                _ => {}
            }
            return;
        }
        let Some(grid) = &mut self.app_grid else { return };
        let outcome = grid.key(event.keysym, event.utf8.as_deref());
        self.grid_outcome(outcome);
    }

    fn release_key(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_keyboard::WlKeyboard, _: u32, _: KeyEvent) {}

    fn update_modifiers(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &wl_keyboard::WlKeyboard, _: u32, _: Modifiers, _: u32) {}
}

impl PointerHandler for Shell {
    fn pointer_frame(&mut self, conn: &Connection, _: &QueueHandle<Self>, _: &wl_pointer::WlPointer, events: &[PointerEvent]) {
        for ev in events {
            if let Some(grid) = &mut self.app_grid {
                if &ev.surface == grid.layer.wl_surface() {
                    let (x, y) = ev.position;
                    let outcome = match ev.kind {
                        PointerEventKind::Enter { .. } => {
                            if let Some(p) = &self.pointer {
                                let _ = p.set_cursor(conn, CursorIcon::Default);
                            }
                            grid.pointer_motion(x, y)
                        }
                        PointerEventKind::Motion { .. } => grid.pointer_motion(x, y),
                        PointerEventKind::Press { button: BTN_LEFT, .. } => grid.press(x, y),
                        PointerEventKind::Release { button: BTN_LEFT, .. } => grid.release(x, y),
                        PointerEventKind::Press { button: BTN_RIGHT, serial, .. } => {
                            if let Some(app) = grid.app_at(x, y) {
                                self.open_grid_menu(app, serial);
                            }
                            Outcome::Nothing
                        }
                        PointerEventKind::Axis { vertical, horizontal, .. } => {
                            // Either direction turns pages; wheels report notches.
                            let (v, h) = (vertical, horizontal);
                            let a = if v.absolute.abs() >= h.absolute.abs() { v } else { h };
                            if a.discrete != 0 {
                                grid.scroll(a.absolute.signum() * 1., true)
                            } else if a.absolute != 0. {
                                grid.scroll(a.absolute, false)
                            } else {
                                Outcome::Nothing
                            }
                        }
                        _ => Outcome::Nothing,
                    };
                    self.grid_outcome(outcome);
                    continue;
                }
            }
            if let Some(menu) = &mut self.menu {
                if &ev.surface == menu.popup.wl_surface() {
                    let (x, y) = ev.position;
                    match ev.kind {
                        PointerEventKind::Enter { .. } | PointerEventKind::Motion { .. } => {
                            if let Some(p) = &self.pointer {
                                let _ = p.set_cursor(conn, CursorIcon::Default);
                            }
                            let hover = menu.hit(x, y);
                            if hover != menu.hover {
                                menu.hover = hover;
                                self.draw_menu();
                            }
                        }
                        PointerEventKind::Leave { .. } => {
                            menu.hover = None;
                            self.draw_menu();
                        }
                        PointerEventKind::Release { button: BTN_LEFT | BTN_RIGHT, .. } => {
                            if let Some(action) = menu.hit(x, y).and_then(|row| menu.action(row)) {
                                self.close_menu();
                                if matches!(action, MenuAction::Launch(_)) && self.app_grid.is_some() {
                                    self.close_app_grid();
                                }
                                self.dock.perform(action);
                                self.input_is_panel = None;
                                self.redraw_if_visible();
                            }
                        }
                        _ => {}
                    }
                    continue;
                }
            }
            if self.quick.open.as_ref().is_some_and(|o| &ev.surface == o.popup.wl_surface()) {
                let (x, y) = ev.position;
                let q = &mut self.quick;
                let act = match ev.kind {
                    PointerEventKind::Enter { .. } => {
                        if let Some(p) = &self.pointer {
                            let _ = p.set_cursor(conn, CursorIcon::Default);
                        }
                        q.motion(x, y)
                    }
                    PointerEventKind::Motion { .. } => q.motion(x, y),
                    PointerEventKind::Leave { .. } => q.leave(),
                    PointerEventKind::Press { button: BTN_LEFT, .. } => q.press(x, y),
                    PointerEventKind::Release { button: BTN_LEFT, .. } => q.release(x, y),
                    PointerEventKind::Axis { vertical, .. } if vertical.discrete != 0 || vertical.absolute != 0. => {
                        q.scroll(x, y, vertical.discrete, vertical.absolute)
                    }
                    _ => quick::Act::None,
                };
                self.quick_act(act);
                continue;
            }
            if self.media.panel.open.as_ref().is_some_and(|o| &ev.surface == o.popup.wl_surface()) {
                let (x, y) = ev.position;
                let panel = &mut self.media.panel;
                let redraw = match ev.kind {
                    PointerEventKind::Enter { .. } | PointerEventKind::Motion { .. } => {
                        if let (PointerEventKind::Enter { .. }, Some(p)) = (&ev.kind, &self.pointer) {
                            let _ = p.set_cursor(conn, CursorIcon::Default);
                        }
                        if let Some(at) = panel.dragging(x) {
                            self.media.drag_volume(at);
                            true
                        } else {
                            panel.motion(x, y)
                        }
                    }
                    PointerEventKind::Leave { .. } => panel.leave(),
                    PointerEventKind::Axis { vertical, .. } if vertical.discrete != 0 || vertical.absolute.abs() > 0.5 => {
                        self.media.nudge_volume(vertical.discrete < 0 || vertical.absolute < 0.);
                        false
                    }
                    PointerEventKind::Press { button: BTN_LEFT, .. } => {
                        panel.press(x, y);
                        false
                    }
                    PointerEventKind::Release { button: BTN_LEFT, .. } => match panel.release(x, y) {
                        Some((btn, at)) => {
                            self.media.press(btn, at);
                            true
                        }
                        None => false,
                    },
                    _ => false,
                };
                if redraw {
                    self.draw_player();
                }
                continue;
            }
            if self.center.open.as_ref().is_some_and(|o| &ev.surface == o.popup.wl_surface()) {
                let (x, y) = ev.position;
                let act = match ev.kind {
                    PointerEventKind::Enter { .. } => {
                        if let Some(p) = &self.pointer {
                            let _ = p.set_cursor(conn, CursorIcon::Default);
                        }
                        self.center.motion(x, y)
                    }
                    PointerEventKind::Motion { .. } => self.center.motion(x, y),
                    PointerEventKind::Leave { .. } => self.center.leave(),
                    PointerEventKind::Press { button: BTN_LEFT, .. } => self.center.press(x, y),
                    PointerEventKind::Release { button: BTN_LEFT, .. } => self.center.release(x, y, &self.notes),
                    PointerEventKind::Axis { vertical, .. } if vertical.discrete != 0 || vertical.absolute != 0. => {
                        self.center.scroll(vertical.discrete, vertical.absolute)
                    }
                    _ => notify::NoteAct::None,
                };
                self.note_act(act);
                continue;
            }
            if self.toasts.layer.as_ref().is_some_and(|l| &ev.surface == l.wl_surface()) {
                let (x, y) = ev.position;
                match ev.kind {
                    PointerEventKind::Enter { .. } | PointerEventKind::Motion { .. } => {
                        if matches!(ev.kind, PointerEventKind::Enter { .. }) {
                            if let Some(p) = &self.pointer {
                                let _ = p.set_cursor(conn, CursorIcon::Default);
                            }
                        }
                        if self.toasts.motion(x, y) {
                            self.draw_toasts();
                        }
                    }
                    PointerEventKind::Leave { .. } => {
                        if self.toasts.leave_pointer() {
                            self.draw_toasts();
                        }
                    }
                    PointerEventKind::Press { button: BTN_LEFT, .. } => self.toasts.press(x, y),
                    PointerEventKind::Release { button: BTN_LEFT, .. } => {
                        let act = self.toasts.release(x, y, &self.notes);
                        self.note_act(act);
                    }
                    _ => {}
                }
                continue;
            }
            if matches!(ev.kind, PointerEventKind::Release { button: BTN_LEFT, .. }) && self.quick.end_drag() {
                // A slider drag that ended outside the panel.
                self.draw_quick();
            }
            if &ev.surface == self.status_layer.wl_surface() {
                let (x, y) = ev.position;
                let hover = match ev.kind {
                    PointerEventKind::Leave { .. } => None,
                    _ => self.status.hit(x, y),
                };
                match ev.kind {
                    PointerEventKind::Enter { .. } => {
                        if let Some(p) = &self.pointer {
                            let _ = p.set_cursor(conn, CursorIcon::Default);
                        }
                    }
                    PointerEventKind::Press { button, serial, .. } => match hover {
                        Some(seg @ (status::Seg::Record | status::Seg::Share)) => self.status.click(seg, button),
                        Some(status::Seg::Media) => match button {
                            BTN_LEFT => self.toggle_player(Some(serial)),
                            BTN_MIDDLE => self.media.press(media::Btn::Toggle, 0.),
                            BTN_RIGHT => ipc::action(niri_ipc::Action::SpawnSh { command: "lnome-settings --page nowplaying".into() }),
                            _ => {}
                        },
                        Some(seg @ (status::Seg::Clock | status::Seg::Notify)) if button == BTN_LEFT => {
                            self.toggle_center(Some(serial), seg);
                        }
                        Some(seg) if button == BTN_LEFT && !matches!(seg, status::Seg::Layout | status::Seg::Clock) => {
                            self.toggle_quick(Some(serial));
                        }
                        Some(seg) => self.status.click(seg, button),
                        None => {}
                    },
                    PointerEventKind::Axis { vertical, .. } => {
                        if let Some(seg) = hover {
                            if vertical.discrete != 0 || vertical.absolute.abs() > 0.5 {
                                let up = vertical.discrete < 0 || vertical.absolute < 0.;
                                if seg == status::Seg::Media {
                                    self.wheel_on_pill(up);
                                } else {
                                    self.status.scroll(seg, up);
                                }
                            }
                        }
                    }
                    _ => {}
                }
                // Holographic, glass and gold follow the pointer (redrawn every few px it moves).
                let pos = (!matches!(ev.kind, PointerEventKind::Leave { .. })).then_some((x as f32, y as f32));
                let moved = match (pos, self.status.pointer) {
                    (Some((x, y)), Some((px, py))) => (x - px).abs() + (y - py).abs() > 4.,
                    (a, b) => a.is_some() != b.is_some(),
                };
                if moved || pos.is_none() {
                    self.status.pointer = pos;
                }
                if hover != self.status.hover {
                    self.status.hover = hover;
                    if hover == Some(status::Seg::Media) && self.media.cfg.long == media::Long::Hover {
                        self.media.slide_again();
                    }
                    self.draw_status();
                } else if moved && style::follows_pointer() {
                    self.draw_status();
                }
                if matches!(ev.kind, PointerEventKind::Enter { .. } | PointerEventKind::Leave { .. }) {
                    self.update_bar();
                }
                continue;
            }
            if &ev.surface != self.layer.wl_surface() {
                continue;
            }
            let (x, y) = ev.position;
            self.pointer_pos = Some((x, y));
            match ev.kind {
                PointerEventKind::Enter { .. } => {
                    debug!("pointer entered at {x:.0},{y:.0}");
                    if let Some(p) = &self.pointer {
                        let _ = p.set_cursor(conn, CursorIcon::Default);
                    }
                    self.set_wanted(true);
                    self.hover = self.dock.hit((self.width, self.height), x, y);
                }
                PointerEventKind::Leave { .. } => {
                    debug!("pointer left");
                    self.hover = None;
                    self.pointer_pos = None;
                    self.dock.pointer = None;
                    self.schedule_hide();
                    self.redraw_if_visible();
                }
                PointerEventKind::Motion { .. } => {
                    let hover = self.dock.hit((self.width, self.height), x, y);
                    let (lx, ly) = self.dock.side.to_left((self.width, self.height), x, y);
                    let moved = self.dock.pointer.is_none_or(|(px, py)| (lx as f32 - px).abs() + (ly as f32 - py).abs() > 4.);
                    if moved {
                        self.dock.pointer = Some((lx as f32, ly as f32));
                    }
                    if hover != self.hover {
                        self.hover = hover;
                        self.redraw_if_visible();
                    } else if moved && style::follows_pointer() {
                        self.redraw_if_visible();
                    }
                }
                PointerEventKind::Press { button, serial, .. } => {
                    let Some(i) = self.dock.hit((self.width, self.height), x, y) else { continue };
                    match button {
                        BTN_LEFT if self.dock.is_apps_button(i) => {
                            self.dock.pressed(i);
                            self.redraw_if_visible();
                            self.toggle_app_grid();
                        }
                        BTN_LEFT => {
                            self.dock.pressed(i);
                            self.dock.activate(i);
                            self.redraw_if_visible();
                        }
                        BTN_MIDDLE => {
                            self.dock.pressed(i);
                            self.dock.launch(i);
                            self.redraw_if_visible();
                        }
                        BTN_RIGHT => self.open_menu(i, serial),
                        _ => {}
                    }
                }
                _ => {}
            }
        }
    }
}

// lnome-shell has no toplevel windows; sctk's xdg-shell plumbing still wants the handler.
impl WindowHandler for Shell {
    fn request_close(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &Window) {}
    fn configure(&mut self, _: &Connection, _: &QueueHandle<Self>, _: &Window, _: WindowConfigure, _: u32) {}
}

impl PopupHandler for Shell {
    fn configure(&mut self, _: &Connection, _: &QueueHandle<Self>, popup: &Popup, _: PopupConfigure) {
        if let Some(open) = &mut self.media.panel.open {
            if open.popup.wl_surface() == popup.wl_surface() {
                open.configured = true;
                self.draw_player();
                return;
            }
        }
        if let Some(open) = &mut self.center.open {
            if open.popup.wl_surface() == popup.wl_surface() {
                open.configured = true;
                self.draw_center();
                return;
            }
        }
        if let Some(open) = &mut self.quick.open {
            if open.popup.wl_surface() == popup.wl_surface() {
                open.configured = true;
                self.draw_quick();
                return;
            }
        }
        if let Some(menu) = &mut self.menu {
            if menu.popup.wl_surface() == popup.wl_surface() {
                menu.configured = true;
                self.draw_menu();
            }
        }
    }

    fn done(&mut self, _: &Connection, _: &QueueHandle<Self>, popup: &Popup) {
        if self.media.panel.open.as_ref().is_some_and(|o| o.popup.wl_surface() == popup.wl_surface()) {
            if motion::get().menus && self.media.panel.open.as_ref().is_some_and(|o| o.configured) {
                // Back into the pill; niri keeps it on screen until it's gone (KeepDismissedPopups).
                self.media.panel.close();
                self.let_go(popup);
                self.draw_player();
            } else {
                self.player_gone();
            }
            return;
        }
        if self.center.open.as_ref().is_some_and(|o| o.popup.wl_surface() == popup.wl_surface()) {
            if motion::get().menus && self.center.open.as_ref().is_some_and(|o| o.configured) {
                self.center.close();
                self.let_go(popup);
                self.draw_center();
            } else {
                self.center_gone();
            }
            return;
        }
        if self.quick.open.as_ref().is_some_and(|o| o.popup.wl_surface() == popup.wl_surface()) {
            if motion::get().menus && self.quick.open.as_ref().is_some_and(|o| o.configured) {
                self.quick.close();
                self.let_go(popup);
                self.draw_quick();
            } else {
                self.quick_gone();
            }
            return;
        }
        if self.menu.as_ref().is_some_and(|m| m.popup.wl_surface() == popup.wl_surface()) {
            self.close_menu();
        }
    }
}

impl OutputHandler for Shell {
    fn output_state(&mut self) -> &mut OutputState {
        &mut self.outputs
    }
    // Startup and hotplug both come through here: wait for the burst of events to settle, then
    // apply the layout saved for this set of monitors.
    fn new_output(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_output::WlOutput) {
        self.schedule_monitor_layout();
    }
    fn update_output(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_output::WlOutput) {}
    fn output_destroyed(&mut self, _: &Connection, _: &QueueHandle<Self>, _: wl_output::WlOutput) {
        self.schedule_monitor_layout();
    }
}

impl ShmHandler for Shell {
    fn shm_state(&mut self) -> &mut Shm {
        &mut self.shm
    }
}

impl ProvidesRegistryState for Shell {
    fn registry(&mut self) -> &mut RegistryState {
        &mut self.registry
    }
    registry_handlers![OutputState, SeatState];
}

delegate_compositor!(Shell);
delegate_output!(Shell);
delegate_shm!(Shell);
delegate_seat!(Shell);
delegate_pointer!(Shell);
delegate_keyboard!(Shell);
delegate_layer!(Shell);
delegate_registry!(Shell);
delegate_xdg_shell!(Shell);
delegate_xdg_popup!(Shell);
