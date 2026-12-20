# niri audit: findings to choose from

Read-only research; nothing here is fixed yet. Once the research is done, we pick what to fix.
Sizes are estimates, not measurements. Line numbers are from commit f89eb0125. "Checked" = confirmed in the real code.
Cost of a round (2 Sonnet readers + checking): about 5 % of a 5-hour limit, as reported by the owner.

## Round 1 (2026-12-20): refresh/redraw, and sending a frame to the screen

| # | Finding | Where | How often | Fix | Gain | Risk | Status |
|---|---|---|---|---|---|---|---|
| 1.1 | What's visible/covered is worked out twice (also `geometry()` 3x per element in one loop) | smithay `drm/compositor/mod.rs:1859`, `renderer/damage/mod.rs:554` | every redraw | pass the first result on; at least compute geometry once | small-medium | low-medium | checked |
| 1.2 | Background draw lists for xray are built twice and thrown away, though nothing in the config uses xray | `src/niri.rs:5244` (called at 4942) | every redraw and screencast frame | fill only if something can use xray (careful: offscreens need it filled before `render_inner`) | small-medium | low-medium | checked |
| 1.3 | Damage blob made for the driver although the plane lacks FB_DAMAGE_CLIPS (GTX 1650, nvidia-drm: 0 of 12 planes) | smithay `drm/compositor/mod.rs:2314`, also 3977 | every redraw with damage | look the property up once per plane, skip if missing | small | low | checked |
| 1.4 | Full hit test under the pointer with no "nothing changed" check | `src/niri.rs:1307`, `contents_under` 3830 | every refresh (1.7-3.7x per redraw) | skip if pointer and scene are unchanged | small | medium-high: stale hover/click target | partly checked; advice: leave |
| 1.5 | Crumbs: vblank text for a profiler that's not built in; on-demand VRR lookup; dummy `Output` per fallback timer; `id.clone()` that could be a move | `src/backend/tty.rs:2100`, `src/niri.rs:5551`, `src/niri.rs:5964`, smithay `drm/compositor/mod.rs:2288` | up to 60/s | remove or reuse | tiny | low | checked |
| 1.6 | Outputs/scale of a client-drawn cursor are sent again without checking for changes | `src/niri.rs:4500` | every refresh while such a cursor shows | remember the last values | tiny | low | guess |

Dropped: "Vec shrunk and regrown every frame" in the damage tracker (mostly wrong: clone and steady sizes don't reallocate).
Overall guess for 1.1-1.3: 5-10 % of niri's own CPU, i.e. under 1 % of a core.

## Round 2 (2026-12-20): an app sends a new picture, and drawing

Driver cost measured with `niri-audit/gl-cost-test.c` (off screen, 12 textured draws per 60 Hz frame made the way smithay makes them,
GTX 1650, balanced, two runs, medians): as now 555-560 us; without fences 283-287; also without repeated state 196-213;
4 extra eglMakeCurrent +20; 2 EGLImage re-imports +78-81. It imitates niri, it isn't niri: real frames may draw fewer pictures,
so the number of draws per real frame must be counted before promising a gain.

| # | Finding | Where | How often | Fix | Gain | Risk | Status |
|---|---|---|---|---|---|---|---|
| 2.1 | A GPU fence is made, waited on and deleted for every textured draw (and every upload). Only needed with several contexts sharing textures; lnome never creates a shared one | smithay `gles/mod.rs:2961`, also 984, 1078, 1155, 2451; `gles/texture.rs:92` | every textured draw | only when `egl.is_shared()` | **big: ~23 us per draw (measured), about half of the test's draw cost** | low-medium | checked, measured |
| 2.2 | GL state set again though unchanged: filters, program, sampler, quad attributes, unbinding | smithay `gles/mod.rs:2864`, draw_solid 2567 | every draw | remember the current state in the renderer | **medium: ~6-8 us per draw (measured)** | medium: lnome's own shaders share this state | checked, measured |
| 2.3 | A known app buffer is attached to its texture again on every commit | smithay `gles/mod.rs:1303` | every GPU-drawn app frame | skip for known buffers | **medium: ~40 us per app frame (measured)** | medium-high: some drivers may need it to see new content; test with Helium, video, games | checked, measured; need not proven |
| 2.4 | `eglMakeCurrent` even when already current | smithay `egl/context.rs:395` | several per frame | return early if current | small: ~5 us per call (measured) | low | checked |
| 2.5 | Renderer clean-up runs twice per frame | smithay `gles/mod.rs:2460`, `multigpu/mod.rs:1633` | every frame | skip the second | small | low | checked |
| 2.6 | Multi-GPU wrapper with one GPU: damage collected for nobody, double locks and lookups per draw | smithay `multigpu/mod.rs:1484, 1922, 2030` | per draw/frame | skip when there's no copy target | small | low-medium | reader only |
| 2.7 | Framebuffer made and checked again on every off-screen bind | smithay `gles/mod.rs:754` | animations, blur | keep it with the texture | small, only in animations | medium | reader only |
| 2.8 | Every commit of a mapped window queues a redraw, even if the window can't be seen | `src/handlers/compositor.rs:395`, 329, and the subsurface path below it | per commit of a hidden window (their frame callbacks are already throttled) | skip if not visible on that output | none to medium, depends on the app | medium: a missed redraw shows stale content | checked; how often is unknown |
| 2.9 | Border, ring and shadow settings merged again on every commit | `src/layout/tile.rs:395` | per commit | only when rules/options/scale change | tiny | medium | checked |
| 2.10 | Root-surface map rewritten per commit; full scan of it per destroyed surface | `src/handlers/compositor.rs:82`, 510 | per commit / per destroyed surface | insert only if different; look up instead of scan | tiny | low | checked |
| 2.11 | Popup list built per commit and frame without popups; opaque regions rebuilt per buffer; texture wrap set per upload | `src/handlers/compositor.rs:373`, smithay `utils/wayland.rs:215`, `gles/mod.rs:938` | per commit | skip if unchanged | tiny | low-medium | reader only |

## Not read yet
Rest of `niri.rs` and `tty.rs`, layout (scrolling, workspaces, floating), input, render helpers and shaders, protocols and IPC,
screencasting, UI, config, D-Bus, utils, and the rest of smithay.
