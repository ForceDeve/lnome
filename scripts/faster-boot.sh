#!/bin/sh
# Less waiting between the power button and the login screen:
#
#   sudo scripts/faster-boot.sh          a 1 s boot menu, and a startup image with only what this
#                                        computer needs (made for the running kernel only: the other
#                                        kernels in the menu keep their full one, as a way back)
#   sudo scripts/faster-boot.sh --undo   as it was
#
# Any key during that second stops the countdown, to pick another system.
set -eu

ROOT=${LNOME_TEST_ROOT:-} # for trying it on copies of the files; runs no system tools then
GRUB=$ROOT/etc/default/grub
IMAGE=$ROOT/etc/initramfs-tools/conf.d/lnome-faster-boot
KEPT=$ROOT/etc/default/grub.before-lnome

if [ -z "$ROOT" ] && [ "$(id -u)" != 0 ]; then
    echo "Run it with sudo: sudo $0 $*" >&2
    exit 1
fi

apply() {
    [ -n "$ROOT" ] && return
    update-grub
    update-initramfs -u -k "$(uname -r)"
}

if [ "${1:-}" = --undo ]; then
    [ -e "$KEPT" ] && mv -f "$KEPT" "$GRUB"
    rm -f "$IMAGE"
    apply
    echo "Back as it was, from the next start."
    exit 0
fi

[ -e "$KEPT" ] || cp -p "$GRUB" "$KEPT"
if grep -q '^GRUB_TIMEOUT=' "$GRUB"; then
    sed -i 's/^GRUB_TIMEOUT=.*/GRUB_TIMEOUT=1/' "$GRUB"
else
    echo 'GRUB_TIMEOUT=1' >>"$GRUB"
fi
mkdir -p "$(dirname "$IMAGE")"
echo 'MODULES=dep' >"$IMAGE"
apply
echo "Done, from the next start. As it was: sudo $0 --undo"
