# lnome — what's built in, what's a package, what's dropped

The aim is everything GNOME does, except what's really bloat. Things only some people need are
packages: installing one adds its page to lnome Settings, removing it takes the page away, both while
Settings is open. Its settings are kept in `settings.ini` in case it comes back.

## How a package works

A shared library in `/usr/lib/lnome/settings/` (also `/usr/local/lib/…` and `~/.local/lnome/lib/…`) that
exports one `LnomeSettingsPage`: title, place in the sidebar, search words, options, the page, and what it adds
to niri's config. `lnome-settings/page.h` describes it, `lnome-packages/tablet/` is the example to copy. A
package is one `lnome_package()` line in `lnome-packages/CMakeLists.txt` plus its C files, and comes out as
`lnome-<name>_<version>_<arch>.deb`.

- A package's code runs inside Settings, so a package has to be trusted like any other program.
- Built for another `LNOME_SETTINGS_ABI` = left out, with a warning. Raise the number whenever `page.h`,
  `ui.h` or `settings.h` changes in a way that breaks them.
- An updated package is used from the next login on.
- To do: an apt repository for them, and a list in Settings to install them from.

## Built in

All there: Wi-Fi, Bluetooth, sound, displays (with Night Light), power, mouse, touchpad, keyboard, shortcuts, appearance,
wallpaper, multitasking, notifications, apps and their permissions, default apps, removable media (in Pop-ups), startup
apps, users, region and language, date and time, accessibility, privacy, wired network and proxy, About with storage.
What could be better: `settings-review.md`.

## Packages: the to-do list

lnome Settings has no "More Settings" page any more (removed 2026-12-20; it only opened GNOME's own Settings). What it led
to is here, and becomes a page when its package is installed.

- [x] `lnome-tablet`: drawing tablets (screen, on/off, left-handed, try the pen). Pen buttons and pressure need work in lnome's niri.
- [x] `lnome-widget-clock`, `lnome-widget-nowplaying`: desktop widgets
- [x] Looks, data only (`lnome_look`, see `lnome-packages/README.md`): `lnome-scene-lava-lamp` (generated wallpaper),
  `lnome-effect-genie` (window effect), `lnome-shape-hexagon`, `lnome-material-copper` (top bar and dock). Added 2026-12-20.
- [ ] VPN (was in More Settings)
- [ ] Printers (was in More Settings); built in or package, not decided
- [ ] Colour profiles (was in More Settings)
- [ ] Sharing: SSH, remote desktop, media (was in More Settings)
- [ ] Thunderbolt
- [ ] Fingerprint
- [ ] Mobile broadband
- [ ] A click on the top bar's processor, memory or disk opens `gnome-system-monitor`: depend on it, or pick another

## Dropped (proposed)

Online accounts, search providers, GNOME Software, problem reporting, file history.

## Other apps in lnome's theme (and what the distro does differently)

lnome Settings → Appearance → "Use in other apps" (on by default; `lnome-settings/apptheme.c`), at every theme
change (Night look too), at login and with `lnome-settings --apply`:

- **GTK 3** (Shotwell) **and Chromium browsers in GTK mode** (Helium): lnome is a GTK theme of its own, Adwaita
  with the theme's colours on top, in `~/.local/share/themes/lnome` and `lnome-2`. Each change is written to the
  one not in use and GNOME's `gtk-theme` is switched to it: GTK loads a theme again when that setting changes
  (it reads `~/.config/gtk-3.0/gtk.css` only at start), so open apps change at once. Off: `gtk-theme` back to
  Adwaita.
- **GTK 4 apps that use GTK themes**: the same theme folders have a `gtk-4.0` part; live too.
- **libadwaita** (GNOME Music) ignores GTK themes: only the theme's *named colours* (no rules) go in
  `~/.config/gtk-4.0/lnome.css`, imported on the first line of `gtk.css` there (a person's own CSS after it
  still wins); these apps take it when they start. Only colours, because every GTK 4 app reads that file
  above its own CSS.
- **lnome's own windows** (Settings, dialogs, file chooser, askpass) pin GTK's own theme and style themselves
  above that file (`LNOME_CSS_PRIORITY`), so they keep following theme changes live and aren't restyled by
  each `gtk-theme` switch.

Same on this machine and on the distro: it's per person, so it lives in their home either way.

What differs:

- **This machine:** KDE Plasma had left its own GTK files there (Breeze colours, `gtk-modules` that GTK 4 warns
  about). Moved by hand on 2026-12-11 to `~/.config/lnome/backup/kde-gtk-2026-12-11/`. A fresh install has
  nothing to move.
- **Helium (Chromium):** in its Settings → Appearance, "GTK" makes the frame, tabs and menus take GTK 3's
  colours (and follows changes while open). On this machine that's one click (its profile says `extensions.theme.system_theme: 0`, Classic).
  On the distro, Helium's `.deb` ships an `initial_preferences` file so new profiles start in GTK mode:
  `{"extensions": {"theme": {"system_theme": 1}}}`. Where Helium looks for it (next to its executable,
  or `/etc/<name>/initial_preferences` as Debian's Chromium does) is to check when packaging it. Web pages
  aren't themed by any browser; they only follow dark/light.
- **Flatpak apps** (not on this machine): need read access to `~/.local/share/themes` and `~/.config/gtk-4.0`
  (`flatpak override --user --filesystem=xdg-data/themes:ro --filesystem=xdg-config/gtk-4.0:ro`); the distro
  could set that globally.

## lnome itself, as a package (Debian 12)

`packaging/debian12/build-deb.sh` builds `lnome_<version>_amd64.deb` (everything `scripts/install-local.sh` and
`scripts/install-greeter.sh` put in place, under `/usr`) plus the packages above, into `target/deb12/out/`.
`sudo apt install ./target/deb12/out/*.deb` installs it and makes lnome's login screen the one the computer starts
with; `sudo lnome-login-screen gdm` goes back. Each user's first lnome login does the per-user part
(`/usr/lib/lnome/lnome-first-login`) and moves a home install's units aside as `*.home-install`. Needs
bookworm-backports (libdisplay-info2). Tested 2026-12-21 in a Debian 12 container: install, first login,
remove, purge.

## Debian 13

`packaging/debian13/` (see its README): the same package without the Debian 12 parts. Built on Debian 13 and
install-tested 2026-12-21. Needed two `#include <utime.h>` for GCC 14.
