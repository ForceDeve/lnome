# lnome against another desktop, in the same sealed test

Each desktop runs by itself on a made-up 1920x1080 screen at 60 Hz, really drawn by the graphics card but shown nowhere, with an
empty home folder and its own buses: `gnome-shell --headless --virtual-monitor`, and niri with `LNOME_TEST_SCREEN=1920x1080`
(`src/backend/headless.rs`). lnome starts everything it starts at login, from `resources/lnome-config.kdl` (first-run hotkey help off).

    gcc -O2 steady60.c -o steady60 $(pkg-config --cflags --libs gtk4)
    bash duel.sh lnome /path/to/niri /path/to/config.kdl     # ~50 s
    bash duel.sh gnome - /path/to/config.kdl                 # the config is ignored

## 2026-12-20, GTX 1650, i5-9300H, balanced, Debian 12, lnome-experiment against GNOME Shell 43.9 (mean of 3 runs, range)

| Whole desktop | lnome | GNOME | Goal |
|---|---|---|---|
| CPU, nothing moving (% of one core) | 0.04 (0.03-0.04) | 0.27 (0.04-0.58) | 0.1 |
| CPU, FHI redrawing 10x/s | 2.07 (2.06-2.07) | 4.42 (4.25-4.54) | 2 |
| CPU, 1280x720 window changing 60x/s | 17.2 (17.0-17.5) | 36.2 (32.9-39.4) | 12 |
| Memory of everything it starts (PSS) | 323 MB (312-329) | 417 MB (409-424) | 250 MB |
| of which the main program | 111 MB | 228 MB | |

Not covered: X11 apps (off in both), a real screen's last step (both skip it), GPU load, KDE, newer GNOME versions. The 60x/s window
hands its pictures over in ordinary memory, which is the dear way; a browser hands over graphics memory.
