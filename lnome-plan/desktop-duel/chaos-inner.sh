cat > "$D/sys.conf" <<E
<busconfig><type>system</type><listen>unix:path=$D/rt/sysbus</listen><auth>EXTERNAL</auth><policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/><allow user="*"/></policy></busconfig>
E
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$D/rt/sysbus" DBUS_SESSION_BUS_ADDRESS="unix:path=$D/rt/bus"; RANDOM=$SEED
dbus-daemon --config-file="$D/sys.conf" --nofork 2>/dev/null &
dbus-daemon --session --address="$DBUS_SESSION_BUS_ADDRESS" --nofork 2>/dev/null &
sleep 0.5
mine(){ grep -lzsxF "XDG_RUNTIME_DIR=$D/rt" /proc/[0-9]*/environ | cut -d/ -f3 | grep -vx $$; }
DISPLAY=:none LNOME_TEST_SCREEN=1920x1080 "$NIRI" --session > "$D/log" 2>&1 & M=$!
sleep 4; export WAYLAND_DISPLAY=$(cd "$D/rt"; ls -d wayland-* | grep -v lock | head -1) NIRI_SOCKET=$(find "$D/rt" -maxdepth 2 -name 'niri*.sock' | head -1) GSK_RENDERER=cairo
acts=(close-window fullscreen-window toggle-windowed-fullscreen focus-window-previous focus-column-left focus-column-right focus-column-first focus-column-last
 move-column-left move-column-right move-column-to-first move-column-to-last focus-window-down focus-window-up move-window-down move-window-up
 consume-or-expel-window-left consume-or-expel-window-right consume-window-into-column expel-window-from-column swap-window-left swap-window-right
 toggle-column-tabbed-display center-column center-window center-visible-columns focus-workspace-down focus-workspace-up focus-workspace-previous
 move-window-to-workspace-down move-window-to-workspace-up move-column-to-workspace-down move-column-to-workspace-up move-workspace-down move-workspace-up
 switch-preset-column-width switch-preset-window-height maximize-column maximize-window-to-edges reset-window-height expand-column-to-available-width
 toggle-window-floating toggle-window-floating switch-focus-between-floating-and-tiling toggle-overview toggle-window-rule-opacity show-hotkey-overlay
 load-config-file do-screen-transition "set-column-width +10%" "set-column-width -15%" "set-window-height 30%" "set-window-width 200" "set-window-height 1"
 "move-floating-window -x +4000 -y -3000" "set-column-width 99999" minimize-window "set-tiling-mode true" "set-tiling-mode false")
w=(); n=0; open(){ "$APP" "w$n" >/dev/null 2>&1 & w+=($!); n=$((n+1)); }
for i in 1 2 3 4; do open; done; end=$((SECONDS+SECS)); k=0; bad=0; slow=0
while [ $SECONDS -lt $end ] && kill -0 $M 2>/dev/null; do
 case $((RANDOM%25)) in
  0|1) [ ${#w[@]} -lt 14 ] && open;;
  2) i=$((RANDOM%${#w[@]})); kill -9 ${w[$i]} 2>/dev/null; unset "w[$i]"; w=("${w[@]}"); [ ${#w[@]} -lt 3 ] && open;;
  *) a=$(date +%s%N); timeout 5 $NIRI msg action ${acts[$((RANDOM%${#acts[@]}))]} >/dev/null 2>>"$D/msg"; [ $? = 124 ] && slow=$((slow+1)); d=$(( ($(date +%s%N)-a)/1000000 )); [ $d -gt ${max:-0} ] && max=$d;;
 esac; k=$((k+1)); [ $((k%600)) = 0 ] && mem="$mem $(awk '/RssAnon/{print int($2/1024)}' /proc/$M/status)"; done 2>/dev/null
kill -0 $M 2>/dev/null && echo "seed $SEED: niri lived through $k random steps, $n windows; slowest answer ${max} ms, $slow stuck" || { wait $M; echo "seed $SEED: NIRI DIED after $k steps, code $?"; }
sort "$D/msg" 2>/dev/null | uniq -c | sort -rn | head -4 | cut -c1-160
if [ -n "$LOCK" ] || [ "$SEED" = 1 ]; then
 lock(){ for p in $(mine); do case "$(tr '\0' ' ' </proc/$p/cmdline 2>/dev/null)" in *lnome-shell*--lock*|swaylock*) echo $p;; esac; done; }
 lnome-lock >/dev/null 2>&1; sleep 1
 for r in 1 2 3 4; do L=$(lock); echo "lock screen: $(for p in $L; do cat /proc/$p/comm; done | sort -u | tr '\n' ' ')"
  n=$(grep -c 'replacing existing dead' "$D/log"); t=$(date +%s%N); kill -9 $L
  for i in $(seq 250); do [ $(grep -c 'replacing existing dead' "$D/log") -gt $n ] && break; sleep .1; done
  [ $i -lt 250 ] && echo "  killed it; locked by a new one after $(( ($(date +%s%N)-t)/1000000 )) ms" || echo "  NOT BACK after 25 s"; sleep .5; done
 echo "unlocked at any time: $(grep -c 'unlocking session' "$D/log")"
fi
grep -aiE 'panicked|ERROR' "$D/log" | sed 's/^[^ ]* //' | sort | uniq -c | sort -rn | head -8 | cut -c1-220
echo "niri's own memory every 600 steps:$mem, now: $(awk '/RssAnon/{print int($2/1024)" MB"}' /proc/$M/status 2>/dev/null)"
for p in $(mine); do kill $p 2>/dev/null; done; sleep 1.5; for p in $(mine); do kill -9 $p 2>/dev/null; done; echo "log: $D/log"
