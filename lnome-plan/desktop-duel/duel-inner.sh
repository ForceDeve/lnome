cat > "$D/sys.conf" <<E
<busconfig><type>system</type><listen>unix:path=$D/rt/sysbus</listen><auth>EXTERNAL</auth><policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/><allow user="*"/></policy></busconfig>
E
export DBUS_SYSTEM_BUS_ADDRESS="unix:path=$D/rt/sysbus" DBUS_SESSION_BUS_ADDRESS="unix:path=$D/rt/bus"
dbus-daemon --config-file="$D/sys.conf" --nofork 2>/dev/null &
dbus-daemon --session --address="$DBUS_SESSION_BUS_ADDRESS" --nofork 2>/dev/null &
sleep 0.5
mine(){ grep -lzsxF "XDG_RUNTIME_DIR=$D/rt" /proc/[0-9]*/environ | cut -d/ -f3 | grep -vx $$; }
ns(){ cat /proc/$1/task/*/schedstat 2>/dev/null | awk '{s+=$1}END{printf "%d",s/1000}'; }
# CPU of the main program, and of the desktop as a whole (all but the test app and buses)
snap(){ for p in $DESK; do echo "$p $(ns $p) $(cat /proc/$p/task/*/status 2>/dev/null | awk '/^voluntary/{s+=$2}END{print s+0}')"; done; }
load(){ t=$(date +%s%N); snap > $D/s1; sleep $2; u=$(( ($(date +%s%N)-t)/1000 )); snap > $D/s2
 awk -v n="$1" -v m=$M -v u=$u 'NR==FNR{c[$1]=$2;w[$1]=$3;next} $2>=c[$1]&&$3>=w[$1]{all+=$2-c[$1];k+=$3-w[$1];if($1==m)a=$2-c[$1]}END{printf "%-16s main program %.2f %%  whole desktop %.2f %%  wake-ups/s %.0f\n",n,a*100/u,all*100/u,k*1e6/u}' $D/s1 $D/s2; }
if [ $1 = gnome ]; then
 gnome-shell --headless --wayland --no-x11 --virtual-monitor 1920x1080 --wayland-display wl-g > "$D/log" 2>&1 & M=$!
 for i in $(seq 100); do gdbus call --session -d org.gnome.Shell -o /org/gnome/Shell -m org.freedesktop.DBus.Properties.Get org.gnome.Shell ShellVersion >/dev/null 2>&1 && break; sleep .1; done
 gdbus call --session -d org.gnome.Shell -o /org/gnome/Shell -m org.freedesktop.DBus.Properties.Set org.gnome.Shell OverviewActive '<false>' >/dev/null
 export WAYLAND_DISPLAY=wl-g
else
 DISPLAY=:none LNOME_TEST_SCREEN=1920x1080 "$NIRI" --session > "$D/log" 2>&1 & M=$!
 sleep 2; export WAYLAND_DISPLAY=$(cd "$D/rt"; ls -d wayland-* | grep -v lock | head -1)
fi
sleep 12; DESK=$(for p in $(mine); do case "$(cat /proc/$p/comm 2>/dev/null)" in dbus-daemon|bash|sleep|grep|cut|'') ;; *) echo $p;; esac; done); sleep .2; DESK=$(for p in $DESK; do [ -d /proc/$p ] && echo $p; done)
echo "=== $1"; for p in $DESK; do echo "$(awk '/^Pss:/{print $2}' /proc/$p/smaps_rollup) $(awk '/^Private/{a+=$2}END{print a}' /proc/$p/smaps_rollup) $(cat /proc/$p/comm)"; done | sort -rn | awk '{p+=$1;q+=$2;l=l sprintf("%s %.0f, ",$3,$1/1024)}END{printf "memory %.0f MB (own %.0f) in %d programs: %s\n",p/1024,q/1024,NR,l}'
load still 10
GSK_RENDERER=cairo WAYLAND_DEBUG=client FHI -e "$T/spin.sh" > "$D/fhi.log" 2>&1 & F=$!
sleep 5; n=$(grep -c 'wl_surface@[0-9]*.commit' "$D/fhi.log"); load "FHI drawing" 12
echo "FHI pictures/s $(( ($(grep -c 'wl_surface@[0-9]*.commit' "$D/fhi.log")-n)/12 )), size $(grep -o 'toplevel@[0-9]*.configure([0-9]*, [0-9]*' "$D/fhi.log" | tail -1), $(grep -c nvidia-drm-outputclass /dev/null; grep -oE 'libnvidia-eglcore|swrast_dri|kms_swrast' /proc/$M/maps | sort -u | tr '\n' ' ')"
kill $F; sleep 1
[ -x "$T/steady60" ] && { GSK_RENDERER=cairo "$T/steady60" >"$D/s60.log" 2>&1 & S=$!; sleep 3; [ $1 = lnome ] && NIRI_SOCKET=$(find $D/rt -maxdepth 2 -name "niri*.sock" | head -1) $NIRI msg action screenshot-screen --path $D/shot.png > $D/shot.log 2>&1; sleep 1; load "60 pictures/s" 8; kill $S; }
echo "video app: $(head -1 "$D/s60.log"), $(tail -1 "$D/s60.log")"
grep -iE 'panic|error' "$D/log" | head -6 | cut -c1-200
for p in $(mine); do kill $p 2>/dev/null; done; sleep 1.5; for p in $(mine); do [ "$(cat /proc/$p/comm)" = sleep ] || kill -9 $p 2>/dev/null; done; sleep .3
echo "left running: $(for p in $(mine); do cat /proc/$p/comm; done 2>/dev/null | tr '\n' ' ')"
