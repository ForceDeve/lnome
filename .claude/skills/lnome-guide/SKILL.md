---
name: lnome-guide
description: Update "lnome, explained", the clickable architecture guide at lnome-plan/guide/index.html (pages, drill-down structure graphs, explained code). Use when the user says "update the guide/resource/docs", "add this to the guide", "explain X deeper in the guide", asks for more graph layers, or after a change that makes a guide page wrong.
---

# lnome-guide: keeping "lnome, explained" current

The guide is one self-contained HTML file: `lnome-plan/guide/index.html`. It has no build step and
loads nothing from the network. The user reads it to understand lnome well enough to give pointed
design tasks, so every claim must match the code as it is now.

## Ground rules

- **Read the code before writing about it.** Quote real snippets (shortened with `...` is fine) and
  give `file:line` anchors in the `.where` line. Line numbers drift: re-check them when you touch a page.
- **Plain English.** The reader is the project owner, not a graphics or Wayland expert. Explain each
  term the first time it appears on a page, or add it to `GLOSS`.
- **Facts you measured carry a date and the machine state** (power profile, settings), because they go stale.
- **Don't change lnome's code** while updating the guide unless asked. No Rust builds for the guide.
- **Never put the user's real name or e-mail in it.** Never publish it as a claude.ai artifact: that
  was refused once (sensitive information). Hand it over with SendUserFile (`display: render`).
- The guide is in git: commit it with the change it describes.

## Anatomy of the file

1. `<head>`: CSS, plus one tiny script that copies table headers into `data-l` for mobile.
2. `<header>` with the top nav row (`<nav>`). Only top-level pages are listed there.
3. Pages: one `<section>` each, in this shape:

```html
<section class="pg" id="wp-cost" data-t="What each path costs" data-up="wallpaper">
  <h1>A sentence that states the point</h1>
  <p class="lede">Two or three sentences of context.</p>
  <figure><div class="gwrap" data-g="wp-cost"></div><figcaption>optional</figcaption></figure>
  <div class="code-src" data-lang="c" data-src="path/file.c — function()">
<script type="text/plain">real code here (no need to HTML-escape; just never write a closing script tag)</script></div>
  <ol class="notes"><li>What the code above does, one point per line.</li></ol>
  <div class="tw"><table class="stack"><thead>…</thead><tbody><tr><td data-l="Col">…</td></tr></tbody></table></div>
  <div class="lever"><b>Levers here</b>What the user could ask to change, and where.</div>
  <div class="lever warn"><b>Careful</b>A trap or "keep in step" rule.</div>
  <div class="where">file.c: fn() L123 · other.rs</div>
  <div class="kids"><a href="#child-page">Child page ›</a></div>
</section>
```

- `id` is the URL hash. `settings` is reserved by the page, so the Settings app page is `lnome-settings`.
- `data-t` is the breadcrumb and tab title. `data-up` is the parent page id; breadcrumbs follow that chain.
- `data-lang`: rust, c, sh, ini, kdl, xml, json, text (use `text` for GLSL). The script turns each
  `.code-src` into a `.code` block with a Copy button.
- Other building blocks: `<ol class="steps">` with `<li data-n="1">`, `.box` cards inside a grid.

4. The main `<script>` (the last one in the file) holds the data:

| Name | Shape | Rendered as |
|---|---|---|
| `SEE` | `[feature, program, files, pageId]` | "I see X on screen, where is it?" table on the start page |
| `REPO` | `[dir, what, language, size]` | repository map |
| `WK` | `[n, what, why, area]` | Debian 12 workarounds (mirror of `lnome-plan/debian12-workarounds.md`) |
| `OPEN` | `[area, question]` | open decisions |
| `GLOSS` | `[term, plain explanation]` | glossary |
| `groups` | `[settingsGroup, optionCount]` | bar chart on the settings pages |
| `G` | graphs, below | every `.gwrap[data-g=key]` |

## Graphs (`G`)

```js
"wp-gen":{w:1000,h:420,n:[
  ["tk",20,30,200,"tick timer","fps_now(30): 30,|24 Saver","wp-power","ext"],
  ...],
 e:[["tk","dg","label"],["bh","dg","once","d"]]},
```

