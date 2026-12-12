#!/bin/sh
APPDIR="$(dirname "$0")"
cd "$APPDIR" || exit 1
export LD_LIBRARY_PATH="/usr/trimui/lib:$APPDIR/lib:$LD_LIBRARY_PATH"
export SDL_NOMOUSE=1
chmod +x ./kikoeru ./bin/ffmpeg 2>/dev/null || true

STOPPED_FILE=/tmp/kikoeru_stopped_pids
rm -f "$STOPPED_FILE"

pause_matching() {
    pat="$1"
    for p in /proc/[0-9]*; do
        pid="${p#/proc/}"
        [ "$pid" = "$$" ] && continue
        [ -r "$p/cmdline" ] || continue
        cmd=$(tr '\0' ' ' < "$p/cmdline" 2>/dev/null)
        case "$cmd" in
            *"$pat"*)
                if kill -STOP "$pid" 2>/dev/null; then
                    echo "$pid" >> "$STOPPED_FILE"
                fi
                ;;
        esac
    done
}

pause_matching "led_daemon.sh"
pause_matching "cpumax_boot.sh"
killall -STOP led_daemon.sh 2>/dev/null || true
killall -STOP cpumax_boot.sh 2>/dev/null || true

if [ -f app.log ]; then
    LOG_SZ=$(wc -c < app.log 2>/dev/null || echo 0)
    if [ "$LOG_SZ" -gt 524288 ] 2>/dev/null; then
        mv -f app.log app.log.old 2>/dev/null || : > app.log
    fi
fi

echo "=== launch $(date) ===" >> app.log
./kikoeru >> app.log 2>&1
RC=$?
echo "=== exit rc=$RC ===" >> app.log
rm -f /tmp/kikoeru.ctl /tmp/kikoeru.pid

if [ -f "$STOPPED_FILE" ]; then
    while read -r pid; do
        [ -n "$pid" ] && kill -CONT "$pid" 2>/dev/null || true
    done < "$STOPPED_FILE"
    rm -f "$STOPPED_FILE"
fi
if [ -f /tmp/kikoeru_uv_stock ]; then
    STOCK_REG0=$(cat /tmp/kikoeru_uv_stock 2>/dev/null)
    if [ -n "$STOCK_REG0" ] && [ -w /sys/kernel/debug/regmap/6-0041/registers ]; then
        echo "00 $STOCK_REG0" > /sys/kernel/debug/regmap/6-0041/registers 2>/dev/null || true
        sleep 0.05 2>/dev/null || true
    fi
    rm -f /tmp/kikoeru_uv_stock
    for c in 1 2 3; do
        echo 1 > "/sys/devices/system/cpu/cpu$c/online" 2>/dev/null || true
    done
    echo ondemand > /sys/devices/system/cpu/cpufreq/policy0/scaling_governor 2>/dev/null || true
    echo 408000 > /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null || true
    echo 2000000 > /sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq 2>/dev/null || true
fi
for c in 1 2 3; do
    echo 1 > "/sys/devices/system/cpu/cpu$c/online" 2>/dev/null || true
done
if [ -f /tmp/kikoeru_wifi_blocked ]; then
    rfkill unblock wifi 2>/dev/null || true
    rm -f /tmp/kikoeru_wifi_blocked
fi
if [ -f /tmp/kikoeru_keep_awake ]; then
    rm -f /tmp/stay_awake /tmp/stay_alive /tmp/kikoeru_keep_awake
fi
killall -CONT cpumax_boot.sh 2>/dev/null || true
killall -CONT led_daemon.sh 2>/dev/null || true
exit $RC
