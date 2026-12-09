# lnome themes

lnome uses **FHI's theme files** unchanged, so a theme works in both: lnome-shell (top bar, dock,
quick settings, notifications, menus, app grid), lnome's GTK apps (Settings, the dialogs, the
password prompt), niri's focus ring, and FHI.

Pick one in lnome Settings → Appearance → Theme. lnome looks for `<id>.ini` in, first to last:

1. `~/.config/lnome/themes/` — your own
2. `~/.config/fhi/themes/` — FHI's (themes saved in FHI show up in lnome too)
3. `~/.local/lnome/share/themes/` — these presets (installed by `scripts/install-local.sh`)

The choice is saved as `theme=<id>` under `[appearance]` in `~/.config/lnome/settings.ini`.

## Format

```ini
[theme]
name       = Nord              # shown in the list (default: the file name)
scheme     = dark              # dark | light | system (system: from window_bg)
window_bg  = #3b4252           # windows and pop-ups: quick settings, notifications, menus, dialogs
window_fg  = #e5e9f0           # text (and, see-through, hover and separators)
panel_bg   = #2e3440           # the top bar's pills and the dock (FHI: the file list)
accent     = #88c0d0           # switches, default buttons, selection, niri's focus ring
remove     = #bf616a           # destructive buttons, errors (FHI: delete preview)
opacity    = 90                # percent; below 100 the top bar, dock and pop-ups get see-through
radius     = 6                 # corners of lists, buttons and fields in lnome Settings (FHI: everything)
term_bg / term_fg / cursor / palette / touch / create / dest   # FHI's terminal and previews
```

Every key is optional. What a theme leaves out: `window_fg` contrasts with `window_bg`,
`panel_bg` is a little darker than `window_bg`, `accent` is GNOME blue, `remove` GNOME red,
`opacity` 100. A theme with nothing at all is the `gnomelike` look.
