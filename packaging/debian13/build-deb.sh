#!/bin/sh
# Builds lnome as one Debian 13 package, plus its optional packages (lnome-packages). Run it on
# Debian 13 (on a Debian 12 machine: ~/LinuxGames/lnome-deb13/run.sh sh packaging/debian13/build-deb.sh):
#
#   packaging/debian13/build-deb.sh            → $CARGO_TARGET_DIR/deb13/out/*.deb
#   sudo apt install ./…/deb13/out/*.deb       (installs lnome and turns on its login screen)
#
# The build runs on any processor of the architecture (no -march=native). Debian 13 has a new
# enough Xwayland but no xwayland-satellite package, so lnome builds satellite (LNOME_SATELLITE_SRC,
# ~/src/xwayland-satellite by default) into /usr/bin; drop that once Debian packages it.
set -eu

REPO=$(cd "$(dirname "$0")/../.." && pwd)
HERE="$REPO/packaging/debian13"
TARGET="${CARGO_TARGET_DIR:-$REPO/target}"
WORK="$TARGET/deb13"
ROOT="$WORK/root"
OUT="$WORK/out"
SAT="${LNOME_SATELLITE_SRC:-$HOME/src/xwayland-satellite}"
export PATH="$HOME/.cargo/bin:$PATH"

# The commit's time to the minute, then its hash: apt compares the number, so builds of the same day
# still come in order (the hash alone sorts as text: 8596d006c came before cb744ee4c).
VERSION="0.1.0+git$(TZ=UTC git -C "$REPO" log -1 --format=%cd --date=format-local:%Y%m%d%H%M).$(git -C "$REPO" rev-parse --short HEAD)"
grep -q '^VERSION_ID="13"' /etc/os-release || echo "!! not Debian 13: the package is made for Debian 13"
[ -f "$SAT/Cargo.toml" ] || { echo "$SAT has no xwayland-satellite (LNOME_SATELLITE_SRC)" >&2; exit 1; }

echo "==> niri, lnome-shell (Rust, release)"
cargo build --release --locked --offline --manifest-path "$REPO/Cargo.toml" -p niri -p lnome-shell ||
    cargo build --release --locked --manifest-path "$REPO/Cargo.toml" -p niri -p lnome-shell
echo "==> xwayland-satellite (Rust, release)"
CARGO_TARGET_DIR="$WORK/satellite" cargo build --release --locked --offline --manifest-path "$SAT/Cargo.toml" ||
    CARGO_TARGET_DIR="$WORK/satellite" cargo build --release --locked --manifest-path "$SAT/Cargo.toml"

C_PARTS="lnome-settings lnome-askpass lnome-dialogs lnome-portal lnome-notifyd lnome-nightlight
    lnome-recorder lnome-wallpaper lnome-sound lnome-media lnome-widgets"
for p in $C_PARTS lnome-packages; do
    echo "==> $p (C)"
    cmake -S "$REPO/$p" -B "$WORK/build/$p" -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null
    ninja -C "$WORK/build/$p" >/dev/null
done
mkdir -p "$WORK/build/lnome-hold"
cc -O2 -Wall -o "$WORK/build/lnome-hold/lnome-hold" "$REPO/lnome-hold/lnome-hold.c"

echo "==> putting it together in $ROOT"
rm -rf "$ROOT"
d() { install -d -m755 "$ROOT/$1"; }
d usr/bin
d usr/sbin
d usr/lib/lnome
d usr/lib/lnome-greeter
d usr/lib/systemd/user
d usr/lib/systemd/system/greetd.service.d
d usr/share/lnome/themes
d usr/share/xdg-desktop-portal/portals
d usr/share/dbus-1/services
d usr/share/wayland-sessions
d usr/share/applications
d usr/share/doc/lnome
d etc/nvidia/nvidia-application-profiles-rc.d
d DEBIAN

# Programs. Rust ones keep their function names (a crash still says where), C ones are stripped.
for f in niri lnome-shell; do
    objcopy --strip-debug "$TARGET/release/$f" "$ROOT/usr/bin/$f"
done
for p in $C_PARTS; do
    install -m755 -s "$WORK/build/$p/$p" "$ROOT/usr/bin/"
done
install -m755 -s "$WORK/build/lnome-hold/lnome-hold" "$ROOT/usr/bin/"
for f in lnome-session lnome-lock lnome-shell-run lnome-brightness; do
    install -m755 "$REPO/resources/$f" "$ROOT/usr/bin/"
