//! lnome: niri's shaders, compiled before the desktop needs them.
//!
//! The first time a driver sees a shader it compiles it: about 0.4 s for all of niri's, and the
//! compiler's memory (30 to 60 MB with NVIDIA's) then stays with the program for good. So they're
//! kept on disk (smithay's shaders/store.rs), and it's `niri warm-shaders` that compiles them, a
//! program that ends right after. The installer runs it, and niri itself does when one is missing:
//! at the first login with another driver, say.

use std::fs::{self, File};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};
use std::{env, thread};

use anyhow::{ensure, Context as _};
use smithay::backend::allocator::gbm::GbmDevice;
use smithay::backend::drm::DrmNode;
use smithay::backend::egl::{EGLContext, EGLDevice, EGLDisplay};
use smithay::backend::renderer::gles::{forget_unused_programs, keep_programs_in, GlesRenderer};
use smithay::utils::DeviceFd;

use crate::render_helpers::{gen_cells, resources, shaders};

/// How long a shader nobody needed is kept: those of an older niri or driver.
const KEEP: Duration = Duration::from_secs(30 * 24 * 60 * 60);

fn store() -> Option<PathBuf> {
    let cache = env::var_os("XDG_CACHE_HOME")
        .filter(|d| !d.is_empty())
        .map(PathBuf::from)
        .or_else(|| Some(Path::new(&env::var_os("HOME")?).join(".cache")))?;
    Some(cache.join("lnome/shaders"))
}

/// Uses the shaders on disk from now on. To be called before there's a renderer.
pub fn use_store(node: &DrmNode) {
    let (Some(dir), Some(node)) = (store(), node.dev_path()) else {
        return;
    };
    keep_programs_in(
        dir,
        Some(Box::new(move |dir| compile_elsewhere(dir, &node))),
    );
}

/// Has another process compile them all, and waits for it. Whatever goes wrong, niri compiles
/// what's missing itself.
fn compile_elsewhere(dir: &Path, node: &Path) {
    // Nowhere to keep them: it would be for nothing.
    let probe = dir.join(".writable");
    if fs::create_dir_all(dir).is_err() || fs::write(&probe, "").is_err() {
        return;
    }
    let _ = fs::remove_file(probe);
    let Ok(exe) = env::current_exe() else {
        return;
    };
    let started = Instant::now();
    let child = Command::new(exe)
        .arg("warm-shaders")
        .arg(node)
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
    if let Some(dir) = store() {
        keep_programs_in(dir, None);
    }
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
    forget_unused_programs(KEEP);
    Ok(())
}

fn warm(path: &Path) -> anyhow::Result<()> {
    DrmNode::from_path(path).context("not a GPU")?;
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
    Ok(())
}
