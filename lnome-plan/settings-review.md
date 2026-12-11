# Settings: own review, 2026-12-11

What would be changed or added next. Nothing here is decided: the owner picks.

## Change

1. ~~Sidebar~~: done, groups that fold, with groups in them.
2. ~~Settings niri rejects~~: done. What niri gets is tried first (`niri validate` on settings-try.kdl); if it's refused,
   the settings go back to the last ones that worked, with one plain sentence. A mistake in config.kdl: a plain sentence
   too. niri's own config-error notice is plain now.
3. **Lock screen notifications** show app names by default. Private by default would be "Nothing".
4. ~~"Pop-up time" and the dot / pill~~: done, on Notifications (keys unchanged, `option_page`).
5. **Language** changes the whole computer (and asks for the password), not just one person.
6. **Shortcuts**: one key combination per action when changed here, and only one-line binds of config.kdl are listed.
7. ~~Own password change and the keyring~~: done. With a login keyring, the dialog asks for the current password and
   changes the keyring's too (gnome-keyring's ChangeWithMasterPassword); left empty, the keyring keeps its own.

## Add

1. ~~Night Light button in quick settings~~: done (`lnome-settings --set nightlight.enabled=…`).
2. Sticky, slow and bounce keys; screen zoom; on-screen keyboard; colour filters (all need work in lnome's niri).
3. Mirroring displays (needs work in lnome's niri). External monitors' brightness (DDC): could be a package.
4. Time zone from where you are; location permission (both need geoclue and a small agent).
5. ~~Dock side and size~~: done, left / bottom / right and icon size 24–96 px.
6. Uninstalling apps and clearing their data from the Apps page.
7. Camera / microphone in-use mark in the top bar.
8. Hotspot and Wi-Fi QR sharing.
9. Automated click tests for Settings in the repo (they are throw-away scripts now).

## Limits worth knowing

- lnome Settings draws with the processor (Debian 12 workaround 24): pages switch without a fade so a slow or
  power-saving processor has less to draw.

- Privacy's switches only bind sandboxed (Flatpak) apps. No desktop can do more without a sandbox.
- Night Light's colours were not seen on a real screen yet (a nested niri can't change them).
