#!/bin/sh
# Builds lnome and installs it for the current user into ~/.local/lnome (no root needed),
# plus the systemd user units that lnome-session starts.
#
#   scripts/install-local.sh                 build + install
#   scripts/install-local.sh --reset-config  also move ~/.config/lnome/config.kdl aside, so the
#                                            current default config is written on next start
#
# The GDM login-menu entry needs root; the command for it is printed at the end.
set -eu

REPO=$(cd "$(dirname "$0")/.." && pwd)
PREFIX="$HOME/.local/lnome"
BIN="$PREFIX/bin"
UNITS="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
TARGET="${CARGO_TARGET_DIR:-$REPO/target}"
export PATH="$HOME/.cargo/bin:$PATH"

echo "==> building (dev profile, optimized; see Cargo.toml)"
# Built for this computer's processor (this script installs for this machine only; packages for the
# distro leave that out, so they run anywhere). Release: Cargo.toml's fastest profile.
RUSTFLAGS="${RUSTFLAGS:--C target-cpu=native}" cargo build --release --manifest-path "$REPO/Cargo.toml" -p niri -p lnome-shell

echo "==> installing to $BIN"
mkdir -p "$BIN" "$UNITS"
# Install via a temporary name + rename, so a running session's binaries aren't overwritten in place.
# Without line numbers (three quarters of niri's file); a crash still names its functions, and the
# build in $TARGET has the rest.
for f in niri lnome-shell; do
    objcopy --strip-debug "$TARGET/release/$f" "$BIN/.$f.new" && chmod 755 "$BIN/.$f.new" && mv -f "$BIN/.$f.new" "$BIN/$f"
done
# Now, so that the next login doesn't wait for the GPU driver's compiler.
"$BIN/niri" warm-shaders || true
for f in lnome-session lnome-lock lnome-shell-run lnome-brightness; do
    install -m755 "$REPO/resources/$f" "$BIN/$f"
done