done
install -m755 "$HERE/lnome-login-screen" "$ROOT/usr/sbin/"
install -m755 "$HERE/lnome-first-login" "$ROOT/usr/lib/lnome/"
install -m755 -s "$WORK/satellite/release/xwayland-satellite" "$ROOT/usr/bin/"

# Data.
install -m644 "$REPO"/resources/themes/*.ini "$ROOT/usr/share/lnome/themes/"
install -m644 "$REPO/resources/hands.png" "$REPO/resources/lnome-mimeapps.list" "$ROOT/usr/share/lnome/"
install -m644 "$REPO/resources/lnome-autostart-skip" "$ROOT/usr/share/lnome/autostart-skip"
# xdg-desktop-portal >= 1.18 picks the backends from lnome-portals.conf (gnome-keyring's .portal
# comes with gnome-keyring).
install -m644 "$REPO/resources/portals/lnome.portal" "$ROOT/usr/share/xdg-desktop-portal/portals/"
install -m644 "$REPO/resources/lnome-portals.conf" "$ROOT/usr/share/xdg-desktop-portal/"
install -m644 "$REPO/resources/lnome-settings.desktop" "$ROOT/usr/share/applications/"
install -m644 "$HERE/nvidia-lnome" "$ROOT/etc/nvidia/nvidia-application-profiles-rc.d/lnome-niri"

# Files that name where the programs are: /usr/bin instead of ~/.local/lnome/bin.
to_usr() { sed -e 's|@HOME@/.local/lnome/bin/|/usr/bin/|g' -e 's|%h/.local/lnome/bin/|/usr/bin/|g' "$1" >"$2"; chmod 644 "$2"; }
to_usr "$REPO/resources/lnome.desktop.in" "$ROOT/usr/share/wayland-sessions/lnome.desktop"
to_usr "$REPO/resources/org.freedesktop.impl.portal.desktop.lnome.service.in" \
    "$ROOT/usr/share/dbus-1/services/org.freedesktop.impl.portal.desktop.lnome.service"
for f in lnome.service lnome-portal.service lnome-shutdown.target; do
    to_usr "$REPO/resources/$f" "$ROOT/usr/lib/systemd/user/$f"
done

# The login screen: its programs from /usr/bin (root's, like everything there), the rest in
# /usr/lib/lnome-greeter instead of /usr/local/lib/lnome-greeter.
greeter() {
    # (# as the separator: the pattern's \| would end an s|…|…| expression.)
    sed -e 's#/usr/local/lib/lnome-greeter/\(niri\|lnome-shell\|lnome-hold\)#/usr/bin/\1#g' \
        -e 's|"\$DIR/niri"|/usr/bin/niri|g' \
        -e 's|/usr/local/lib/lnome-greeter|/usr/lib/lnome-greeter|g' \
        -e 's|/etc/greetd/lnome.toml|/usr/lib/lnome-greeter/greetd.toml|g' "$1" >"$2"
    chmod "$3" "$2"
}
G="$REPO/resources/greeter"
greeter "$G/lnome-greeter" "$ROOT/usr/lib/lnome-greeter/lnome-greeter" 755
greeter "$G/lnome-login" "$ROOT/usr/lib/lnome-greeter/lnome-login" 755
greeter "$G/config.kdl" "$ROOT/usr/lib/lnome-greeter/config.kdl" 644
greeter "$G/greetd.toml" "$ROOT/usr/lib/lnome-greeter/greetd.toml" 644
greeter "$G/lnome.conf" "$ROOT/usr/lib/systemd/system/greetd.service.d/lnome.conf" 644
greeter "$G/lnome-textlogin.service" "$ROOT/usr/lib/systemd/system/lnome-textlogin.service" 644
if grep -rn '/usr/local\|\.local/lnome\|@HOME@' "$ROOT/usr/lib/lnome-greeter" "$ROOT/usr/lib/systemd" \
    "$ROOT/usr/share/wayland-sessions" "$ROOT/usr/share/dbus-1"; then
    echo "!! a home or /usr/local path is left (above)" >&2
    exit 1
fi
# Every program these files name must be in the package or on this system.
for f in "$ROOT/usr/lib/lnome-greeter"/* "$ROOT/usr/lib/systemd"/*/* "$ROOT/usr/lib/systemd"/*/*/* \
    "$ROOT/usr/share/wayland-sessions"/* "$ROOT/usr/share/dbus-1/services"/*; do
    [ -f "$f" ] || continue
    # (Not Condition…= lines: those may name what must be missing.)
    for p in $(grep -v '^Condition' "$f" | grep -o '/usr/[a-z]*bin/[A-Za-z0-9_.-]*\|/usr/lib/lnome[a-z-]*/[A-Za-z0-9_.-]*' | sort -u); do
        [ -e "$ROOT$p" ] || [ -e "$p" ] || { echo "!! $f names $p, which doesn't exist" >&2; exit 1; }
    done
