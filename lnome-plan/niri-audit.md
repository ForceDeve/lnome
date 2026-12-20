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
