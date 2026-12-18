#!/bin/sh
# Measures what each wallpaper scene and style costs: lnome-wallpaper CPU, niri CPU, GPU busy and
# GPU watts (NVIDIA only for now), averaged over a window. It switches [wallpaper] in settings.ini
# and puts the original file back at the end (also on Ctrl+C).
#
#   lnome-wallpaper/measure.sh [seconds per run] [scenes...]
#
# Keep the screen still while it runs: windows moving or redrawing are counted too.
set -u
SECS=${1:-15}
[ $# -gt 0 ] && shift
SCENES=${*:-"blackhole aurora nebula starfield plasma meadow hands"}
INI=$HOME/.config/lnome/settings.ini
BACKUP=$(mktemp)
cp "$INI" "$BACKUP"
restore() { cat "$BACKUP" > "$INI"; rm -f "$BACKUP"; }
trap 'restore; exit 130' INT TERM

# set KEY VALUE ...: change keys inside [wallpaper], keeping the file's inode (the watcher follows it)
set_keys() {
	tmp=$(mktemp)
	awk -v kv="$*" 'BEGIN { n = split(kv, a, " "); for (i = 1; i < n; i += 2) want[a[i]] = a[i + 1] }
		/^\[/ { sec = $0 }
		sec == "[wallpaper]" { split($0, p, "="); if (p[1] in want) { print p[1] "=" want[p[1]]; next } }
		{ print }' "$INI" > "$tmp"
	cat "$tmp" > "$INI"
	rm -f "$tmp"
}

ticks() { awk '{ print $14 + $15 }' "/proc/$1/stat" 2>/dev/null || echo 0; }
hz=$(getconf CLK_TCK)
gpu=$(command -v nvidia-smi >/dev/null && echo nvidia || echo none)

measure() { # label
	sleep 6 # reload, black hole trace, first frames
	W=$(pgrep -x lnome-wallpaper | head -1); N=$(pgrep -x niri | head -1)
	w0=$(ticks "$W"); n0=$(ticks "$N")
	if [ "$gpu" = nvidia ]; then
		nvidia-smi --query-gpu=power.draw,utilization.gpu --format=csv,noheader,nounits -lms 500 > "$BACKUP.gpu" &
		gp=$!
	fi
	sleep "$SECS"
	[ "$gpu" = nvidia ] && kill "$gp" 2>/dev/null
	w1=$(ticks "$W"); n1=$(ticks "$N")
	g=$( [ "$gpu" = nvidia ] && awk -F', *' '{ p += $1; u += $2; n++ } END { if (n) printf "%5.2f W %4.1f %%", p / n, u / n }' "$BACKUP.gpu")
	awk -v l="$1" -v w=$((w1 - w0)) -v n=$((n1 - n0)) -v s="$SECS" -v hz="$hz" -v g="$g" \
		'BEGIN { printf "%-22s wallpaper %5.1f %%  niri %5.1f %%  GPU %s\n", l, 100 * w / hz / s, 100 * n / hz / s, g }'
	rm -f "$BACKUP.gpu"
}

echo "power profile: $(powerprofilesctl get 2>/dev/null || echo ?), $SECS s per run"
set_keys generated none
measure "no scene (your file)"
for s in $SCENES; do
	set_keys generated "$s" style normal
	measure "$s normal"
	set_keys generated "$s" style dither pixel-size 3 dither bayer8
	measure "$s dither px3"
	set_keys generated "$s" style ascii columns 400
	measure "$s ascii 400"
done
restore
trap - INT TERM
echo "settings.ini restored"
