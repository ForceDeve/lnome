#[macro_use]
extern crate tracing;

use std::fmt::Write as _;
use std::fs::File;
use std::io::{self, Write};
use std::os::fd::FromRawFd;
use std::path::PathBuf;
use std::process::Command;
use std::sync::atomic::Ordering;
use std::{env, mem};

use calloop::EventLoop;
use clap::{CommandFactory, Parser};
use clap_complete::Shell;
use clap_complete_nushell::Nushell;
use directories::ProjectDirs;
use niri::cli::{Cli, CompletionShell, Sub};
#[cfg(feature = "dbus")]
use niri::dbus;
use niri::ipc::client::handle_msg;
use niri::niri::State;
use niri::utils::spawning::{
    spawn, spawn_sh, store_and_increase_nofile_rlimit, CHILD_DISPLAY, CHILD_ENV,
    REMOVE_ENV_RUST_BACKTRACE, REMOVE_ENV_RUST_LIB_BACKTRACE,
};
use niri::utils::{cause_panic, version, watcher, xwayland, IS_SYSTEMD_SERVICE};
use niri_config::{Config, ConfigPath};
use niri_ipc::socket::SOCKET_PATH_ENV;
use sd_notify::NotifyState;
use smithay::reexports::wayland_server::Display;
use tracing_subscriber::EnvFilter;

const DEFAULT_LOG_FILTER: &str = "niri=debug,smithay::backend::renderer::gles=error";

#[cfg(feature = "profile-with-tracy-allocations")]
#[global_allocator]
static GLOBAL: tracy_client::ProfiledAllocator<std::alloc::System> =
    tracy_client::ProfiledAllocator::new(std::alloc::System, 100);

