# Settings: own review, 2026-12-11

What would be changed or added next. Nothing here is decided: the owner picks.

## Change

1. **Sidebar.** 28 pages in one long list, and the selected one isn't scrolled into view. Fold the groups, or merge
   pages (Mouse + Touchpad; Default + Startup Apps into Apps; Region + Date; Privacy + Lock & Idle).
2. **The yellow "niri rejected the settings" box** shows a compiler-style error over half the page. One plain sentence, a
   Details button, and going back to the last settings that worked.
3. **Lock screen notifications** show app names by default. Private by default would be "Nothing".
4. **"Pop-up time" and the dot / pill** are on Top Bar; they belong on Notifications.
5. **Language** changes the whole computer (and asks for the password), not just one person.
6. **Shortcuts**: one key combination per action when changed here, and only one-line binds of config.kdl are listed.
7. **Own password change** leaves the keyring on the old password. Better: change both.

## Add

1. Night Light button in quick settings.
2. Sticky, slow and bounce keys; screen zoom; on-screen keyboard; colour filters (all need work in lnome's niri).
3. Mirroring displays (needs work in lnome's niri). External monitors' brightness (DDC): could be a package.
4. Time zone from where you are; location permission (both need geoclue and a small agent).
5. Dock side and size.
6. Uninstalling apps and clearing their data from the Apps page.
7. Camera / microphone in-use mark in the top bar.
8. Hotspot and Wi-Fi QR sharing.
9. Automated click tests for Settings in the repo (they are throw-away scripts now).

## Limits worth knowing

- Privacy's switches only bind sandboxed (Flatpak) apps. No desktop can do more without a sandbox.
- Night Light's colours were not seen on a real screen yet (a nested niri can't change them).
