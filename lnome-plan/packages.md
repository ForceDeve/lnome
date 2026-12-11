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

## Packages

| Package | State |
|---|---|
| `lnome-tablet`: drawing tablets | done: screen, on/off, left-handed, try the pen. Pen buttons and pressure need work in lnome's niri |
| Printers | to do; built in or package, not decided |
| VPN | to do |
| Colour profiles | to do |
| Thunderbolt | to do |
| Fingerprint | to do |
| Mobile broadband | to do |
| Sharing (SSH, remote desktop, media) | to do |

## Dropped (proposed)

Online accounts, search providers, GNOME Software, problem reporting, file history.