fn main() -> Result<(), Box<dyn std::error::Error>> {
    // Set backtrace defaults if not set.
    if env::var_os("RUST_BACKTRACE").is_none() {
        env::set_var("RUST_BACKTRACE", "1");
        REMOVE_ENV_RUST_BACKTRACE.store(true, Ordering::Relaxed);
    }
    if env::var_os("RUST_LIB_BACKTRACE").is_none() {
        env::set_var("RUST_LIB_BACKTRACE", "0");
        REMOVE_ENV_RUST_LIB_BACKTRACE.store(true, Ordering::Relaxed);
    }

    let directives = env::var("RUST_LOG").unwrap_or_else(|_| DEFAULT_LOG_FILTER.to_owned());
    let env_filter = EnvFilter::builder().parse_lossy(directives);
    tracing_subscriber::fmt()
        .compact()
        .with_writer(io::stderr)
        .with_env_filter(env_filter)
        .with_ansi_sanitization(false)
        .init();

    if env::var_os("NOTIFY_SOCKET").is_some() {
        IS_SYSTEMD_SERVICE.store(true, Ordering::Relaxed);

        #[cfg(not(feature = "systemd"))]
        warn!(
            "running as a systemd service, but systemd support is compiled out. \
             Are you sure you did not forget to set `--features systemd`?"
        );
    }

    let cli = Cli::parse();

    if cli.session {
        // If we're starting as a session, assume that the intention is to start on a TTY unless
        // this is a WSL environment. Remove DISPLAY, WAYLAND_DISPLAY or WAYLAND_SOCKET from our
        // environment if they are set, since they will cause the winit backend to be selected
        // instead.
        if env::var_os("WSL_DISTRO_NAME").is_none() {
            if env::var_os("DISPLAY").is_some() {
                warn!("running as a session but DISPLAY is set, removing it");
                env::remove_var("DISPLAY");
            }
            if env::var_os("WAYLAND_DISPLAY").is_some() {
                warn!("running as a session but WAYLAND_DISPLAY is set, removing it");
                env::remove_var("WAYLAND_DISPLAY");
            }
            if env::var_os("WAYLAND_SOCKET").is_some() {
                warn!("running as a session but WAYLAND_SOCKET is set, removing it");
                env::remove_var("WAYLAND_SOCKET");
            }
        }

        // Set the current desktop for xdg-desktop-portal.
        // lnome: Debian 12 workaround (lnome-plan/debian12-workarounds.md #7): its
        // xdg-desktop-portal 1.16 ignores portals.conf and picks backends by their UseIn=gnome,
        // so lnome also claims GNOME. On xdg-desktop-portal >= 1.17 use just "lnome" (see
        // resources/lnome-portals.conf).
        env::set_var("XDG_CURRENT_DESKTOP", "lnome:GNOME");
        // Ensure the session type is set to Wayland for xdg-autostart and Qt apps.
        env::set_var("XDG_SESSION_TYPE", "wayland");
    }

    // Handle subcommands.
    if let Some(subcommand) = cli.subcommand {
        match subcommand {
            Sub::Validate { config } => {
                tracy_client::Client::start();

                config_path(config).load().config?;
                info!("config is valid");
                return Ok(());
            }
            Sub::Msg { msg, json } => {
                handle_msg(msg, json)?;
                return Ok(());
            }
            Sub::WarmShaders { node } => {
                niri::warm_shaders::run(node)?;
                return Ok(());
            }
            Sub::Panic => cause_panic(),
            Sub::Completions { shell } => {
                match shell {
                    CompletionShell::Nushell => {
                        clap_complete::generate(
                            Nushell,
                            &mut Cli::command(),
                            "niri",
                            &mut io::stdout(),
                        );
                    }
                    other => {
                        let generator = Shell::try_from(other).unwrap();
                        clap_complete::generate(
                            generator,
                            &mut Cli::command(),
                            "niri",
                            &mut io::stdout(),
                        );
                    }
                }
                return Ok(());
            }
        }
    }

    // Needs to be done before starting Tracy, so that it applies to Tracy's threads.
    niri::utils::signals::block_early().unwrap();

    // Avoid starting Tracy for the `niri msg` code path since starting/stopping Tracy is a bit
    // slow.
    tracy_client::Client::start();

    info!("starting version {}", &version());
    let began = std::time::Instant::now();

    // Load the config.
    let config_path = config_path(cli.config);
    env::remove_var("NIRI_CONFIG");

    // Create the main event loop.
    let mut event_loop = EventLoop::<State>::try_new().unwrap();

    // lnome: a session on a display of its own (as State::new decides it) gets ahead where it can.
    // In this order: no variable may be added while other threads may be reading them.
    let on_a_display = cli.session
        && env::var_os("WAYLAND_DISPLAY").is_none()
        && env::var_os("WAYLAND_SOCKET").is_none()
        && env::var_os("DISPLAY").is_none();
    let handover = cli.session.then(niri::handover::take).flatten();
    let mut early = false;
    if on_a_display {
        match niri::niri::open_sockets_early(&event_loop.handle()) {
            Ok(()) => early = true,
            Err(err) => warn!("error opening the sockets early: {err:?}"),
        }
        // CursorManager sets these meanwhile: that must be a change, not an addition.
        for (name, value) in [("XCURSOR_THEME", "default"), ("XCURSOR_SIZE", "24")] {
            if env::var_os(name).is_none() {
                env::set_var(name, value);
            }
        }
        niri::backend::tty::prepare_early();
    }

    let (config_created_at, config_load_result) = config_path.load_or_create();
    let config_errored = config_load_result.config.is_err();
    let mut config = config_load_result.config.unwrap_or_else(|err| {
        warn!("{err:?}");
        Config::load_default()
    });
    let config_includes = config_load_result.includes;

    let spawn_at_startup = mem::take(&mut config.spawn_at_startup);
    let spawn_sh_at_startup = mem::take(&mut config.spawn_sh_at_startup);
    *CHILD_ENV.write().unwrap() = mem::take(&mut config.environment);

    store_and_increase_nofile_rlimit();

    // Handle Ctrl+C and other signals.
    niri::utils::signals::listen(&event_loop.handle());

    // Create the compositor.
    let display = Display::new().unwrap();

    // Increase the buffer size so that it's harder to crash a frozen client with a 1000 Hz mouse.
    set_default_max_buffer_size(&display, 1024 * 1024);

    // lnome: at login the wallpaper and the top bar are all there is to see, so they come first:
    // started already here, they load while the graphics card is being set up. Everything else
    // waits until they're shown (lift_curtain).
    let curtain = env::var("LNOME_CURTAIN").ok();
    let is_in = |command: &[String], names: &[&str]| {
        command.iter().any(|c| names.iter().any(|n| c.contains(n)))
    };
    let has_shell = spawn_at_startup
        .iter()
        .any(|e| is_in(&e.command, &["lnome-shell"]));
    let curtain = curtain.as_deref() == Some("1")
        || (curtain.as_deref() != Some("0") && cli.session && has_shell);
    let (mut first, mut later) = (Vec::new(), Vec::new());
    for elem in spawn_at_startup {
        let seen = ["lnome-shell", "lnome-wallpaper", "lnome-nightlight"];
        if curtain && is_in(&elem.command, &seen) {
            first.push(elem.command);
        } else {
            later.push(elem.command);
        }
    }
    if early {
        for command in mem::take(&mut first) {
            spawn(command, None);
        }
    }

    let mut state = State::new(
        config,
        event_loop.handle(),
        event_loop.get_signal(),
        display,
        false,
        true,
        cli.session,
    )
    .unwrap();

    // Set WAYLAND_DISPLAY for children.
    let socket_name = state.niri.socket_name.as_deref().unwrap();
    env::set_var("WAYLAND_DISPLAY", socket_name);
    info!(
        "listening on Wayland socket: {}",
        socket_name.to_string_lossy()
    );

    // Set NIRI_SOCKET for children.
    if let Some(ipc) = &state.niri.ipc_server {
        let socket_path = ipc.socket_path.as_deref().unwrap();
        env::set_var(SOCKET_PATH_ENV, socket_path);
        info!("IPC listening on: {}", socket_path.to_string_lossy());
    }

    // Setup xwayland-satellite integration.
    xwayland::satellite::setup(&mut state);
    if let Some(satellite) = &state.niri.satellite {
        let name = satellite.display_name();
        *CHILD_DISPLAY.write().unwrap() = Some(name.to_owned());
        env::set_var("DISPLAY", name);
        info!("listening on X11 socket: {name}");
    } else {
        // Avoid spawning children in the host X11.
        env::remove_var("DISPLAY");
    }

    // We're starting as a session. Import our variables. (On a thread: it takes a while, and only
    // what starts after the desktop is up needs them.)
    let import = cli.session.then(|| std::thread::spawn(import_environment));

    // lnome: nothing of this can be seen, so with a curtain it waits until the desktop is.
    let session = cli.session;
    let services = move |state: &mut State| {
        if let Some(import) = import {
            let _ = import.join();
        }
        if session {
            // Inhibit power key handling so we can suspend on it.
            #[cfg(feature = "dbus")]
            if !state.niri.config.borrow().input.disable_power_key_handling {
                if let Err(err) = state.niri.inhibit_power_key() {
                    warn!("error inhibiting power key: {err:?}");
                }
            }
        }

        #[cfg(feature = "dbus")]
        dbus::DBusServers::start(state, session);

        #[cfg(feature = "dbus")]
        if session {
            state.niri.a11y.start();
        }
    };

    // With a curtain, that's once the desktop is up: systemd then starts the autostart programs.
    let notify_ready = || {
        if env::var_os("NIRI_DISABLE_SYSTEM_MANAGER_NOTIFY").is_some_and(|x| x == "1") {
            return;
        }
        // Notify systemd we're ready.
        if let Err(err) = sd_notify::notify(&[NotifyState::Ready]) {
            warn!("error notifying systemd: {err:?}");
        };

        // Send ready notification to the NOTIFY_FD file descriptor.
        if let Err(err) = notify_fd() {
            warn!("error notifying fd: {err:?}");
        }
    };

    watcher::setup(&mut state, &config_path, config_includes);

    // lnome: dark until the wallpaper and the top bar are up, at most a few seconds (lift_curtain).
    if curtain {
        if let Some(handover) = handover {
            state.show_handover(handover);
        }
        state.niri.startup_curtain =
            Some(std::time::Instant::now() + std::time::Duration::from_secs(4));
        state
            .niri
            .event_loop
            .insert_source(
                calloop::timer::Timer::from_duration(std::time::Duration::from_secs(4)),
                |_, _, state| {
                    state.lift_curtain(true);
                    calloop::timer::TimeoutAction::Drop
                },
            )
            .unwrap();
    }

    // Spawn commands from cli and auto-start.
    spawn(cli.command, None);

    for command in first {
        spawn(command, None);
    }
    let ready = began.elapsed().as_millis();
    let fading = state.niri.startup_curtain.is_some();
    let start_rest = move |state: &mut State| {
        // (`ready`: up to here, with the first frame about to be drawn.)
        info!(
            "startup: ready after {ready} ms, desktop up after {} ms",
            began.elapsed().as_millis() - if fading { 320 } else { 0 }
        );
        services(state);
        for command in later {
            spawn(command, None);
        }
        for elem in spawn_sh_at_startup {
            spawn_sh(elem.command, None);
        }
        notify_ready();
    };
    if state.niri.startup_curtain.is_some() {
        state.niri.after_curtain.push(Box::new(start_rest));
    } else {
        start_rest(&mut state);
    }

    // Show the config error notification right away if needed.
    if config_errored {
        state.niri.config_error_notification.show();
        state.ipc_config_loaded(true);
    } else if let Some(path) = config_created_at {
        state.niri.config_error_notification.show_created(path);
    }

    // lnome: the login screen shows this wallpaper: as it is soon after logging in (in case the
    // power goes), when the screen is locked, and at the end.
    let login = env::var_os("LNOME_GREETER_BACKGROUNDS").map(PathBuf::from);
    let login = login.or_else(|| {
        cli.session
            .then(|| "/var/lib/lnome-greeter/backgrounds".into())
    });
    state.niri.login_backgrounds = login.filter(|dir| dir.is_dir());
    let soon = calloop::timer::Timer::from_duration(std::time::Duration::from_secs(20));
    let _ = event_loop.handle().insert_source(soon, |_, _, state| {
        state
            .backend
            .with_primary_renderer(|renderer| state.niri.publish_wallpaper(renderer, false));
        calloop::timer::TimeoutAction::Drop
    });

    // Run the compositor.
    event_loop
        .run(None, &mut state, |state| {
            state.refresh_and_flush_clients();
            niri::frame_stats::maybe_report();
        })
        .unwrap();

    state
        .backend
        .with_primary_renderer(|renderer| state.niri.publish_wallpaper(renderer, true));

    Ok(())
}

