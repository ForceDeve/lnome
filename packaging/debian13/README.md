# lnome for Debian 13

`build-deb.sh` builds `lnome_<version>_amd64.deb` and the optional packages (looks, widgets, tablet) into
`$CARGO_TARGET_DIR/deb13/out/` (default `target/deb13/out/`). Run it on Debian 13.

Build dependencies (Debian 13 package names):

    rustc cargo clang git cmake ninja-build pkg-config gcc libc6-dev binutils dpkg-dev file
    libudev-dev libgbm-dev libxkbcommon-dev libegl-dev libgles-dev libwayland-dev libinput-dev
    libdbus-1-dev libsystemd-dev libseat-dev libpipewire-0.3-dev libpango1.0-dev libcairo2-dev
    libdisplay-info-dev libdrm-dev libpixman-1-dev libgtk-4-dev libjson-glib-dev
    libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgcr-3-dev libxcb1-dev libxcb-cursor-dev greetd

xwayland-satellite (not packaged in Debian 13) is built from `LNOME_SATELLITE_SRC` (default
`~/src/xwayland-satellite`, v0.8.3) into `/usr/bin`; drop that once Debian packages it.

What installing does: everything under `/usr`, greetd with lnome's login screen as the display manager
(first install only; `sudo lnome-login-screen gdm|lnome` switches), each user's one-time setup at their
first lnome login (`/usr/lib/lnome/lnome-first-login`). Removing it goes back to GDM if installed.

Differences from `packaging/debian12`: no bundled Xwayland, no bookworm-backports, portals through
`/usr/share/xdg-desktop-portal/lnome-portals.conf` (xdg-desktop-portal >= 1.18).

Tested 2026-12-21 in a Debian 13 container: build with Debian's rustc 1.85.1 and GCC 14, install,
login screen set up, first login, remove, purge. Not yet tested: a real session on Debian 13 hardware.
On a Debian 12 machine, `~/LinuxGames/lnome-deb13/run.sh` runs a command in a Debian 13 build system.
