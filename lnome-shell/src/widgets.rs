//! Widgets on the desktop are a program of their own, `lnome-widgets` (C, `lnome-widgets/`). The shell
//! only runs it, and only while `~/.config/lnome/widgets.ini` has a widget in it: with none, nothing of
//! it is there. A crash of it (or of a widget) doesn't touch the shell.

use std::os::unix::process::CommandExt;
use std::process::{Child, Command};
use std::sync::mpsc::{self, RecvTimeoutError, Sender};
use std::time::{Duration, Instant};

use tracing::{info, warn};

#[derive(Default)]
pub struct Widgets {
    /// The thread that runs the program, told where to: `None` stops it.
    runner: Option<Sender<String>>,
    output: String,
}

/// A widget is a group of widgets.ini, named for it: `[clock-1]`.
fn any() -> bool {
    let path = lnome_monitors::config_home().join("lnome/widgets.ini");
    std::fs::read_to_string(path).is_ok_and(|t| has_widget(&t))
}

fn has_widget(text: &str) -> bool {
    text.lines().any(|l| {
        let l = l.trim();
        l.starts_with('[') && l.ends_with(']')
    })
}

impl Widgets {
    /// Runs or stops the program, as widgets.ini has widgets or not; on another display if the main
    /// one changed.
    pub fn update(&mut self, output: Option<&str>) {
        let output = output.unwrap_or_default();
        if !any() {
            if self.runner.take().is_some() {
                info!("no widgets: lnome-widgets stops");
            }
            return;
        }
        if let Some(tx) = &self.runner {
            if self.output == output || tx.send(output.to_owned()).is_ok() {
                output.clone_into(&mut self.output);
                return;
            }
        }
        let (tx, rx) = mpsc::channel();
        let first = output.to_owned();
        output.clone_into(&mut self.output);
        match std::thread::Builder::new().name("widgets".into()).spawn(move || run(first, &rx)) {
            Ok(_) => self.runner = Some(tx),
            Err(err) => warn!("widgets thread: {err}"),
        }
    }
}

fn start(output: &str) -> std::io::Result<Child> {
    let mut cmd = Command::new(crate::media::own_program("lnome-widgets"));
    if !output.is_empty() {
        cmd.arg("--output").arg(output);
    }
    // SAFETY: only async-signal-safe calls between fork and exec. The shell gone, so is this one
    // (the thread that starts it lives as long as it does).
    unsafe {
        cmd.pre_exec(|| {
            libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGTERM);
            Ok(())
        });
    }
    cmd.spawn()
}

fn run(mut output: String, rx: &mpsc::Receiver<String>) {
    let mut failed = 0;
    while failed < 5 {
        let since = Instant::now();
        let mut child = match start(&output) {
            Ok(c) => c,
            Err(err) => {
                warn!("lnome-widgets: {err}");
                return;
            }
        };
        info!("lnome-widgets started");
        loop {
            match rx.recv_timeout(Duration::from_secs(5)) {
                Err(RecvTimeoutError::Timeout) => match child.try_wait() {
                    Ok(None) => {}
                    other => {
                        warn!("lnome-widgets ended: {other:?}");
                        failed = if since.elapsed() > Duration::from_secs(300) { 1 } else { failed + 1 };
                        break;
                    }
                },
                msg => {
                    // SAFETY: our own child, not waited for yet.
                    unsafe { libc::kill(child.id() as i32, libc::SIGTERM) };
                    let _ = child.wait();
                    match msg {
                        Ok(o) => output = o,
                        Err(_) => return, // no widgets any more
                    }
                    break;
                }
            }
        }
    }
    warn!("lnome-widgets keeps ending: not started again until widgets.ini has none, then some");
    while rx.recv().is_ok() {}
}

#[cfg(test)]
mod tests {
    #[test]
    fn counts_widgets() {
        assert!(!super::has_widget(""));
        assert!(!super::has_widget("# nothing\n"));
        assert!(super::has_widget("[clock-1]\ntype=clock\n"));
    }
}