fn import_environment() {
    let variables = [
        "WAYLAND_DISPLAY",
        "DISPLAY",
        "XDG_CURRENT_DESKTOP",
        "XDG_SESSION_TYPE",
        SOCKET_PATH_ENV,
    ]
    .join(" ");

    let mut init_system_import = String::new();
    if cfg!(feature = "systemd") {
        write!(
            init_system_import,
            "systemctl --user import-environment {variables};"
        )
        .unwrap();
    }
    if cfg!(feature = "dinit") {
        write!(init_system_import, "dinitctl setenv {variables};").unwrap();
    }

    let rv = Command::new("/bin/sh")
        .args([
            "-c",
            &format!(
                "{init_system_import}\
                 hash dbus-update-activation-environment 2>/dev/null && \
                 dbus-update-activation-environment {variables}"
            ),
        ])
        .spawn();
    // Wait for the import process to complete, otherwise services will start too fast without
    // environment variables available.
    match rv {
        Ok(mut child) => match child.wait() {
            Ok(status) => {
                if !status.success() {
                    warn!("import environment shell exited with {status}");
                }
            }
            Err(err) => {
                warn!("error waiting for import environment shell: {err:?}");
            }
        },
        Err(err) => {
            warn!("error spawning shell to import environment: {err:?}");
        }
    }
}

