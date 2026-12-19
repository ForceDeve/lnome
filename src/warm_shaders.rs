//! lnome: the GPU driver's own shader cache, filled before the desktop needs it.
//!
//! The first time a driver sees a shader it compiles it: about a second for all of niri's, and the
//! compiler's memory (some 60 MB with NVIDIA's) then stays with the program for good. Drivers keep
//! the results on disk, so `niri warm-shaders` compiles them all in a program that ends right
//! after. The installer runs it, and niri itself does at the first login with another driver.

use std::ffi::CStr;
use std::fs::{self, File};
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};
use std::{env, thread};

use anyhow::{ensure, Context as _};
use smithay::backend::allocator::gbm::GbmDevice;
use smithay::backend::drm::DrmNode;
use smithay::backend::egl::{EGLContext, EGLDevice, EGLDisplay};
use smithay::backend::renderer::gles::{ffi, GlesRenderer};
use smithay::utils::DeviceFd;

use crate::render_helpers::{gen_cells, resources, shaders};

/// What the cache was filled for: this build of niri, with this driver.
fn wanted(renderer: &mut GlesRenderer) -> Option<String> {
    let exe = fs::metadata(env::current_exe().ok()?).ok()?;
    let gl = renderer
        .with_context(|gl| unsafe {
            [ffi::RENDERER, ffi::VERSION].map(|what| {
                let s = gl.GetString(what);
                if s.is_null() {
                    return String::new();
                }
                CStr::from_ptr(s.cast()).to_string_lossy().into_owned()
            })
        })
        .ok()?;
    Some(format!(
        "{}\n{}\nniri {} {}\n",
        gl[0],
        gl[1],
        exe.size(),
        exe.mtime()
    ))
}

fn stamp(node: &DrmNode) -> Option<PathBuf> {
    let cache = env::var_os("XDG_CACHE_HOME")
        .filter(|d| !d.is_empty())
        .map(PathBuf::from)
        .or_else(|| Some(Path::new(&env::var_os("HOME")?).join(".cache")))?;
    Some(cache.join(format!("lnome/shaders-{}", node.minor())))
}

/// Has another process fill the cache, if it isn't yet, and waits for it. Whatever goes wrong,
/// niri compiles what's missing itself.
pub fn if_needed(renderer: &mut GlesRenderer, node: &DrmNode) {
    let (Some(wanted), Some(stamp)) = (wanted(renderer), stamp(node)) else {
        return;
    };
    if fs::read_to_string(&stamp).is_ok_and(|was| was == wanted) {
        return;
    }
    // Nowhere to note it down: there's likely no place for the driver's cache either.
    let dir = stamp.parent().unwrap();
    if fs::create_dir_all(dir).is_err() || fs::write(&stamp, "").is_err() {
        return;
    }
    let (Ok(exe), Some(path)) = (env::current_exe(), node.dev_path()) else {
        return;
    };
    let started = Instant::now();
    let child = Command::new(exe)
        .arg("warm-shaders")
        .arg(path)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .spawn();
    let mut child = match child {
        Ok(child) => child,
        Err(err) => {
            warn!("error compiling the shaders ahead: {err}");
            return;
        }
    };
    while started.elapsed() < Duration::from_secs(6) {
        if let Ok(Some(status)) = child.try_wait() {
            info!(
                "compiled the shaders for a new driver or niri in {} ms ({status})",
                started.elapsed().as_millis()
            );
            return;
        }
        thread::sleep(Duration::from_millis(5));
    }
    warn!("compiling the shaders ahead takes too long, going on without");
    let _ = child.kill();
    let _ = child.wait();
}

/// `niri warm-shaders [RENDER NODE]`: without one, for every GPU there is.
pub fn run(node: Option<PathBuf>) -> anyhow::Result<()> {
    let nodes = match node {
        Some(node) => vec![node],
        None => fs::read_dir("/dev/dri")
            .context("no GPU")?
            .flatten()
            .filter(|e| e.file_name().to_string_lossy().starts_with("renderD"))
            .map(|e| e.path())
            .collect(),
    };
    for node in nodes {
        let started = Instant::now();
        match warm(&node) {
            Ok(()) => println!(
                "{}: shaders ready ({} ms)",
                node.display(),
                started.elapsed().as_millis()
            ),
            Err(err) => println!("{}: {err:#}", node.display()),
        }
    }
    Ok(())
}

fn warm(path: &Path) -> anyhow::Result<()> {
    let node = DrmNode::from_path(path).context("not a GPU")?;
    let file = File::options().read(true).write(true).open(path)?;
    let gbm = GbmDevice::new(DeviceFd::from(std::os::fd::OwnedFd::from(file)))?;
    let display = unsafe { EGLDisplay::new(gbm)? };
    ensure!(
        !EGLDevice::device_for_display(&display)?.is_software(),
        "not a real GPU"
    );
    let context = EGLContext::new(&display)?;
    let mut renderer = unsafe { GlesRenderer::new(context)? };
    resources::init(&mut renderer);
    shaders::init(&mut renderer);
    let _ = shaders::scaled_surface(&mut renderer);
    let _ = shaders::cells_surface(&mut renderer);
    gen_cells::warm(&mut renderer);

    if let (Some(wanted), Some(stamp)) = (wanted(&mut renderer), stamp(&node)) {
        // The driver writes its cache as the context goes.
        drop(renderer);
        fs::create_dir_all(stamp.parent().unwrap())?;
        fs::write(stamp, wanted)?;
    }
    Ok(())
}
