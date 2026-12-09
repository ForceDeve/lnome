//! Which windows are where, from niri's events: whether a window on an output's visible workspace
//! reaches under the top bar's pills. With "Keep windows below it" off (lnome Settings → Top Bar),
//! the bar then hides like the dock, so its pills don't sit on the window's close and minimise
//! buttons (main.rs, `update_bar`).

use std::collections::HashMap;

use niri_ipc::{Event, WindowLayout};
use tiny_skia::Rect;

#[derive(Default)]
pub struct Cover {
    /// Workspace id → (output name, whether it's the one shown on that output).
    workspaces: HashMap<u64, (Option<String>, bool)>,
    /// Window id → (workspace id, layout).
    windows: HashMap<u64, (Option<u64>, WindowLayout)>,
    /// The overview shrinks every window: nothing is under the bar then.
    overview: bool,
}

impl Cover {
    /// Applies a compositor event; true if it may change what covers the bar.
    pub fn on_event(&mut self, event: &Event) -> bool {
        match event {
            Event::WorkspacesChanged { workspaces } => {
                self.workspaces = workspaces.iter().map(|w| (w.id, (w.output.clone(), w.is_active))).collect();
            }
            Event::WorkspaceActivated { id, .. } => {
                let output = self.workspaces.get(id).and_then(|(o, _)| o.clone());
                for (wid, (o, active)) in &mut self.workspaces {
                    if *o == output {
                        *active = wid == id;
                    }
                }
            }
            Event::WindowsChanged { windows } => {
                self.windows = windows.iter().map(|w| (w.id, (w.workspace_id, w.layout.clone()))).collect();
            }
            Event::WindowOpenedOrChanged { window } => {
                self.windows.insert(window.id, (window.workspace_id, window.layout.clone()));
            }
            Event::WindowClosed { id } => {
                self.windows.remove(id);
            }
            Event::WindowLayoutsChanged { changes } => {
                for (id, layout) in changes {
                    if let Some((_, l)) = self.windows.get_mut(id) {
                        *l = layout.clone();
                    }
                }
            }
            Event::OverviewOpenedOrClosed { is_open } => self.overview = *is_open,
            _ => return false,
        }
        true
    }

    /// Whether a window on the workspace shown on `output` (any output if `None`) overlaps one of
    /// `rects` (logical pixels from the output's top left; with no space kept for the bar, that's
    /// where niri's workspace view starts too).
    pub fn covers(&self, output: Option<&str>, rects: &[Rect]) -> bool {
        if self.overview {
            return false;
        }
        self.windows.values().any(|(ws, layout)| {
            let shown = ws
                .and_then(|id| self.workspaces.get(&id))
                .is_some_and(|(o, active)| *active && (output.is_none() || o.as_deref() == output));
            let Some((x, y)) = layout.tile_pos_in_workspace_view else { return false };
            let (w, h) = layout.tile_size;
            shown
                && rects.iter().any(|r| {
                    // A pixel of slack, so a window that only touches a pill's edge doesn't count.
                    (x as f32) < r.right() - 1.
                        && (x + w) as f32 > r.left() + 1.
                        && (y as f32) < r.bottom() - 1.
                        && (y + h) as f32 > r.top() + 1.
                })
        })
    }
}

#[cfg(test)]
mod tests {
    use niri_ipc::{Window, Workspace};

    use super::*;

    fn window(id: u64, ws: u64, pos: (f64, f64), size: (f64, f64)) -> Window {
        Window {
            id,
            title: None,
            app_id: None,
            pid: None,
            workspace_id: Some(ws),
            is_focused: false,
            is_floating: false,
            is_urgent: false,
            layout: WindowLayout {
                pos_in_scrolling_layout: None,
                tile_size: size,
                window_size: (size.0 as i32, size.1 as i32),
                tile_pos_in_workspace_view: Some(pos),
                window_offset_in_tile: (0., 0.),
            },
            focus_timestamp: None,
        }
    }

    fn workspace(id: u64, output: &str, active: bool) -> Workspace {
        Workspace {
            id,
            idx: id as u8,
            name: None,
            output: Some(output.into()),
            is_urgent: false,
            is_active: active,
            is_focused: active,
            active_window_id: None,
        }
    }

    #[test]
    fn covered_only_by_shown_windows_under_a_pill() {
        let mut c = Cover::default();
        c.on_event(&Event::WorkspacesChanged {
            workspaces: vec![workspace(1, "DP-1", true), workspace(2, "DP-1", false), workspace(3, "HDMI-A-1", true)],
        });
        let status = [Rect::from_xywh(1600., 4., 300., 28.).unwrap()];
        // Below the bar: not covered.
        c.on_event(&Event::WindowOpenedOrChanged { window: window(10, 1, (8., 60.), (900., 800.)) });
        assert!(!c.covers(Some("DP-1"), &status));
        // A maximized window from the top, on another workspace or another output: not covered.
        c.on_event(&Event::WindowOpenedOrChanged { window: window(11, 2, (0., 0.), (1920., 1080.)) });
        c.on_event(&Event::WindowOpenedOrChanged { window: window(12, 3, (0., 0.), (1920., 1080.)) });
        assert!(!c.covers(Some("DP-1"), &status));
        // Its workspace is shown now: covered.
        c.on_event(&Event::WorkspaceActivated { id: 2, focused: true });
        assert!(c.covers(Some("DP-1"), &status));
        // The overview is open: not.
        c.on_event(&Event::OverviewOpenedOrClosed { is_open: true });
        assert!(!c.covers(Some("DP-1"), &status));
        c.on_event(&Event::OverviewOpenedOrClosed { is_open: false });
        c.on_event(&Event::WindowClosed { id: 11 });
        assert!(!c.covers(Some("DP-1"), &status));
    }
}
