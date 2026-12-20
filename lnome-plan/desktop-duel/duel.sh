# duel.sh gnome|lnome NIRI: one desktop on a made-up 1080p screen, sealed off from the real session.
D=$(mktemp -d "$PWD/duel-$1-XXXXXX") || exit 1
mkdir -p "$D/home/.config/lnome" "$D/rt"; chmod 700 "$D/rt"
cp "$3" "$D/home/.config/lnome/config.kdl"
X=$([ "$1" = gnome ] && echo GNOME || echo lnome:niri:GNOME)
env -i PATH=$HOME/.local/lnome/bin:/usr/bin:/bin:$HOME/.local/bin LANG=C.UTF-8 USER="$USER" HOME="$D/home" XDG_RUNTIME_DIR="$D/rt" \
  XDG_CURRENT_DESKTOP=$X XDG_SESSION_TYPE=wayland LNOME_GREETER_BACKGROUNDS=/nonexistent D="$D" T="$PWD" NIRI="$2" bash "$PWD/duel-inner.sh" "$1"
