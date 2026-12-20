# lnome — parity checklist (don't forget anything)

Everything GNOME does for you today, so lnome can decide **keep / replace / drop** for each item
on purpose instead of by accident. Built from the GNOME Settings 43 panels installed on this machine,
the gsettings schemas, and what gnome-shell / gnome-settings-daemon do without a settings page.

Legend (as answered by the owner):
- `[ ]` not decided yet
- `[x]` keep / want it — use the existing GNOME or freedesktop piece where one works without mutter; where none exists, it's a feature we build
- `[r]` reimplement in lnome
- `[r/x]` keep vanilla, **rewrite only if** the performance gain is worth it (or small gains add up and the rewrite is easy), **or** if vanilla is hard to port to the new compositor
- `[d]` drop on purpose

See section D for the items marked `[x]` that cannot simply be kept once mutter is gone.

---

## A. Settings app — every GNOME Settings panel

What's built in, what's a package and what's dropped: `packages.md`.

*Status 2026-12-10:* pages grouped in the sidebar (Aesthetics, Desktop, System) with a search over pages and rows
(`lnome-settings/sidebar.c`). GNOME Settings' panels move in one at a time; what's left is a list of packages to make (`packages.md`).
The text never compares itself with GNOME.

*Status 2026-12-08:* **lnome Settings** v1 = `lnome-settings/` (C23 + GTK4, no Rust/Python). Source of truth
`~/.config/lnome/settings.ini`; it generates `~/.config/lnome/settings.kdl`, which config.kdl includes **last**
(`include optional=true "settings.kdl"`), and checks it with `niri validate` (banner on errors). One options table
(`settings.c`) drives both the rows and the KDL. Pages: Appearance (dark style, text size), Wallpaper (see below), Windows (focus
ring, border, colours, **fill behind transparent windows — off by default, fixes FHI transparency**, corner radius,
shadows, gaps, focus-follows-mouse), Animations (on/off, speed), Dock, Top Bar, Lock & Idle (swayidle is started as
`lnome-settings --run-idle` with these times), and links to GNOME Settings panels. lnome-shell reads the dock/top-bar
keys and reloads on change (`lnome-shell/src/settings.rs`). Runs resident (`--service`, started at login, window hidden on close; cairo renderer — GL on NVIDIA stalls hidden windows) so it opens in ~0.1 s. Still to do: per-app rules, the cost view.

### Connectivity
- [x] **Wi-Fi** — scan/connect, hidden networks, saved networks (forget), hotspot, QR share, per-network details (IP, DNS, MAC randomisation, metered)
  - *Status: Wi-Fi page in lnome Settings (scan, connect, wrong password asked again, hidden, enterprise
    PEAP/TTLS/PWD, saved networks, forget, connect by itself, limited data, show password, details).
    To do: hotspot, QR share, MAC randomisation, enterprise with a client certificate (TLS).*
- [x] **Network** — wired, VPN (WireGuard/OpenVPN import), proxy (manual/auto/PAC)
  - *Status 2026-12-11: Network page (wired, proxy). VPN is a package.*
- [x] **Airplane mode** (rfkill: wifi + bluetooth + WWAN together)
- [x] **Bluetooth** — on/off, pair, PIN dialog, forget, device battery levels, file send
  - *Status: Bluetooth page in lnome Settings (on/off, pair, code and PIN dialogs, connect, forget, battery).
    To do: file send; pairing started by the other device only works once the page has been opened.*
- [x] **Mobile broadband / WWAN** — SIM PIN, APN, data toggle (laptops with modems only)

