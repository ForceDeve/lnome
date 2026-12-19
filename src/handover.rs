//! lnome: from the login screen's niri to the user's without a black screen in between.
//!
//! The login screen's side (`leave`): once somebody has logged in, its last picture stays on the
//! display, held there by `lnome-hold` (lnome-hold/lnome-hold.c tells how), and this niri ends.
//!
//! The session's side (`take`): the same picture is what the desktop starts with, instead of
//! black, and fades into the desktop once that's up. The display is only taken over when there's
//! something to draw. Without a picture (another login screen, a text login) all is as before.

use std::fs::File;
use std::io::{IoSliceMut, Read, Seek, SeekFrom, Write};
use std::mem::MaybeUninit;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::os::linux::net::SocketAddrExt;
use std::os::unix::net::{SocketAddr, UnixStream};
use std::os::unix::process::CommandExt;
use std::process::{Command, Stdio};
use std::time::Duration;

use anyhow::{bail, ensure, Context as _};
use calloop::generic::Generic;
use calloop::timer::{TimeoutAction, Timer};
use calloop::{Interest, Mode, PostAction};
use smithay::backend::allocator::Fourcc;
use smithay::reexports::rustix;
use smithay::utils::Scale;

use crate::backend::Backend;
use crate::niri::State;
use crate::render_helpers::{render_to_vec, RenderCtx, RenderTarget};
use crate::utils::get_monotonic_time;

/// For the login screen's niri: the file in which `lnome-shell --greet` says who logged in and
/// under which name the picture is to be handed over ("NAME UID").
const FILE_ENV: &str = "LNOME_HANDOVER_FILE";
/// For the session's: that name.
const NAME_ENV: &str = "LNOME_HANDOVER";

/// One output's picture: its connector, size and RGBA pixels.
pub struct Picture {
    pub output: String,
    pub size: (i32, i32),
    pub pixels: Vec<u8>,
}

pub struct Handover {
    pub pictures: Vec<Picture>,
    /// When Enter was pressed on the login screen: ms of the monotonic clock.
    pub entered: Option<i64>,
    /// And when this niri got here, by the same clock.
    pub taken: i64,
    /// Open for as long as the old picture is needed on the display.
    _stream: UnixStream,
}

/// The login screen's picture, if this session was started from one that left it.
pub fn take() -> Option<Handover> {
    let name = std::env::var(NAME_ENV).ok()?;
    std::env::remove_var(NAME_ENV);
    match receive(&name) {
        Ok(mut handover) => {
            // The name ends with it.
            handover.entered = name.rsplit('-').next().and_then(|t| t.parse().ok());
            info!(
                "got {} picture(s) from the login screen",
                handover.pictures.len()
            );
            Some(handover)
        }
        Err(err) => {
            warn!("no picture from the login screen: {err:?}");
            None
        }
    }
}

fn receive(name: &str) -> anyhow::Result<Handover> {
    let addr = SocketAddr::from_abstract_name(name)?;
    let stream = UnixStream::connect_addr(&addr).context("error connecting")?;
    stream.set_read_timeout(Some(Duration::from_millis(500)))?;

    let mut text = [0; 2048];
    let (len, files) = receive_with_files(&stream, &mut text)?;
    ensure!(len > 0, "nothing received");
    let text = std::str::from_utf8(&text[..len])?;

    let mut pictures = Vec::new();
    for (line, file) in text.lines().filter(|l| !l.is_empty()).zip(files) {
        // From the right: the name comes first, whatever is in it.
        let mut parts = line.rsplitn(3, ':');
        let (Some(h), Some(w), Some(output)) = (parts.next(), parts.next(), parts.next()) else {
            bail!("unexpected: {line:?}");
        };
        let (w, h): (i32, i32) = (w.parse()?, h.parse()?);
        ensure!(
            (1..=32768).contains(&w) && (1..=32768).contains(&h),
            "unexpected size: {w}x{h}"
        );
        let mut pixels = vec![0; w as usize * h as usize * 4];
        let mut file = File::from(file);
        file.seek(SeekFrom::Start(0))?;
        file.read_exact(&mut pixels)?;
        pictures.push(Picture {
            output: output.to_owned(),
            size: (w, h),
            pixels,
        });
    }

    Ok(Handover {
        pictures,
        entered: None,
        taken: get_monotonic_time().as_millis() as i64,
        _stream: stream,
    })
}

fn receive_with_files(
    stream: &UnixStream,
    buf: &mut [u8],
) -> anyhow::Result<(usize, Vec<OwnedFd>)> {
    use rustix::net::{recvmsg, RecvAncillaryBuffer, RecvAncillaryMessage, RecvFlags};

    let mut space = [MaybeUninit::uninit(); rustix::cmsg_space!(ScmRights(16))];
    let mut ancillary = RecvAncillaryBuffer::new(&mut space);
    let mut iov = [IoSliceMut::new(buf)];
    let res = recvmsg(stream, &mut iov, &mut ancillary, RecvFlags::CMSG_CLOEXEC)?;
    let mut files = Vec::new();
    for msg in ancillary.drain() {
        if let RecvAncillaryMessage::ScmRights(fds) = msg {
            files.extend(fds);
        }
    }
    Ok((res.bytes, files))
}