- Node: `[id, x, y, width, title, sub, go, kind]`.
  - `sub`: `|` starts a new line, so **never use a literal `|` in text**. Height = 30 + 16 × lines
    (44 with no sub; 40 for `bus`).
  - `go`: a page id (shows ›, opens that page) or `"@elementId"` (shows ↓, scrolls within the page). `""` = not clickable.
  - `kind`: `""` normal card · `core` filled accent (the main actor) · `ext` lighter (another program / niri side)
    · `file` dashed (a file on disk) · `bus` full-width band.
- Edge: `[from, to, label?, flags?]`. Flags: `d` dashed (optional / sometimes), `b` arrows both ways.
- The canvas is `w × h` (use w 1000). Edges are straight lines. Anchors go side to side when the
  horizontal gap is bigger than the vertical one, else top to bottom. So:
  - keep columns at x = 20 / 270 / 520 / 770 (width ≤ 210) or 20 / 290 / 560 / 800, and rows ~110–140 apart;
  - an edge between two boxes in the same row passes through any box between them. Route it via
    another row, or move a box;
  - leave ≥ 60 px between boxes that have a labelled edge, or the label is hidden.
- "More layers" = a child page with its own graph, linked from the parent node's `go` and from a `.kids` chip.
  Typical depth: overview → subsystem → one flow, step by step → a data layout (e.g. `wp-cells`).

## Adding or deepening a topic

1. Read the code and note the functions and line numbers.
2. Add a `<section>` (place it after its parent's section), with `data-up` set.
3. Add its graph to `G`, and link to it from the parent graph's node (`go`) and the parent's `.kids`.
4. If it answers "where is the thing I see on screen?", add a `SEE` row. New terms go in `GLOSS`.
5. Top-level pages only: add a link to the `<nav>` row.
6. Run the checks, look at the graph, deliver.

## Checks (run all before handing over)

```sh
.claude/skills/lnome-guide/check.sh          # script syntax + every link, graph, edge, bound, overlap
```

It must print `guide OK`. Then open each changed page in the Browser pane
(`file://…/lnome-plan/guide/index.html#page-id`; set `location.hash` with javascript_tool if
navigation does nothing) and screenshot its graph. Look for edges that run through boxes and labels
hidden under boxes. The script can't detect those.

## Measuring (for cost pages)

Use only read-only measurements: don't restart or rebuild anything for the guide. If a restart is
unavoidable, use `niri msg action spawn -- …`, never `systemd-run`.

```sh
P=$(pgrep -x lnome-wallpaper); N=$(pgrep -x niri | head -1)
t(){ awk '{print $14+$15}' /proc/$1/stat; }        # CPU ticks (1/100 s)
a=$(t $P); b=$(t $N); sleep 20; echo "wp $(( ($(t $P)-a)/20 ))%  niri $(( ($(t $N)-b)/20 ))%"
grep voluntary_ctxt /proc/$P/status                 # wake-ups: sample twice, subtract
cat /proc/$P/task/$P/syscall                        # field 4 of a poll = its timeout (ms, hex)
nvidia-smi --query-gpu=pstate,power.draw,utilization.gpu,clocks.gr --format=csv
powerprofilesctl get; sed -n '/^\[wallpaper\]/,/^\[/p' ~/.config/lnome/settings.ini
```

## Page map (as of 2026-12-19, 57 pages, 53 graphs)

start · map (everything on one page: keep it complete) · boot · talk · config · theme · compositor
(comp-windows, comp-hang, comp-curtain, comp-wallpaper-gpu, comp-cursor, comp-screenshot,
comp-displays, comp-ipc, comp-titlebar, comp-cast, comp-sleep) · shell (shell-dock, shell-topbar,
shell-quick, shell-notes, shell-osd, shell-grid, shell-lock, shell-greet, shell-style, shell-media) ·
lnome-settings (set-table, set-pages, set-idle, packages) · dialogs · notifyd · portal · wallpaper
(wp-pick, wp-video, wp-normal, wp-ascii, wp-gen, wp-text, wp-power, wp-cost) · widgets · nightlight ·
recorder · askpass · fhi · apps · build · debian12 · flows · tasks · glossary.

Update this map when you add pages.