### Devices
- [r] **Displays** — arrangement, primary, resolution, refresh rate, scale (incl. fractional), orientation, mirror/join, VRR, "keep changes?" 15s revert dialog
  - *Status 2026-12-08:* GNOME Settings → Displays works through niri's `org.gnome.Mutter.DisplayConfig`. "Keep Changes"
    (method 2) now saves to `~/.config/lnome/monitors.xml` (mutter format); lnome-shell applies that file, then GNOME's
    own `~/.config/monitors.xml`, at login and on hotplug (matched by model + serial; `--monitor-plan` = dry run,
    `LNOME_MONITOR_LAYOUT=0` = off). Main display ("primary"): from the saved layout,
    else the laptop panel; Settings shows and changes it (saved as `<primary>`); the dock and top bar live on it and move
    when it changes (lnome-shell watches `~/.config/lnome/`). Shared parsing: `lnome-monitors/` crate.
  - *Status 2026-12-10:* **lnome Settings → Displays** (`lnome-settings/displays.c`), same D-Bus interface: arrangement by
    dragging (snaps; monitors always touch, never overlap), main display, on/off, resolution, refresh rate, scale,
    orientation, variable refresh rate, laptop brightness; Apply, then "keep?" with 15 s to go back by itself. Saved
    layouts now also remember turned-off monitors (`<disabled>`) and VRR (`<vrr>`, lnome's own), and lnome-shell applies
    a layout only when the set of connected monitors changes. Mirroring: Settings → Displays → Shows. Still missing: night light, external
    monitors' brightness (DDC).
- [r] **Night Light** — on/off, sunset-sunrise or manual schedule, temperature
  - *Status 2026-12-11: Displays page, `lnome-nightlight/` (gamma control; the sun from the time zone's city).*
- [x] **Sound** — output/input device, volume, balance, input level meter, alert sound + volume, **per-app volume**, test speakers, over-amplification
  - *Status: Sound page in lnome Settings (devices, volume, balance, test, microphone level, volume and device per
    app, sound cards' profiles, louder than 100 %). To do: alert sounds (lnome plays none yet).*
- [r] **Power** — power profile (power-profiles-daemon), dim screen, blank screen delay, auto suspend (AC/battery), power button action, show battery %, (newer GNOME: battery charge limit)
  - *Status 2026-12-10:* **lnome Settings → Power** (`lnome-settings/power.c`): battery (level, time left, watts, health),
    charge limit (Lenovo conservation mode, through pkexec), other devices' batteries, power mode, low battery level,
    power saver when low, dimming, suspend after (battery / plugged in), power button. The bar's battery and quick
    settings' Power Mode open it (`lnome-settings --page power`). Idle parts: `lnome-settings/idle.c` (swayidle).
    Suspend greys out where systemd refuses it. Still missing: charge limit on other laptops, lid action.
- [r] **Mouse & Touchpad** — speed, acceleration profile, natural scroll, primary button, tap-to-click, two-finger / edge scroll, disable while typing, test area
  - *Status: Mouse and Touchpad pages in lnome Settings, and a Keyboard page (layouts, switching, Caps Lock, Compose,
    repeat, Num Lock). To do: test area, double-click speed, editing shortcuts.*
- [x] **Keyboard** — input sources (add/remove/order), per-window vs global layout, switch shortcut, compose key, alternate characters key, **all keyboard shortcuts + custom shortcuts**, repeat rate/delay
- [x] **Printers** — add (CUPS, IPP everywhere), queue, default printer, options
- [x] **Removable Media** — autorun per media type (photos, music, software…), "never prompt"
- [x] **Color** — ICC profiles per display/printer, calibration
- [x] **Wacom / tablets** — area mapping, pen buttons, pressure (skip unless you own one?)
  - *Status: the `lnome-tablet` package (screen, on/off, left-handed, try the pen). To do: pen buttons, pressure.*
- [x] **Thunderbolt** — device authorization (boltd)

### Appearance & behaviour
- [r] **Appearance** — light/dark style, accent colour (newer GNOME), wallpaper (light + dark variants)
- [x] **Wallpaper beyond GNOME** — `lnome-wallpaper/` (C, wayland-client + GStreamer, replaces swaybg): picture,
  animation or video; styles Normal / Dithered / ASCII (true colour); frame rate, render resolution (GPU-smooth or
  sharp pixels), fit; dither pixel size, ASCII characters across. GIFs animate (frames re-timed when the demuxer
  gives them all timestamp 0). Dither: Bayer 8/4, error diffusion or none; palette built from the picture (median cut, N colours,
  learnt from the first 2 s then frozen and remembered), a preset (PICO-8, EGA, CGA, Game Boy, sepia, greys, RGB cubes)
  or your own (editor in Settings, can start from the automatic one). ASCII is a real cheap path: decodes at one pixel
  per character, redraws only changed cells, damages only changed rows. Videos decoded small enough are pre-rendered
  once to `~/.local/state/lnome/wallpaper/` (VP8). Pauses when covered / on battery; still pictures stop the decoder.
  Settings shows the measured CPU/memory cost. Pictures live in `~/.local/share/backgrounds` (made if missing): adding
  one copies it there, and the page shows the folder as a gallery. No file chosen = the desktop's default picture.
  On lnome's niri (private protocol `lnome_wallpaper_v1`, resources/lnome-wallpaper-v1.xml) the GPU does the
  last step: ASCII sends one texel per character cell + the font once and niri's shader draws the characters
  (text-mode style), pixel size / sharp send only the small picture and niri scales it with sharp pixels. Other
  compositors (or an older niri) get the CPU-drawn frames.
  Generated wallpapers (Settings → Wallpaper → Generated drop-down): Black hole, Aurora, Nebula, Starfield,
  Plasma, Grassy field (wind, time of day or the clock's, grass colour, clouds), Creation of Adam (two hands
  that meet; angle or a random one, over a colour or the picture), each with its own settings (colours, speed, stars 0 = none, shape size, slow drift for OLED; black
  hole: size, position, viewing angle). Drawn by niri's shader; the client only sends the time (one row a
  frame), ~0% CPU. The black hole's rays are traced once (~0.5 s, all cores) and its disk rotates (rigid spin
  plus crossfaded Kepler shear, so it never winds up). Dithered and ASCII styles work on them, done in the same
  shader. Elsewhere: black hole as a still picture, others plain black.
- [r] **Multitasking** — hot corner, active screen edges (tiling), fixed vs dynamic workspaces + count, workspaces on primary only vs all displays, Alt+Tab current workspace only
  - *Status 2026-12-11: Multitasking page (hot corner, Alt+Tab, tiling). To do: fixed workspaces, primary display only.*
- [r] **Notifications** — Do Not Disturb, lock-screen notifications, per-app on/off/banners/lock-screen
  - *Status 2026-12-11: Notifications page, per app too; `notifications.lock-screen` on the lock screen.*
- [ ] **Search** — providers on/off and order, search locations
- [r/x] **Applications** — per-app permissions (Flatpak: background, notifications, camera, files…), default handlers for links/file types, storage/cache clearing, "autostart" visibility
  - *Status 2026-12-11: Apps page (Flatpak permissions, data size). To do: uninstall, clear data.*
- [r/x] **Default Apps** — web, mail, calendar, music, video, photos (**files → FHI**, **terminal → FHI**)
  - *Status 2026-12-11: Default Apps page; saved in lnome-mimeapps.list, so for lnome only.*

### Privacy & security
- [r] **Screen lock** — auto lock, lock delay, blank screen delay, show notifications on lock screen
- [ ] **Location services** — on/off + per-app
- [r] **Camera / Microphone** — on/off + per-app
  - *Status 2026-12-11: Privacy page; sandboxed apps only.*
- [d] **File history & trash** — remember recent files + duration, auto-empty trash/temp after N days
- [d] **Diagnostics** — problem reporting
- [x] **Firmware / device security** — HSI report (fwupd), Secure Boot status
- [x] **USB protection** (usbguard-ish, newer GNOME)

### Accounts & sharing
- [x] **Users** — add/remove, admin toggle, password, avatar, autologin, fingerprint enrol, parental controls
  - *Status 2026-12-11: Users page (AccountsService). To do: autologin, parental controls; fingerprint is a package.*
- [d] **Online Accounts** — Google/Nextcloud/Microsoft (feeds GNOME Calendar/Files) — maybe drop
- [ ] **Sharing** — device name, file sharing, media sharing, remote desktop (RDP), remote login (SSH)

### System
- [x] **Region & Language** — UI language, formats (date/number/currency), install languages
  - *Status 2026-12-11: Region & Language page (localed; adds languages with locale-gen).*
- [x] **Date & Time** — auto time (NTP), auto timezone, timezone picker, 24h/AM-PM, clock shows weekday/seconds/date
  - *Status 2026-12-11: Date & Time page. To do: time zone by itself.*
- [x] **Accessibility** — high contrast, large text, cursor size, reduce animations, screen reader (Orca), visual alerts, on-screen keyboard, repeat keys, cursor blink, sticky/slow/bounce keys, mouse keys, locate pointer (Ctrl), click assist, double-click delay, **zoom/magnifier**
  - *Status 2026-12-11: Accessibility page. To do: sticky / slow / bounce keys, zoom, on-screen keyboard.*
- [x] **About** — device name, hardware (CPU/GPU/RAM/disk), OS version, windowing system, system details copy
  - *Status 2026-12-11: About page.*
- [x] **Usage** — disk usage / storage
  - *Status 2026-12-11: on the About page.*
- [ ] **Software updates** — link to distro updater (GNOME Software is dropped)

### lnome-only extras (the "MORE controls")
- [r] Dock: side (left, bottom, right; 2026-12-11), icon size (2026-12-11), auto-hide delay/reveal distance, pinned apps, show running indicators
  - *Status 2026-12-08:* v1 in `lnome-shell/` — left side, auto-hide (2 px edge strip, 350 ms hide delay), pinned apps
    in `~/.config/lnome/dock-pinned` (imported from GNOME favourites), running dots, click = launch/focus/cycle,
    middle = new instance, right = menu (windows, New Window, Pin/Unpin, Close), `LNOME_DOCK_AUTOHIDE=0` = always shown.
    Still to do: settings for side/size/delays, drag to reorder, tooltips with app names, glass.
- [r] App grid ("Show Apps")
  - *Status 2026-12-08:* v2 in `lnome-shell/src/appgrid.rs` — full-screen overlay on Super+D / Super+A and the dock's
    ⋮⋮⋮ button (`lnome-shell --toggle-apps`). GNOME layout: pages of 24 with dots, page order from
    `org.gnome.shell app-picker-layout`, folders from `org.gnome.desktop.app-folders` (3×3 preview, opens as a panel),
    new apps appended alphabetically. Type to search, arrows/Enter/PgUp/PgDn, wheel or swipe = page, Esc. Hides what
    GNOME hides (OnlyShowIn/NotShowIn/TryExec) and same-name duplicates (Flatpak + .deb). Icons/names prepared on a
    worker thread; hover repaints only the changed cells (`LNOME_GRID_DEMO` for test screenshots).
    Still to do: drag to reorder / make folders (and save back to GNOME's keys), drag to dock, page slide animation, glass.
- [r] Status area: which stats show (CPU, RAM, GPU, temp, net), refresh rate, position
- [r] Theme engine: accent, radius, fonts, opacity, glass strength/blur radius/tint, per-surface glass on/off
    Done (2026-12-09): themes are FHI's theme files (`[theme]` window_bg / window_fg / panel_bg / accent /
    remove / opacity / radius / scheme; `resources/themes/README.md`), shared by FHI and every lnome part:
    lnome-shell (`theme.rs`: bar, dock, quick settings, notifications, menus, app grid), the C apps
    (`lnome-common/theme.h`: Settings, dialogs, password prompt), niri's focus ring (settings.kdl, "Theme
    colour" on). Picked in Settings → Appearance (also sets GNOME's dark style); `~/.config/lnome/themes`,
    then FHI's `~/.config/fhi/themes`, then presets: gnomelike (default, the old look), blackhole (the
    owner's FHI theme), GNOME Light, Nord, Dracula, Catppuccin Mocha, Gruvbox Dark, Solarized Light,
    Tokyo Night, Rosé Pine, Everforest, Pastel Pink. Live in the shell. Not yet: fonts, glass/blur, the
    lock screen (keeps its own look over the wallpaper), GTK apps other than lnome's.
    Theme builder (2026-12-09), Appearance → Colours: name, pills+dock, pop-ups+windows, text, accent,
    alerts, opacity, corners, dark/light; a preset is copied to "My …" first, own themes edited in place
    (Delete). "Use in FHI too" (on): the theme's keys go into FHI's settings.ini [fhi] (owner's choice
    over changing FHI; FHI windows opened afterwards follow).
    Bar style (2026-12-09), Settings → Bar Style, top bar pills and dock only (`lnome-shell/src/style.rs`):
    shape pill / angular (slanted, accent plate offset behind) / chamfer / square / fade (a band fading in
    from the screen edge, no pills); material flat / glass / holo (rainbow foil, shifts with the pointer) /
    gold leaf / dot matrix / brushed metal / neon (accent tube) / carbon fibre. Text and icons turn dark on
    gold and metal. Glass is styled only (rim, sheen, frosted tint): no real blur of what's behind, which
    needs niri to blur under layer surfaces. Ideas not done: aurora, CRT scanlines, paper grain, real blur.
    Parameters: shape brush (Brush: flat ink / dry brush with bristle streaks), Holographic kind (trading
    card foil / CD: silver, rainbow bands only along the light), Tint 0–100 % towards the accent, the
    bar colour or an own colour (colour blend: keeps shine and texture). The Fade dock is a full-height
    strip (was a rounded blob). Cost: each surface's static part is cached, only the light layer is
    redrawn on pointer motion; the Material list shows measured times (`style::tests::cost`).
    The pop-ups opened from the bar (quick settings, notification list, notification pop-ups) and the
    dock's app menus take the same shape, material, tint and text colour (`style::popup`). The Fade band
    is strongest around where the pills / dock panel would be and fades out along the edge too.
    Top bar over windows (2026-12-09), Settings → Top Bar → "Hide when a window is under it" (with "Keep
    windows below it" off): slides away like the dock while a window on its output reaches under a pill,
    so the pills don't cover window buttons; the top edge, or opening one of its pop-ups, brings it back
    (`lnome-shell/src/cover.rs`). niri now reports tiled windows' positions over IPC too (where the view
    is going, so scrolling sends no per-frame events).
    Cursor (2026-12-09), Settings → Cursor: glow (size, brightness, theme accent or own colour) and shadow
    (darkness, distance, softness), drawn by niri (`src/cursor_fx.rs`, `cursor { glow {} shadow {} }`).
    The shadow is only for cursor-theme cursors, not for cursors apps draw themselves.
  - *Status 2026-12-11:* icons grow toward the pointer (neighbours a little), dip when clicked, and a starting
    app's dot blinks until its window is there.
- [r] Wallpaper and power: 24 frames a second at most in Power Saver (on by default); unplugged below a battery
  level (25 % by default) it keeps its current frame. Pause on battery as before.
- [r] Theme in other apps: GTK 3, GTK 4 and libadwaita apps, and Chromium browsers in GTK mode (2026-12-11; see
  `packages.md`, "Other apps in lnome's theme").
- [r] Keyboard Shortcuts: the important-shortcuts pop-up after logging in, off by default (Super+Shift+/ any time).
- [r] Startup: the screen stays black until the wallpaper and the top bar are there, then the whole desktop fades
  in (4 s at most; `LNOME_CURTAIN=0` turns it off). The black hole wallpaper is kept in
  `~/.local/state/lnome/blackhole.map`, so it isn't worked out again at every login.
- [r] Animations: speed slider, per-animation off
- [r] Workspaces: count, wrap-around, switch animation
- [r] Screen recorder defaults (see section C)
- [r] Startup apps (GNOME hides this in Tweaks)
  - *Status 2026-12-11: Startup Apps page (lnome only).*
- [ ] Window buttons (min/max/close) layout, focus mode (click/hover) (title bar double-click works)
  - *Status 2026-12-19:* niri draws a title bar for programs that can't (Spotify and other CEF ones, `src/ui/title_bar.rs`);
    its look comes from the theme, its buttons from GNOME's `button-layout`, like GTK's. **The OS must change that key's
    default** (`appmenu:close`: only a close button) with a gschema override. To do: a Settings row for the layout.

---

## B. Things the shell / daemons do with **no settings page** (the easy ones to forget)

### Session & power
- [x] Power menu: **shutdown, reboot, logout, lock, suspend** (+ hibernate if available) — logind D-Bus
  - *Status 2026-12-08 (v2):* **Quick settings** (`lnome-shell/src/quick.rs`): clicking the top-right pill grows
    it into the panel (the pill stays as the header, so nothing is shown twice; clicking the header closes it,
    the layout segment still switches layouts). Animated open/close, hover, toggles, submenus, sliders.
    Volume slider (continuous, mute button, sound-output submenu when there are several sinks) and brightness;
    tiles Wi-Fi (network list + password entry), Bluetooth (paired devices, connect/disconnect), Airplane, Dark
    Style, Power Mode (submenu), Do Not Disturb (lnome-notifyd); Settings / Lock / Power (submenu: Suspend,
    Restart…, Power Off…, Log Out…, second click within 6 s confirms). State comes from D-Bus/sysfs on a
    worker thread (≈50 ms), cached, so opening is instant; slider commands are coalesced.
    `lnome-shell --toggle-quick [wifi|bluetooth|output|profile|power]` for tests.
    v2.1: a click only acts if press and release hit the same control (the opening click no longer closes it);
    sliders keep the grab offset; the panel is paced by a 16 ms timer, because niri sends layer-shell popups
    frame callbacks only about once a second.
  - *Status 2026-12-08:* **Top bar content** is configurable in lnome Settings → Top Bar: time (24h/12h,
    seconds), date (on/off, 8 formats incl. numeric/ISO/US/"weekday"/"day month"), and per segment of the status
    pill: layout, volume (+%), network (+name), battery (+%, +time left), CPU %, RAM %, disk % of / (off by
    default; sampled every 2 s, disk every 30 s, fixed width so the pill doesn't jiggle).
    Crash fix: the SHM pool rounds buffers up to 64 bytes, so copies into it now copy only the image (an odd
    pill width crashed the shell; same latent bug fixed in the lock screen). `resources/lnome-shell-run` (started
    by niri) restarts the shell after a crash with default settings (`LNOME_SHELL_SAFE=1`) until settings.ini
    changes; gives up after 5 crashes a minute.
    To do: niri sends layer-shell popups frame callbacks only ~1/s (worked around in the shell; fix in niri).
    Still to do: hibernate,
    inhibitor dialog, keyboard navigation of the tiles, the Wi-Fi password is briefly on nmcli's command line.
- [x] "Apps are blocking logout" inhibitor dialog + 60s countdown — *2026-12-08:* `lnome-dialogs` owns
  `org.gnome.SessionManager` (Inhibit/Uninhibit/IsInhibited/GetInhibitors, inhibitor objects, RegisterClient stub,
  Logout/Reboot/Shutdown, so GTK apps, the portals and `gnome-session-quit` work). Log Out / Restart / Power Off
  (quick settings → Power, `lnome-dialogs --end-session …`): 60 s countdown; while apps hold logout inhibitors
  (and, for Restart/Power Off, logind "block" shutdown inhibitors) it lists them (icon, name, reason), stops the
  countdown and offers "… Anyway"; the countdown resumes when they finish. Inhibitors vanish with their app.
  To do: idle (8) / suspend (4) inhibitors aren't passed on to swayidle yet.
- [r] **Lock screen** — `ext-session-lock-v1`, password + fingerprint, survives shell crash, shows on all monitors
  - Owner wants (2026-12-08): profile picture (AccountsService icon, as GNOME), one dot per typed character
    (character count), wallpaper behind, no keyboard-layout name.
  - *Status 2026-12-08:* v1 = `lnome-shell --lock` (`lnome-shell/src/lock.rs`, `pam.rs`), started by
    `resources/lnome-lock` (Super+L, swayidle; swaylock fallback if it can't start). ext-session-lock-v1, own
    process (a shell crash can't unlock), all monitors incl. hotplugged ones. Blurred+dimmed wallpaper, clock/date,
    AccountsService avatar (else ~/.face) cropped round, full name, field with one dot per character + the count,
    "Checking…", "Wrong password", Caps Lock warning. PAM via dlopen(libpam.so.0), service `lnome-lock` →
    `swaylock` → `login`. `--check-password` = dev check. `LNOME_LOCK_DEMO=<n>` / `LNOME_LOCK_SNAPSHOT=<png>` for tests.
    Still to do: fingerprint (fprintd), notifications on the lock screen, unlock animation, key repeat for Backspace.
  - *2026-12-09:* the background is lnome's wallpaper where it was when locking began (animated, video and
    generated ones too, not GNOME's picture): niri renders each screen's background layer when the lock starts,
    shows it under the lock surface until that draws, and saves a quarter-size still to
    `$XDG_RUNTIME_DIR/lnome/lock-background-<output>.rgba`, which the lock screen blurs (GNOME's picture only
    without lnome-wallpaper). No more red flash: niri's "locked, no lock surface yet" colour was red; it's now the
    wallpaper still, and dark grey only if the lock screen died.
- [r] Idle handling — dim → blank → lock → suspend (idle-inhibit for video players)
  - *2026-12-09:* **Caffeine** (quick settings tile; a cup first in the status pill, right click turns it off):
    no idle lock and no screens off while on. A flag file `$XDG_RUNTIME_DIR/lnome/caffeine` (ends with the
    session); `lnome-settings --run-idle` leaves swayidle's timeouts out while it exists ("lock before suspend"
    stays) and the shell restarts swayidle on each change.
  - *2026-12-10:* the Caffeine tile's menu also has **400mg**: no sleep at all, lid and Suspend included. The flag file
    says "400mg"; `lnome-dialogs/awake.c` then holds logind's block lock. The pill's cup says "400mg".
- [r] Lid close action, low battery warning, **critical battery action** (hibernate/shutdown)
  - *Status 2026-12-10:* the warning is `lnome-dialogs/battery.c`: at the level set in Settings → Power (20 %), then
    critical ones at 10 % and 5 %; gone once plugged in. The last step is UPower's (its UPower.conf: at 2 %).
- [r] **Login screen** — *2026-12-11:* lnome's own instead of GDM's: `lnome-shell --greet` (`greet.rs`, `greetd.rs`,
  `sessions.rs`) in a niri of its own without key bindings, run by Debian's **greetd**, which does the logging in.
  `sudo scripts/install-greeter.sh` installs it (`--undo`: back to GDM, which stays installed). Looks like the lock
  screen; behind it the chosen person's wallpaper, blurred: niri leaves a quarter-size still in
  `/var/lib/lnome-greeter/backgrounds/<uid>.rgba` 20 s after the start, at each lock and at the end
  (`publish_wallpaper`); for GNOME sessions `lnome-login` copies GNOME's picture (PNG/JPEG) to `<uid>.img`. The gear
  lists every `.desktop` in wayland-sessions and xsessions (same-named ones once; hidden if there's only one desktop)
  and remembers each person's choice; before that, GDM's. Any PAM question works (codes, messages), power menu,
  several users (Left/Right/Tab, F10 = gear). If it can't start: text login (agreety); if greetd can't: GDM.
  Tests: `LNOME_GREET_USERS`, `_DATA`, `_STATE`, `LNOME_GREETER_BACKGROUNDS`, a pretend greetd on `GREETD_SOCK`.
  Known: GNOME can't lock its screen without GDM running. To do: the screens' layout and scale from the last
  person's settings, choosing the keyboard layout, accessibility options, switching users without logging out.

### Dialogs the shell owns
- [x] **polkit authentication dialog** (sudo-style GUI prompts — without it many apps silently fail) —
  *2026-12-08:* `lnome-dialogs` is the polkit agent (replaces polkit-gnome): registers for the session over the
  system bus, runs polkit's setuid `polkit-agent-helper-1` (PAM; the password goes straight to its stdin), only
  accepts calls from polkitd. Avatar + name, admin picker when several users may authenticate, PAM info/error
  text (fingerprint prompts), retry on a wrong password.
- [r/x]  **Wi-Fi / VPN password prompt** (NetworkManager secret agent)
- [x] **gnome-keyring unlock prompt** — lnome-dialogs `keyring.c` (GcrSystemPrompter), also gpg's through
  pinentry-gnome3. Settings → Pop-ups switches back to gcr-prompter.
- [x] **SSH / git password prompt** (ssh-askpass) — *2026-12-08:* `lnome-askpass` (C/GTK4), set as
  `SSH_ASKPASS` in config.kdl (Debian's `/usr/bin/ssh-askpass` was KDE's ksshaskpass, which starts KDE Wallet
  and looks foreign). Plain-language prompts for key passphrases (+ "wrong passphrase"), login passwords, unknown
  host keys (fingerprint shown), agent confirm, security-key touch/PIN, git https username/password. Floating,
  centred, lnome look, blocked out of screenshots/screencasts. Shares its style with lnome-dialogs
  (`lnome-common/dialog-style.h`).
- [r/x] Bluetooth pairing PIN confirm
- [x] Display "keep these settings?" revert dialog
- [x] Screen-share picker (portal: which window/monitor to share in Discord/browser): lnome-portal's own
- [x] App "not responding — force quit / wait" dialog: niri pings a window's program on a key press, a click or a
  close (`src/unresponsive.rs`), lnome-dialogs `hang.c` asks. Not for X11 apps (xwayland-satellite answers for them).
- [x] Mounting: USB drive / phone plugged in notification (Open, Eject), mounted by itself unless the screen is
  locked, password for encrypted ones: lnome-dialogs `usb.c`

### Everyday plumbing
- [r] **Notification daemon** (org.freedesktop.Notifications) + history
  Done: lnome-notifyd (C/GIO) is the server (replaces mako) and keeps the history (50); lnome-shell
  shows a short pop-up under the top bar (paused while pointed at, then it shrinks back into the
  bar), a dot next to the clock or its own bell pill (Settings → Top Bar), and the list that grows
  out of it like quick settings: action buttons, dismiss, Clear all, Do Not Disturb (critical ones
  still pop up). Screenshots show as thumbnails. Not yet: per-app settings, lock-screen notifications.
- [x] **OSD popups**: volume, mic mute, sound output, brightness, keyboard backlight, Caps/Num Lock, keyboard
  layout, charger, Bluetooth, network, next song (lnome-shell `osd.rs`; scripts: `lnome-shell --osd custom ICON TEXT`).
  Settings → Pop-ups: each on or off, five shapes, nine positions, size, opacity, background, colour, time, animation,
  full-screen, Do Not Disturb. To do: nothing shows at a volume key that changes nothing (already at 100 %).
- [x] Media keys: volume, brightness, play/pause/next (MPRIS), calculator, screenshot
- [r/x] Media controls widget (MPRIS: now playing)
- [r/x] Clipboard across Xwayland ↔ Wayland
- [ ] Input methods (IBus) for CJK etc. + candidate popup
- [d] Emoji picker (Super+. in GTK apps works on its own)
- [x] Alt+Tab switcher, Super key behaviour, window snapping/tiling
- [x] Minimize (titlebar button, Super+H, dock/Alt+Tab restore; a minimized tiled window comes back tiled)
- [x] Floating ↔ tiling mode for all windows (Quick Settings › Tiling, Super+Shift+T; remembered across logins;
  Super+V still moves one window)
- [x] Display hotplug + per-monitor config persistence (monitors.xml equivalent)
- [x] Night light colour temperature (compositor gamma)
- [x] Cursor theme + size propagation to Xwayland
- [ ] XDG autostart (`~/.config/autostart`)
- [x] Desktop portals: lnome-portal does all of them (files, screenshots, screen sharing, permissions, settings,
  Open with, web apps, name and picture, wallpaper, printing, notifications, inhibiting, background, privacy
  switches, e-mail); only passwords (Secret) are the keyring's. Not there: RemoteDesktop. Idle inhibitors
  reach niri (lnome-dialogs), so they hold off swayidle
- [x] `org.freedesktop.FileManager1` ("Show in folder" from browsers/apps) → FHI (`FHI --service`, 0.1.7)
- [x] `inode/directory` default handler → FHI (lnome only)
- [x] Trash → FHI 0.1.7
- [ ] Drives, phones, network shares: in FHI 0.1.7 (Places), not tested yet. Thumbnails: not in FHI yet
- [x] Housekeeping: low disk space warning, thumbnail cache cleanup
- [x/r] Automatic timezone (geoclue)

---

## C. Screenshot & screen recording (replaces GNOME tool + OBS for capture)

Done (2026-12-09): Print opens niri's screenshot UI with **Screenshot | Record** and **Selection |
Screen** buttons (keys V, S, C, as in GNOME); Record starts **lnome-recorder** (C, GStreamer) on the
area or the whole screen, with or without the pointer (P). A red dot with the time so far shows left
of the clock (lnome-shell); clicking it, Print again, or Ctrl+Shift+Alt+R stops it, and a
notification offers Open / Show in Files (~/Videos/Screencasts). lnome Settings → Screen Recording:
format **WebM by default** (owner, 2026-12-09; VP8 + Opus), MP4 / MKV / MOV (H.264, on NVENC when it
works, else x264), resolution scale, frame rate, quality, sound (none / desktop / mic / both).
Screen sharing goes through lnome-portal → niri's PipeWire casts (GPU memory, or ordinary memory for apps
that can't take that); lnome-shell shows an
orange "screen shared" pill while an app captures the screen (click: stop sharing).
Not yet: window recording, pause/resume, separate audio tracks, per-app audio, webcam, replay buffer,
zero-copy capture, HEVC / AV1 / VP9.

- [x/r] Screenshot: area / window / full screen, show pointer toggle, copy to clipboard + save, PrtSc shortcuts
- [x] Recording: area / window / monitor, show pointer, pause/resume, stop from status area
- [x] Audio: **system audio + mic**, separate tracks option, per-app audio (PipeWire)
- [x] Webcam overlay (corner, optional)
- [x] **Replay buffer** ("save last 30s" hotkey) — cheap with hardware encode, big OBS replacement
- [x] Container: ~~MKV default~~ **WebM default** (owner, 2026-12-09), MP4, MKV, MOV
- [x] Codec: **default = hardware H.264 (VA-API / NVENC)** → near-zero CPU; fallback x264 `ultrafast`; options HEVC, AV1, VP9, lossless
- [x] Bitrate / quality (CQP), FPS (30/60/native), resolution scale
- [x] Zero-copy path: compositor frame (dmabuf) → encoder directly, no CPU readback
- [x] Portal screencast backend so OBS/Discord/browsers still work
- [x] Out of scope (keep OBS for these): scenes, live streaming, filters

---

## D. Notes on the answers (2026-12-07)

### `[x]` items that are tied to mutter / gnome-shell (can't keep as-is)
These are "keep" in spirit, but the GNOME implementation lives inside mutter or gnome-shell, so the
new compositor must either provide it or speak the D-Bus API the GNOME piece expects.

| Item | Why it breaks without mutter | Plan |
|---|---|---|
| Keyboard panel (input sources, shortcuts) | mutter reads `org.gnome.desktop.input-sources` and `wm.keybindings` gsettings | compositor reads the **same gsettings keys** → vanilla panel keeps working |
| Media keys | gsd-media-keys asks gnome-shell to grab keys (`org.gnome.Shell.GrabAccelerator`) | compositor implements that D-Bus API **or** handles media keys itself (simpler, faster) |
| Accessibility | zoom, high contrast, sticky/slow/bounce keys, on-screen keyboard, locate pointer are inside shell/mutter; Orca needs AT-SPI | the panel's gsettings keep working; compositor implements zoom + key filters; on-screen keyboard is a separate client |
| Alt+Tab, Super key, snapping/tiling | these are compositor features | rebuilt in the compositor, GNOME behaviour as the reference |
| Display hotplug + per-monitor config | compositor feature | niri already has it; we store config in our own file |
| Night light temperature | mutter does the gamma ramp | compositor colour transform (cheap) |
| Cursor theme to Xwayland | compositor/Xwayland launcher | niri's Xwayland setup handles it |
| "Keep these settings?" revert dialog | shell-drawn | small dialog in lnome-settings |
| Power menu | shell-drawn, logind does the work | our menu → logind D-Bus |

Panels that only talk to system services (Wi-Fi, Network, Bluetooth, Sound, Power, Printers, Users,
Region, Date & Time, Color, Wacom, Thunderbolt, WWAN, Removable Media, About, Usage) work
**without mutter**. Stage-1 plan: lnome-settings shows the `[r]` pages itself and opens
`gnome-control-center <panel>` for the `[x]` ones (run with `XDG_CURRENT_DESKTOP=lnome:GNOME`,
otherwise it hides panels). The RAM costs nothing until it is opened. Each one can be replaced later.

### Recommendations for the `[ ]` items
- **Search** → `[d]` for now; the launcher searches apps by name. Search providers can be added later.
- **Location services** → `[x]` (geoclue, needed for auto timezone and night-light sunset).
- **Sharing** → `[x]` for device name + SSH toggle; RDP/media sharing `[d]` unless you use them.
- **Software updates** → `[d]` (show a "run your distro updater" link).
- **Window buttons / focus mode** → `[r]`, cheap: the compositor draws nothing, GTK reads the `button-layout` gsetting.
- **Logout inhibitor dialog** → `[r]`, small, and it keeps you from losing unsaved work.
- **Keyring unlock prompt** → `[x]`: `gcr-prompter` (standalone GTK) works without gnome-shell.
- **Input methods (IBus)** → `[x]` if you type CJK/emoji input; otherwise `[d]`.
- **XDG autostart** → `[x]`: systemd's `xdg-autostart-generator` does it for free.
- **Portal backend** → `[x]`: lnome-portal. It asks niri for screen sharing with mutter's ScreenCast D-Bus API.
- **FileManager1 / inode/directory / Trash** → FHI, when we get there (owner's decision).

---

## E. Shell widgets (each one toggleable, with its cost shown)

- [r] **Corner widget** — wifi, battery % + time left, audio, keyboard layout (click → layout popup), optional stats
- [r] **Center widget** — time + day/date
- [r] **Media widget** (optional) — MPRIS now playing, play/pause/next, album art
- [r] **Cost view** in settings: per widget CPU time, wakeups/sec, memory; "turning this off saves ~X"