/// Asked to quit: if somebody has just logged in, leaves with the picture staying on the display.
/// Returns whether that's under way; niri then ends by itself within two seconds.
pub fn leave(state: &mut State) -> bool {
    let Some(path) = std::env::var_os(FILE_ENV) else {
        return false;
    };
    let Ok(text) = std::fs::read_to_string(&path) else {
        return false;
    };
    let _ = std::fs::remove_file(&path);
    match hold(state, &text) {
        Ok(()) => true,
        Err(err) => {
            warn!("can't leave the picture on the display: {err:?}");
            false
        }
    }
}

fn hold(state: &mut State, text: &str) -> anyhow::Result<()> {
    let (name, uid) = text.trim().split_once(' ').context("unexpected request")?;
    let uid: u32 = uid.parse()?;

    let cards = match &state.backend {
        Backend::Tty(tty) => tty.card_fds()?,
        _ => bail!("not on a display of its own"),
    };
    ensure!(!cards.is_empty(), "no graphics card");

    // What the outputs show now, as it'll be drawn again by the next niri.
    let mut outputs = Vec::new();
    let mut files = Vec::new();
    let niri = &mut state.niri;
    niri.update_render_elements(None);
    state
        .backend
        .with_primary_renderer(|renderer| -> anyhow::Result<()> {
            let all: Vec<_> = niri.global_space.outputs().cloned().collect();
            for output in all.into_iter().take(16) {
                let size = output.current_mode().context("no mode")?.size;
                let scale = Scale::from(output.current_scale().fractional_scale());
                let ctx = RenderCtx {
                    renderer: &mut *renderer,
                    target: RenderTarget::Output,
                    xray: None,
                };
                let elements = niri.render_to_vec(ctx, &output, false);
                let pixels = render_to_vec(
                    renderer,
                    size,
                    scale,
                    output.current_transform(),
                    Fourcc::Abgr8888,
                    elements.iter().rev(),
                )?;
                let file =
                    rustix::fs::memfd_create("lnome-picture", rustix::fs::MemfdFlags::CLOEXEC)?;
                let mut file = File::from(file);
                file.write_all(&pixels)?;
                outputs.push(format!("{}:{}:{}", output.name(), size.w, size.h));
                files.push(OwnedFd::from(file));
            }
            Ok(())
        })
        .context("no renderer")??;

    let helper = std::env::current_exe()?.with_file_name("lnome-hold");
    let card_count = cards.len();
    let fds: Vec<OwnedFd> = cards.into_iter().chain(files).collect();
    let mut raw: Vec<RawFd> = fds.iter().map(|fd| fd.as_raw_fd()).collect();
    let mut command = Command::new(helper);
    command
        .arg(name)
        .arg(uid.to_string())
        .arg(card_count.to_string())
        .args(outputs)
        .stdin(Stdio::null())
        .stdout(Stdio::piped());
    // SAFETY: only async-signal-safe calls between fork and exec.
    unsafe {
        command.pre_exec(move || {
            // To 3, 4, 5…, by way of numbers that are out of the way.
            for fd in &mut raw {
                *fd = libc::fcntl(*fd, libc::F_DUPFD_CLOEXEC, 200);
                if *fd < 0 {
                    return Err(std::io::Error::last_os_error());
                }
            }
            for (i, fd) in raw.iter().enumerate() {
                if libc::dup2(*fd, 3 + i as i32) < 0 {
                    return Err(std::io::Error::last_os_error());
                }
            }
            Ok(())
        });
    }
    let mut child = command.spawn().context("error starting lnome-hold")?;
    drop(fds);

    // "ok" once the display is on its console, which needs this niri to let go of it: so the
    // event loop runs on until then.
    let out = OwnedFd::from(child.stdout.take().context("no output")?);
    niri.event_loop
        .insert_source(
            Generic::new(File::from(out), Interest::READ, Mode::Level),
            move |_, file, state| {
                let mut buf = [0; 8];
                // SAFETY: the file isn't replaced or dropped.
                let n = unsafe { file.get_mut() }.read(&mut buf).unwrap_or(0);
                if buf[..n].starts_with(b"ok") {
                    info!("the picture stays on the display; leaving");
                    // At once, without cleaning up: that would take the picture off the display.
                    unsafe { libc::_exit(0) };
                }
                warn!("lnome-hold gave up");
                state.niri.stop_signal.stop();
                Ok(PostAction::Remove)
            },
        )
        .map_err(|err| anyhow::anyhow!("{err}"))?;
    let timer = Timer::from_duration(Duration::from_secs(2));
    let _ = niri.event_loop.insert_source(timer, |_, _, state| {
        warn!("lnome-hold doesn't answer");
        state.niri.stop_signal.stop();
        TimeoutAction::Drop
    });
    Ok(())
}