fn env_config_path() -> Option<PathBuf> {
    env::var_os("NIRI_CONFIG")
        .filter(|x| !x.is_empty())
        .map(PathBuf::from)
}

fn default_config_path() -> Option<PathBuf> {
    // lnome: own config dir, so lnome and a real niri install don't share a config.
    let Some(dirs) = ProjectDirs::from("", "", "lnome") else {
        warn!("error retrieving home directory");
        return None;
    };

    let mut path = dirs.config_dir().to_owned();
    path.push("config.kdl");
    Some(path)
}

fn system_config_path() -> PathBuf {
    // lnome: own system config path.
    PathBuf::from("/etc/lnome/config.kdl")
}

fn config_path(cli_path: Option<PathBuf>) -> ConfigPath {
    if let Some(explicit) = cli_path.or_else(env_config_path) {
        return ConfigPath::Explicit(explicit);
    }

    let system_path = system_config_path();

    if let Some(user_path) = default_config_path() {
        ConfigPath::Regular {
            user_path,
            system_path,
        }
    } else {
        // Couldn't find the home directory, or whatever.
        ConfigPath::Explicit(system_path)
    }
}

fn notify_fd() -> anyhow::Result<()> {
    let fd = match env::var("NOTIFY_FD") {
        Ok(notify_fd) => notify_fd.parse()?,
        Err(env::VarError::NotPresent) => return Ok(()),
        Err(err) => return Err(err.into()),
    };
    env::remove_var("NOTIFY_FD");
    let mut notif = unsafe { File::from_raw_fd(fd) };
    notif.write_all(b"READY=1\n")?;
    Ok(())
}

// The wayland-server crate has set_default_max_buffer_size() under a libwayland_1_23 feature, but
// this hard-requires libwayland-server >= 1.23 which is not present on e.g. Ubuntu 24.04. Since
// calling this is an optional enhancement, do it optionally at runtime.
fn set_default_max_buffer_size(display: &Display<State>, size: usize) {
    use std::ffi::c_void;

    unsafe {
        // RTLD_NOLOAD ensures we only get a handle to the libwayland-server that wayland-rs has
        // already loaded into this process, rather than potentially pulling in a different copy.
        let lib = libc::dlopen(
            c"libwayland-server.so.0".as_ptr(),
            libc::RTLD_LAZY | libc::RTLD_NOLOAD,
        );
        if lib.is_null() {
            // It's not really expected that this can happen, maybe if some distro changes the
            // library name?
            warn!("cannot set default max buffer size: libwayland-server.so.0 is not loaded");
            return;
        }

        let sym = libc::dlsym(lib, c"wl_display_set_default_max_buffer_size".as_ptr());
        if sym.is_null() {
            // Expected on libwayland-server < 1.23.
            trace!("wl_display_set_default_max_buffer_size is missing; skipping");
        } else {
            let func: unsafe extern "C" fn(*mut c_void, libc::size_t) = std::mem::transmute(sym);
            let display_ptr = display.handle().backend_handle().display_ptr();
            func(display_ptr.cast(), size);
        }

        libc::dlclose(lib);
    }
}
