#!/bin/sh
# lnome's login screen instead of GDM's. After scripts/install-local.sh:
#
#   sudo scripts/install-greeter.sh             install; used from the next start of the computer
#   sudo scripts/install-greeter.sh --undo      back to GDM, from the next start
#
# GDM stays installed, and nothing that's running is stopped. If the login screen can't start
# there is a text login in its place, and if greetd can't, GDM starts after all. Ctrl+Alt+F3
# gives a text login at any time; from there, --undo works too.
set -eu

LIB=/usr/local/lib/lnome-greeter
CACHE=/var/cache/lnome-greeter
PICTURES=/var/lib/lnome-greeter/backgrounds
LINK=/etc/systemd/system/display-manager.service
REPO=$(cd "$(dirname "$0")/.." && pwd)

if [ "$(id -u)" != 0 ]; then
    echo "Run it with sudo: sudo $0 $*" >&2
    exit 1
fi

gdm_unit() {
    for u in /lib/systemd/system/gdm3.service /lib/systemd/system/gdm.service; do
        [ -e "$u" ] && echo "$u" && return
    done
    return 1
}

if [ "${1:-}" = --undo ]; then
    unit=$(gdm_unit) || {
        echo "GDM isn't installed; left as it is." >&2
        exit 1
    }
    ln -sfn "$unit" "$LINK"
    echo /usr/sbin/gdm3 >/etc/X11/default-display-manager
    systemctl daemon-reload
    echo "GDM is back, from the next start of the computer."
    exit 0
fi

# Whose lnome: the one who called sudo.
USER_HOME=$(getent passwd "${SUDO_USER:-root}" | cut -d: -f6)
BIN=${LNOME_BIN:-$USER_HOME/.local/lnome/bin}
for f in niri lnome-shell lnome-hold; do
    [ -x "$BIN/$f" ] || {
        echo "$BIN/$f is missing: run scripts/install-local.sh first." >&2
        exit 1
    }
done

# Everything that can go wrong goes wrong before the last step, which is the one that counts.
echo "==> greetd, the login service (from Debian)"
if ! dpkg -s greetd >/dev/null 2>&1; then
    apt-get install -y greetd
fi
getent passwd _greetd >/dev/null || {
    echo "greetd made no _greetd user." >&2
    exit 1
}

echo "==> lnome's login screen, in $LIB"
# Copies that only root can change: nobody's account can alter what asks for everyone's password.
install -d -m755 "$LIB"
for f in niri lnome-shell lnome-hold; do
    strip -o "$LIB/.$f.new" "$BIN/$f" 2>/dev/null || cp "$BIN/$f" "$LIB/.$f.new"
    chown root:root "$LIB/.$f.new"
    chmod 755 "$LIB/.$f.new"
    mv -f "$LIB/.$f.new" "$LIB/$f"
done
install -m755 -o root -g root "$REPO/resources/greeter/lnome-greeter" "$REPO/resources/greeter/lnome-login" "$LIB/"
install -m644 -o root -g root "$REPO/resources/greeter/config.kdl" "$LIB/"
"$LIB/niri" validate -c "$LIB/config.kdl" >/dev/null 2>&1 || {
    echo "niri doesn't understand $LIB/config.kdl; nothing has changed." >&2
    exit 1
}
"$LIB/lnome-shell" --greet --check || {
    echo "This lnome-shell is too old for the login screen: run scripts/install-local.sh." >&2
    exit 1
}
# Programs' files that every lnome session reads first: the login screen gets them into memory
# while the password is typed (lnome-shell, greet.rs: preload). Paths only; nothing personal.
echo "==> what the login screen reads ahead"
preload_list() {
    for f in niri lnome-shell lnome-wallpaper lnome-nightlight; do
        [ -e "$BIN/$f" ] || continue
        echo "$BIN/$f"
        # (As the files' owner: ldd may run what it looks at.)
        runuser -u "$(stat -c %U "$BIN/$f")" -- ldd "$BIN/$f" 2>/dev/null | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p'
    done
    # What the session's script runs, and what it starts with.
    for f in bash zsh sed grep pgrep id systemctl dbus-update-activation-environment; do
        command -v "$f" || true
    done
    echo "$BIN/lnome-session"
    echo "$BIN/lnome-shell-run"
    # Loaded by name at run time: the graphics driver, and what GTK needs to draw.
    ldconfig -p | sed -n 's/.*=> \(.*\/\(libnvidia-\(eglcore\|glcore\|glsi\|tls\|gpucomp\|egl-[a-z]*\|allocator\)\|libEGL_\|libGLESv2_\|libgallium\).*\)/\1/p'
    ls /usr/share/glib-2.0/schemas/gschemas.compiled /usr/share/icons/Adwaita/icon-theme.cache \
        /usr/share/icons/hicolor/icon-theme.cache /usr/lib/locale/locale-archive \
        /usr/lib/*/gdk-pixbuf-2.0/*/loaders.cache /usr/share/mime/mime.cache 2>/dev/null || true
    command -v fc-match >/dev/null 2>&1 && fc-match -s sans -f '%{file}\n' | head -n 3
}
preload_list | while read -r f; do readlink -f "$f"; done | sort -u >"$LIB/.preload.new"
chmod 644 "$LIB/.preload.new"
mv -f "$LIB/.preload.new" "$LIB/preload"

install -d -m700 -o _greetd -g _greetd "$CACHE"
install -d -m755 /var/lib/lnome-greeter
# Everyone leaves a still of their own wallpaper here (and can't touch the others').
install -d -m1777 "$PICTURES"

# For the first time: the wallpaper as the lock screen last saw it (lnome leaves its own from now on).
if [ -n "${SUDO_USER:-}" ] && [ ! -e "$PICTURES/$SUDO_UID.rgba" ]; then
    still=$(ls -t "/run/user/$SUDO_UID/lnome/"lock-background-*.rgba 2>/dev/null | head -n 1)
    if [ -n "$still" ]; then
        runuser -u "$SUDO_USER" -- cp -- "$still" "$PICTURES/$SUDO_UID.rgba" || true
    fi
fi

install -m644 "$REPO/resources/greeter/greetd.toml" /etc/greetd/lnome.toml
install -m644 "$REPO/resources/greeter/lnome-textlogin.service" /etc/systemd/system/
install -d -m755 /etc/systemd/system/greetd.service.d
install -m644 "$REPO/resources/greeter/lnome.conf" /etc/systemd/system/greetd.service.d/lnome.conf

echo "==> at the next start of the computer: lnome's login screen"
ln -sfn /lib/systemd/system/greetd.service "$LINK"
echo /usr/sbin/greetd >/etc/X11/default-display-manager
systemctl daemon-reload

echo
echo "Done. Restart the computer to see it. Back to GDM: sudo $0 --undo"