echo "==> Themes (FHI's format; lnome Settings → Appearance → Theme)"
THEMES="$HOME/.local/lnome/share/themes"
mkdir -p "$THEMES"
install -m644 "$REPO"/resources/themes/*.ini "$THEMES/"

echo "==> lnome Settings (C/GTK4)"
cmake -S "$REPO/lnome-settings" -B "$TARGET/lnome-settings" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-settings"
install -m755 "$TARGET/lnome-settings/lnome-settings" "$BIN/.lnome-settings.new" && mv -f "$BIN/.lnome-settings.new" "$BIN/lnome-settings"
APPS="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
mkdir -p "$APPS"
install -m644 "$REPO/resources/lnome-settings.desktop" "$APPS/"
# Writes settings.ini (defaults on first run) and the settings.kdl that config.kdl includes.
"$BIN/lnome-settings" --apply

# Optional parts, as Debian packages: left for the user to install (sudo apt install <file>).
cmake -S "$REPO/lnome-packages" -B "$TARGET/lnome-packages" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-packages"
mkdir -p "$(dirname "$BIN")/packages"
cpack --config "$TARGET/lnome-packages/CPackConfig.cmake" -B "$(dirname "$BIN")/packages" >/dev/null
rm -rf "$(dirname "$BIN")/packages/_CPack_Packages"

echo "==> lnome-hold (C): keeps the login screen's picture up while the desktop starts"
mkdir -p "$TARGET/lnome-hold"
cc -O2 -Wall -o "$TARGET/lnome-hold/lnome-hold" "$REPO/lnome-hold/lnome-hold.c"
install -m755 "$TARGET/lnome-hold/lnome-hold" "$BIN/.lnome-hold.new" && mv -f "$BIN/.lnome-hold.new" "$BIN/lnome-hold"

echo "==> lnome-askpass (C/GTK4): password prompt for ssh / git (SSH_ASKPASS in config.kdl)"
cmake -S "$REPO/lnome-askpass" -B "$TARGET/lnome-askpass" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-askpass"
install -m755 "$TARGET/lnome-askpass/lnome-askpass" "$BIN/.lnome-askpass.new" && mv -f "$BIN/.lnome-askpass.new" "$BIN/lnome-askpass"

echo "==> lnome-dialogs (C/GTK4): polkit agent, logout inhibitors, Log Out / Power Off dialog"
cmake -S "$REPO/lnome-dialogs" -B "$TARGET/lnome-dialogs" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-dialogs"
install -m755 "$TARGET/lnome-dialogs/lnome-dialogs" "$BIN/.lnome-dialogs.new" && mv -f "$BIN/.lnome-dialogs.new" "$BIN/lnome-dialogs"

echo "==> lnome-portal (C/GTK4): the desktop portals (files, screen sharing, notifications, permissions...)"
cmake -S "$REPO/lnome-portal" -B "$TARGET/lnome-portal" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-portal"
install -m755 "$TARGET/lnome-portal/lnome-portal" "$BIN/.lnome-portal.new" && mv -f "$BIN/.lnome-portal.new" "$BIN/lnome-portal"
# Who does which portal in lnome; lnome-session points XDG_DESKTOP_PORTAL_DIR here.
PORTALS="$PREFIX/share/xdg-desktop-portal/portals"
DBUS="${XDG_DATA_HOME:-$HOME/.local/share}/dbus-1/services"
mkdir -p "$PORTALS" "$DBUS"
rm -f "$PORTALS/gnome.portal" "$PORTALS/gtk.portal" # from when those did some of them
install -m644 "$REPO"/resources/portals/*.portal "$REPO/resources/lnome-portals.conf" "$PORTALS/"
sed "s|@HOME@|$HOME|" "$REPO/resources/org.freedesktop.impl.portal.desktop.lnome.service.in" \
    >"$DBUS/org.freedesktop.impl.portal.desktop.lnome.service"

# Folders open in FHI (>= 0.1.7), in lnome only: GNOME keeps its own default.
MIME="${XDG_CONFIG_HOME:-$HOME/.config}/lnome-mimeapps.list"
if [ ! -e "$MIME" ]; then
    install -m644 "$REPO/resources/lnome-mimeapps.list" "$MIME"
fi

echo "==> lnome-notifyd (C): notification server; lnome-shell shows the pop-ups and the list"
cmake -S "$REPO/lnome-notifyd" -B "$TARGET/lnome-notifyd" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-notifyd"
install -m755 "$TARGET/lnome-notifyd/lnome-notifyd" "$BIN/.lnome-notifyd.new" && mv -f "$BIN/.lnome-notifyd.new" "$BIN/lnome-notifyd"

echo "==> lnome-nightlight (C): Night Light"
cmake -S "$REPO/lnome-nightlight" -B "$TARGET/lnome-nightlight" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-nightlight"
install -m755 "$TARGET/lnome-nightlight/lnome-nightlight" "$BIN/.lnome-nightlight.new" && mv -f "$BIN/.lnome-nightlight.new" "$BIN/lnome-nightlight"

echo "==> lnome-recorder (C): screen recording (Print, then Record); WebM, MP4, MKV or MOV"
cmake -S "$REPO/lnome-recorder" -B "$TARGET/lnome-recorder" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-recorder"
install -m755 "$TARGET/lnome-recorder/lnome-recorder" "$BIN/.lnome-recorder.new" && mv -f "$BIN/.lnome-recorder.new" "$BIN/lnome-recorder"

echo "==> lnome-wallpaper (C): pictures, animations and videos; normal, dithered or ASCII"
cmake -S "$REPO/lnome-wallpaper" -B "$TARGET/lnome-wallpaper" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-wallpaper"
install -m755 "$TARGET/lnome-wallpaper/lnome-wallpaper" "$BIN/.lnome-wallpaper.new" && mv -f "$BIN/.lnome-wallpaper.new" "$BIN/lnome-wallpaper"
mkdir -p "$(dirname "$BIN")/share/lnome" && install -m644 "$REPO/resources/hands.png" "$(dirname "$BIN")/share/lnome/"

echo "==> lnome-sound (C): the volume, for the top bar and the volume keys"
cmake -S "$REPO/lnome-sound" -B "$TARGET/lnome-sound" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
ninja -C "$TARGET/lnome-sound"
install -m755 "$TARGET/lnome-sound/lnome-sound" "$BIN/.lnome-sound.new" && mv -f "$BIN/.lnome-sound.new" "$BIN/lnome-sound"

echo "==> lnome-media, lnome-widgets (C): what's playing, and widgets on the desktop"
# Both run only when something uses them: the pill or the notification menu; a widget on the desktop.
for p in lnome-media lnome-widgets; do
    cmake -S "$REPO/$p" -B "$TARGET/$p" -G Ninja -DCMAKE_C_FLAGS="-march=native" >/dev/null
    ninja -C "$TARGET/$p"
    install -m755 "$TARGET/$p/$p" "$BIN/.$p.new" && mv -f "$BIN/.$p.new" "$BIN/$p"
done
# The widgets that come with lnome (built above, with the packages).
WIDGETS="$PREFIX/lib/lnome/widgets"
mkdir -p "$WIDGETS"
for f in "$TARGET"/lnome-packages/widgets/*.so "$TARGET"/lnome-packages/widgets/*.widget; do
    n=$(basename "$f")
    install -m644 "$f" "$WIDGETS/.$n.new" && mv -f "$WIDGETS/.$n.new" "$WIDGETS/$n"
done

echo "==> systemd user units in $UNITS"
install -m644 "$REPO/resources/lnome.service" "$REPO/resources/lnome-shutdown.target" \
    "$REPO/resources/lnome-portal.service" "$UNITS/"
systemctl --user daemon-reload

# Portal backends for xdg-desktop-portal >= 1.17 (Debian 12's 1.16 ignores this file).
mkdir -p "${XDG_CONFIG_HOME:-$HOME/.config}/xdg-desktop-portal"
install -m644 "$REPO/resources/lnome-portals.conf" "${XDG_CONFIG_HOME:-$HOME/.config}/xdg-desktop-portal/"

# NVIDIA: without this, the driver keeps up to ~1 GB of freed VRAM per Wayland compositor
# (see niri's wiki, "Nvidia"). Per-user profile file; only written if you have none yet.
if [ -e /proc/driver/nvidia/version ]; then
    NVPROF="$HOME/.nv/nvidia-application-profiles-rc"
    if [ ! -e "$NVPROF" ]; then
        mkdir -p "$HOME/.nv"
        cat >"$NVPROF" <<'EOF'
{
    "rules": [
        {
            "pattern": { "feature": "procname", "matches": "niri" },
            "profile": "Limit Free Buffer Pool On Wayland Compositors"
        }
    ],
    "profiles": [
        {
            "name": "Limit Free Buffer Pool On Wayland Compositors",
            "settings": [ { "key": "GLVidHeapReuseRatio", "value": 0 } ]
        }
    ]
}
EOF
        echo "==> wrote NVIDIA profile $NVPROF"
    elif ! grep -q GLVidHeapReuseRatio "$NVPROF"; then
        echo "!! $NVPROF exists; add the GLVidHeapReuseRatio=0 rule for 'niri' by hand (see this script)"
    fi
fi

# GNOME autostart entries lnome shouldn't start (see resources/lnome-autostart-skip).
AUTOSTART="${XDG_CONFIG_HOME:-$HOME/.config}/autostart"
mkdir -p "$AUTOSTART"
grep -v -E '^\s*(#|$)' "$REPO/resources/lnome-autostart-skip" | while read -r id; do
    src="/etc/xdg/autostart/$id.desktop"
    dst="$AUTOSTART/$id.desktop"
    [ -e "$src" ] || continue
    if [ -e "$dst" ] && ! grep -q 'lnome' "$dst"; then
        echo "!! $dst exists (your own override); add NotShowIn=lnome; to it by hand"
        continue
    fi
    if grep -q '^NotShowIn=' "$src"; then
        sed 's/^NotShowIn=\(.*\)$/NotShowIn=\1;lnome;/; s/;;/;/g' "$src" >"$dst"
    else
        sed '/^\[Desktop Entry\]/a NotShowIn=lnome;' "$src" >"$dst"
    fi
done
echo "==> autostart: lnome skips $(grep -l 'NotShowIn=.*lnome' "$AUTOSTART"/*.desktop 2>/dev/null | wc -l) GNOME entries"

CFG="${XDG_CONFIG_HOME:-$HOME/.config}/lnome/config.kdl"
if [ "${1:-}" = "--reset-config" ] && [ -e "$CFG" ]; then
    BAK="$CFG.bak-$(date +%Y%m%d-%H%M%S)"
    mv "$CFG" "$BAK"
    echo "==> moved your config to $BAK; the new default is written on next start"
fi

DESKTOP=/usr/share/wayland-sessions/lnome.desktop
echo
echo "Done. Start lnome:"
echo "  - from a TTY (log out of GNOME first, Ctrl+Alt+F3, log in): lnome-session"
echo "    (or $BIN/lnome-session if ~/.local/lnome/bin is not on your PATH)"
if [ ! -e "$DESKTOP" ]; then
    echo "  - from the GDM gear menu, after running once:"
    echo "      sed \"s|@HOME@|$HOME|\" $REPO/resources/lnome.desktop.in | sudo tee $DESKTOP >/dev/null"
    echo "    (remove it again with: sudo rm $DESKTOP)"
fi