done
"$ROOT/usr/bin/niri" validate -c "$ROOT/usr/lib/lnome-greeter/config.kdl" >/dev/null
"$ROOT/usr/bin/lnome-shell" --greet --check

cat >"$ROOT/usr/share/doc/lnome/copyright" <<'EOF'
lnome: a desktop built on niri (GPL-3.0-or-later, https://github.com/YaLTeR/niri) with smithay
(MIT, vendored in vendor/smithay). lnome's own parts are under the same GPL-3.0-or-later.
xwayland-satellite (MPL-2.0) is included: Debian 13 doesn't package it.
On Debian systems the GPL is in /usr/share/common-licenses/GPL-3.
EOF

echo "==> package information"
install -m755 "$HERE/postinst" "$HERE/prerm" "$HERE/postrm" "$ROOT/DEBIAN/"
echo /etc/nvidia/nvidia-application-profiles-rc.d/lnome-niri >"$ROOT/DEBIAN/conffiles"
# The libraries the programs use, as Debian packages.
mkdir -p "$WORK/shlibs/debian"
printf 'Source: lnome\n\nPackage: lnome\nArchitecture: any\n' >"$WORK/shlibs/debian/control"
elves=$(find "$ROOT/usr" -type f -perm -u+x -exec sh -c 'head -c4 "$1" | grep -q ELF && echo "$1"' _ {} \;)
shlibs=$(cd "$WORK/shlibs" && dpkg-shlibdeps -O --ignore-missing-info $(for e in $elves; do printf -- '-e%s ' "$e"; done) 2>/dev/null |
    sed -n 's/^shlibs:Depends=//p')
# Libraries the programs load while running (dlopen) instead of linking: dpkg-shlibdeps can't see them,
# so nothing kept them installed. niri: Wayland (libwayland-server0 went with Mesa 26, and an apt
# autoremove took it: no desktop at all, 2026-12-23), xkbcommon-x11; lnome-shell: PAM, Wayland
# client; lnome-dialogs: libsecret. Check with: grep -aoE 'lib[a-z][A-Za-z0-9_+-]*\.so\.[0-9]+' on
# each program, minus what objdump -p lists as NEEDED.
dlopened="libwayland-server0, libwayland-client0, libwayland-egl1, libxkbcommon-x11-0, libpam0g, libsecret-1-0"
[ -n "$shlibs" ] || { echo "dpkg-shlibdeps found no libraries" >&2; exit 1; }
cat >"$ROOT/DEBIAN/control" <<EOF
Package: lnome
Version: $VERSION
Architecture: $(dpkg --print-architecture)
Maintainer: lnome <noreply@example.invalid>
Installed-Size: $(du -sk --exclude=DEBIAN "$ROOT" | cut -f1)
Depends: $shlibs, $dlopened, greetd, brightnessctl, dbus-user-session, xdg-desktop-portal (>= 1.18), systemd, xkb-data, xwayland
Recommends: pipewire-pulse, wireplumber, gnome-keyring
Section: x11
Priority: optional
Description: lnome desktop
 A Wayland desktop built on the niri compositor: top bar, dock, app grid, quick settings,
 notifications, lock and login screen, settings, portals and wallpapers. Installing it makes
 its login screen the one the computer starts with (sudo lnome-login-screen gdm goes back).
EOF

rm -rf "$OUT"
mkdir -p "$OUT"
dpkg-deb --root-owner-group -Zxz --build "$ROOT" "$OUT/lnome_${VERSION}_$(dpkg --print-architecture).deb"
cpack --config "$WORK/build/lnome-packages/CPackConfig.cmake" -B "$OUT" >/dev/null
rm -rf "$OUT/_CPack_Packages"
echo
ls -1 "$OUT"/*.deb
echo
echo "Install: sudo apt install $OUT/lnome_${VERSION}_$(dpkg --print-architecture).deb (and any of the others)"
