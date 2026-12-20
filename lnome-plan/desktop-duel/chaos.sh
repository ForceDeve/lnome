#!/bin/bash
# chaos.sh NIRI BINDIR CONFIG SECONDS SEED: lnome in a sealed session on a made-up screen, with windows coming, going and being killed,
# and random commands all the while; then its lock screen is killed three times. Says whether niri lived.
D=$(mktemp -d "${TMPDIR:-/tmp}/chaos-XXXXXX") || exit 1
mkdir -p "$D/home/.config/lnome" "$D/rt" "$D/bin"; chmod 700 "$D/rt"; cp "$3" "$D/home/.config/lnome/config.kdl"
for f in "$2"/*; do ln -s "$f" "$D/bin/"; done; cp "$(dirname "$0")/../../resources/lnome-lock" "$D/bin/.l"; mv -f "$D/bin/.l" "$D/bin/lnome-lock"
env -i PATH="$D/bin:/usr/bin:/bin" LANG=C.UTF-8 USER="$USER" HOME="$D/home" XDG_RUNTIME_DIR="$D/rt" XDG_CURRENT_DESKTOP=lnome:niri:GNOME \
  XDG_SESSION_TYPE=wayland LNOME_GREETER_BACKGROUNDS=/nonexistent D="$D" T="$(cd "$(dirname "$0")" && pwd)" NIRI="$1" SECS="$4" SEED="$5" APP="$APP" bash "$(dirname "$0")/chaos-inner.sh"
