#!/bin/sh
# Visit 6: find WHAT reverts the iPhone from USB configuration 6 back to 2 (BusyBox / POSIX sh).
#
# Read-only. Writes ONLY inside its output directory (default /tmp/usb-revert-<timestamp>) and
# never writes to /sys, /proc, /dev or persistent storage. Never loads modules, never sends
# signals to processes it did not start, never uses SIGKILL.
#
# Phases:
#   1. static.txt   udev rules mentioning Apple / iap / bConfigurationValue, udevadm version,
#                   usbcore module parameters, kernel config (only if /proc/config.gz already
#                   exists), vmostAuxIn* processes (cmdline, status, maps libraries, fds, string
#                   hits in the executable), Cinemo usb/iap plugin string hits, /dev/bus/usb
#                   permissions, their systemd units, holders of /dev/bus/usb/*,
#                   "use iap configuration" dmesg lines, ResetMgr CoreDump slot metadata
#                   (names / sizes / mtimes only).
#   2. samples.txt  every --interval-ms (default 100) for --duration seconds (default 90, max 300):
#                   "<uptime> cfg=<bConfigurationValue> dev=<bus>/<dev> port=<port> if=[...]".
#                   Changes are flagged with "CHANGE"; holders.txt gets a holder snapshot at every
#                   change and once per --holders-secs (default 1). A "SYNC" line pairs uptime with
#                   UTC wall time every 10 s.
#      udev_monitor.txt  background `udevadm monitor --kernel --udev --property` (if present).
#   3. dmesg_after.txt, service_usb.txt (usb lines of /tmp/entry-carplay-service.log),
#      mediaplayer_usbc.txt (listing of /tmp/Mediaplayer + tails of its USB/iAP/DDPS/CarPlay traces),
#      clock.txt.
#   alpha.11: samples also carry otg=<content of /sys/kernel/debug/48890000.usb/mode> (read with
#   the shell builtin, no fork; "-" if unreadable), static.txt lists that file, and every time
#   the Apple device disappears (cfg becomes "-") drops.txt gets the OTG mode plus the last 80
#   lines of each /tmp/Mediaplayer DDPS/USBC trace (at most 10 captures).
#
# carplayd log lines start with "<CLOCK_MONOTONIC s> <UTC wall>", dmesg with kernel seconds and
# samples.txt with /proc/uptime. Visit 11/12: dmesg ran 0.75-0.85 s AHEAD of the carplayd log
# clock (DDPServer's /tmp/Mediaplayer traces follow the dmesg clock), so shift carplayd times by
# that offset before merging timelines with `sort -n`.
#
# Stop early with Ctrl-C or by creating the stop file (default /tmp/usb_revert_probe.stop).
# PROBE_ROOT / --probe-root prefixes every absolute path (host CI testing with a fake root).

set -u

R=${PROBE_ROOT:-}
OUT_DIR=""
DURATION=90
INTERVAL_MS=100
HOLDERS_SECS=1
PORT=""
UDEV_MONITOR=1
MAKE_TAR=1
STATIC_ONLY=0
STOP_FILE=/tmp/usb_revert_probe.stop
SERVICE_LOG=/tmp/entry-carplay-service.log

usage() {
    cat <<'EOF'
Usage: usb_revert_probe.sh [options]
  --out-dir PATH        Output directory (default: /tmp/usb-revert-YYYYMMDD-HHMMSS)
  --duration SECS       Capture window in seconds (default 90, max 300)
  --interval-ms MS      sysfs sample period (default 100, range 50..1000)
  --holders-secs SECS   Periodic usb-node holder scan (default 1, range 1..30)
  --port NAME           USB port to watch, e.g. 3-1 (default: first 05ac device, re-detected)
  --no-udev-monitor     Do not run `udevadm monitor` in the background
  --static-only         Only collect static.txt (no capture window)
  --stop-file PATH      Stop early when this file appears (default /tmp/usb_revert_probe.stop)
  --service-log PATH    carplayd log to excerpt (default /tmp/entry-carplay-service.log)
  --probe-root PATH     Fake root prefix for host CI testing (or PROBE_ROOT env)
  --no-tar              Do not pack <out-dir>.tar.gz
  -h, --help            Show help
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --out-dir) OUT_DIR=$2; shift 2 ;;
        --duration) DURATION=$2; shift 2 ;;
        --interval-ms) INTERVAL_MS=$2; shift 2 ;;
        --holders-secs) HOLDERS_SECS=$2; shift 2 ;;
        --port) PORT=$2; shift 2 ;;
        --no-udev-monitor) UDEV_MONITOR=0; shift ;;
        --static-only) STATIC_ONLY=1; shift ;;
        --stop-file) STOP_FILE=$2; shift 2 ;;
        --service-log) SERVICE_LOG=$2; shift 2 ;;
        --probe-root) R=$2; shift 2 ;;
        --no-tar) MAKE_TAR=0; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "usb_revert_probe.sh: unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

is_uint() {
    case "$1" in
        ''|*[!0-9]*) return 1 ;;
    esac
    return 0
}
is_uint "$DURATION" || DURATION=90
is_uint "$INTERVAL_MS" || INTERVAL_MS=100
is_uint "$HOLDERS_SECS" || HOLDERS_SECS=1
[ "$DURATION" -gt 300 ] && DURATION=300
[ "$INTERVAL_MS" -lt 50 ] && INTERVAL_MS=50
[ "$INTERVAL_MS" -gt 1000 ] && INTERVAL_MS=1000
[ "$HOLDERS_SECS" -lt 1 ] && HOLDERS_SECS=1
[ "$HOLDERS_SECS" -gt 30 ] && HOLDERS_SECS=30
case "$PORT" in
    *[!0-9.-]*) echo "usb_revert_probe.sh: invalid --port '$PORT'" >&2; exit 2 ;;
esac

TS=$(date '+%Y%m%d-%H%M%S' 2>/dev/null || echo unknown-time)
[ -n "$OUT_DIR" ] || OUT_DIR="/tmp/usb-revert-$TS"
mkdir -p "$OUT_DIR" || { echo "usb_revert_probe.sh: cannot create $OUT_DIR" >&2; exit 1; }

SYSUSB="$R/sys/bus/usb/devices"
STATIC="$OUT_DIR/static.txt"
SAMPLES="$OUT_DIR/samples.txt"
HOLDERS="$OUT_DIR/holders.txt"
UDEVMON="$OUT_DIR/udev_monitor.txt"
CLOCKF="$OUT_DIR/clock.txt"
HOLD_FLAG="$R/run/entry-carplayd-usbcfg-hold"
OWN_FLAG="$R/run/entry-carplayd-usbown"
OTG_MODE_FILE="$R/sys/kernel/debug/48890000.usb/mode"

UDEV_PID=""
STOPPING=0

# Stop only our own background child (udevadm monitor) with SIGTERM and a bounded wait (2 s);
# never SIGKILL. (SIGINT would not work: POSIX shells start background jobs with SIGINT ignored.)
stop_children() {
    if [ -n "$UDEV_PID" ]; then
        kill -TERM "$UDEV_PID" 2>/dev/null || true
        n=0
        while kill -0 "$UDEV_PID" 2>/dev/null && [ "$n" -lt 20 ]; do
            short_sleep
            n=$((n + 1))
        done
        if kill -0 "$UDEV_PID" 2>/dev/null; then
            echo "warning: udevadm monitor pid $UDEV_PID still running 2 s after SIGTERM" >> "$CLOCKF"
        else
            wait "$UDEV_PID" 2>/dev/null || true
        fi
        UDEV_PID=""
    fi
}
on_signal() {
    STOPPING=1
}
trap 'stop_children' EXIT
trap 'on_signal' INT TERM HUP

# ---- sleep helper: usleep (BusyBox) > fractional sleep > 1 s ----
SLEEP_MODE=1s
if command -v usleep >/dev/null 2>&1 && usleep 1 2>/dev/null; then
    SLEEP_MODE=usleep
elif sleep 0.01 2>/dev/null; then
    SLEEP_MODE=frac
fi
FRAC=$(awk -v ms="$INTERVAL_MS" 'BEGIN { printf "%.3f", ms / 1000 }' 2>/dev/null || echo 1)
interval_sleep() {
    case "$SLEEP_MODE" in
        usleep) usleep "$((INTERVAL_MS * 1000))" 2>/dev/null || true ;;
        frac) sleep "$FRAC" 2>/dev/null || true ;;
        *) sleep 1 2>/dev/null || true ;;
    esac
}
short_sleep() {
    case "$SLEEP_MODE" in
        usleep) usleep 100000 2>/dev/null || true ;;
        frac) sleep 0.1 2>/dev/null || true ;;
        *) sleep 1 2>/dev/null || true ;;
    esac
}

# ---- clocks ----
UP=0
UP_CS=0
read_uptime() {
    UP=0
    if [ -r "$R/proc/uptime" ]; then
        read -r UP _rest < "$R/proc/uptime" 2>/dev/null || UP=0
    fi
    case "$UP" in
        *.*) _i=${UP%%.*}; _f=${UP#*.} ;;
        *) _i=$UP; _f=00 ;;
    esac
    _f="${_f}00"
    _f=${_f%"${_f#??}"}
    is_uint "$_i" || _i=0
    case "$_f" in 0?) _f=${_f#0} ;; esac
    is_uint "$_f" || _f=0
    UP_CS=$((_i * 100 + _f))
}
clock_line() {
    read_uptime
    printf '%s %s uptime=%s wall=%s epoch=%s\n' "$1" "$UP" "$UP" \
        "$(date -u '+%Y-%m-%dT%H:%M:%SZ' 2>/dev/null)" "$(date -u '+%s' 2>/dev/null)"
}

read_attr() {
    _v=""
    if [ -r "$1" ]; then
        read -r _v < "$1" 2>/dev/null || true
    fi
    printf '%s' "$_v"
}

hdr() {
    printf '\n=== %s ===\n' "$1"
}

pad3() {
    case "$1" in
        ?) printf '00%s' "$1" ;;
        ??) printf '0%s' "$1" ;;
        *) printf '%s' "$1" ;;
    esac
}

# First Apple (05ac) device directly under /sys/bus/usb/devices (ports only, no interfaces).
detect_port() {
    for _d in "$SYSUSB"/*; do
        [ -e "$_d" ] || continue
        _n=${_d##*/}
        case "$_n" in *:*|usb*) continue ;; esac
        [ -r "$_d/idVendor" ] || continue
        _vid=""
        read -r _vid < "$_d/idVendor" 2>/dev/null || true
        if [ "$_vid" = "05ac" ]; then
            printf '%s' "$_n"
            return 0
        fi
    done
    return 1
}

# Prints "pid:comm target" for every fd that points at /dev/bus/usb/* or a sysfs
# bConfigurationValue file, then "# fd links scanned: N".
# Visit 6 fix: the old version ran `ls -l /proc/*/fd` and took the pid from BusyBox's
# "<dir>:" headers; with hundreds of short-lived processes (the udev re-add storm spawns a bash
# per event) a vanished directory shifted/omitted headers and carplayd's /dev/bus/usb/003/106
# fd was not attributed. Listing the fd symlinks themselves as operands puts the pid into every
# output line ("/proc/<pid>/fd/<n> -> <target>"), so nothing depends on headers or ordering.
holders_scan() {
    ls -l "$R"/proc/[0-9]*/fd/[0-9]* 2>/dev/null | awk '
        / -> / {
            n++
            t = $0; sub(/.* -> /, "", t)
            if (t !~ /^\/dev\/bus\/usb\// && t !~ /bConfigurationValue/) next
            l = $0; sub(/ -> .*/, "", l)
            if (match(l, /\/proc\/[0-9]+\/fd\//) == 0) next
            p = substr(l, RSTART + 6, RLENGTH - 10)
            print p, t
        }
        END { printf "# fd links scanned: %d\n", n }' 2>/dev/null | sort -u | while read -r _pid _target; do
        case "$_pid" in
            '#') printf '%s %s\n' "$_pid" "$_target"; continue ;;
        esac
        _comm=$(read_attr "$R/proc/$_pid/comm")
        printf '%s:%s %s\n' "$_pid" "${_comm:-?}" "$_target"
    done
}

# vmostAuxIn* / MediaPlayer-side processes (by /proc/<pid>/comm, never matching ourselves).
aux_pids() {
    for _c in "$R"/proc/[0-9]*/comm; do
        [ -r "$_c" ] || continue
        _comm=""
        read -r _comm < "$_c" 2>/dev/null || continue
        case "$_comm" in
            vmostAuxIn*|vmostAuxin*|MediaPlayer*|udevd|systemd-udevd|DDPServer|CARPLAY)
                _p=${_c%/comm}
                printf '%s %s\n' "${_p##*/}" "$_comm" ;;
        esac
    done
}

# ============================== Phase 1: static ==============================
{
    echo "usb_revert_probe.sh static inventory (read-only)"
    clock_line START
    echo "uname: $(uname -a 2>/dev/null)"
    echo "etc_version: $(read_attr "$R/etc/version")"
    echo "sleep_mode=$SLEEP_MODE interval_ms=$INTERVAL_MS duration=$DURATION holders_secs=$HOLDERS_SECS"

    hdr "udev rules mentioning Apple / iap / bConfigurationValue"
    for dir in "$R/etc/udev/rules.d" "$R/lib/udev/rules.d" "$R/usr/lib/udev/rules.d" "$R/run/udev/rules.d"; do
        [ -d "$dir" ] || continue
        echo "--- $dir: $(ls "$dir" 2>/dev/null | tr '\n' ' ')"
        grep -n -i -E '05ac|apple|iap|bConfigurationValue|ATTR\{configuration\}|usb_set_config' \
            "$dir"/*.rules 2>/dev/null | head -n 80
    done
    if [ -r "$R/etc/udev/udev.conf" ]; then
        echo "--- /etc/udev/udev.conf"
        grep -v '^[[:space:]]*#' "$R/etc/udev/udev.conf" 2>/dev/null | grep -v '^[[:space:]]*$'
    fi

    hdr "EntryNav2-CarPlay USB configuration hold (udev override rule + flag)"
    HOLD_RULE_F="$R/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules"
    if [ -f "$HOLD_RULE_F" ]; then
        echo "rule: present ($(wc -c < "$HOLD_RULE_F" 2>/dev/null | tr -d ' ') bytes)"
        grep -v '^[[:space:]]*#' "$HOLD_RULE_F" 2>/dev/null | grep -v '^[[:space:]]*$'
    else
        echo "rule: MISSING (${HOLD_RULE_F#"$R"})"
    fi
    echo "rules.d order (99-*): $(ls "$R/etc/udev/rules.d" 2>/dev/null | grep '^99-' | LC_ALL=C sort | tr '\n' ' ')"
    if [ -e "$HOLD_FLAG" ]; then
        echo "flag: present: $(cat "$HOLD_FLAG" 2>/dev/null)"
    else
        echo "flag: absent (${HOLD_FLAG#"$R"})"
    fi
    if [ -e "$OWN_FLAG" ]; then
        echo "own flag: present: $(cat "$OWN_FLAG" 2>/dev/null)"
    else
        echo "own flag: absent (${OWN_FLAG#"$R"})"
    fi

    hdr "udevadm / udevd"
    if command -v udevadm >/dev/null 2>&1; then
        echo "udevadm: $(command -v udevadm) version $(udevadm --version 2>/dev/null)"
    else
        echo "udevadm: not installed"
    fi

    hdr "usbcore module parameters"
    if [ -d "$R/sys/module/usbcore/parameters" ]; then
        for f in "$R/sys/module/usbcore/parameters"/*; do
            [ -r "$f" ] || continue
            echo "${f##*/}=$(read_attr "$f")"
        done
    else
        echo "/sys/module/usbcore/parameters: not present"
    fi

    hdr "kernel config (only if /proc/config.gz already exists; never loads configs.ko)"
    if [ -r "$R/proc/config.gz" ]; then
        gunzip -c "$R/proc/config.gz" 2>/dev/null | grep -E 'USB_IAP|USB_OTG|USB_PET|USB_DEFAULT_PERSIST|USB_SUSPEND' | head -n 20
    else
        echo "/proc/config.gz: not present"
    fi

    hdr "Apple devices in sysfs"
    for d in "$SYSUSB"/*; do
        [ -e "$d" ] || continue
        n=${d##*/}
        case "$n" in *:*) continue ;; esac
        [ "$(read_attr "$d/idVendor")" = "05ac" ] || continue
        printf '%s idProduct=%s busnum=%s devnum=%s bNumConfigurations=%s bConfigurationValue=%s\n' \
            "$n" "$(read_attr "$d/idProduct")" "$(read_attr "$d/busnum")" "$(read_attr "$d/devnum")" \
            "$(read_attr "$d/bNumConfigurations")" "$(read_attr "$d/bConfigurationValue")"
        echo "  attrs: $(ls "$d" 2>/dev/null | tr '\n' ' ')"
        for a in authorized avoid_reset_quirk quirks persist; do
            [ -r "$d/$a" ] && echo "  $a=$(read_attr "$d/$a")"
        done
        for i in "$d/$n":*; do
            [ -e "$i" ] || continue
            drv=$(readlink "$i/driver" 2>/dev/null)
            printf '  %s class=%s sub=%s proto=%s driver=%s\n' "${i##*/}" \
                "$(read_attr "$i/bInterfaceClass")" "$(read_attr "$i/bInterfaceSubClass")" \
                "$(read_attr "$i/bInterfaceProtocol")" "${drv##*/}"
        done
    done

    hdr "vmostAuxIn* / udevd / DDPServer / CARPLAY processes"
    aux_pids | while read -r pid comm; do
        echo "--- pid $pid comm=$comm"
        echo "cmdline: $(cat "$R/proc/$pid/cmdline" 2>/dev/null | tr '\000' ' ')"
        grep -E '^(State|PPid|Uid|Gid|Threads|voluntary|nonvoluntary)' "$R/proc/$pid/status" 2>/dev/null
        echo "exe: $(readlink "$R/proc/$pid/exe" 2>/dev/null)"
        echo "fds (usb/sys/dev/socket counts):"
        ls -l "$R/proc/$pid/fd" 2>/dev/null | awk '/->/ { t = $NF; if (t ~ /^\/dev\/bus\/usb/ || t ~ /^\/sys\// || t ~ /^\/dev\/(hid|i2c|ffs|usb)/) print "  " t; else if (t ~ /^socket:/) s++; else o++ }
            END { printf "  sockets=%d other=%d\n", s, o }'
        echo "mapped libraries (auxin/usb/udev only):"
        awk '{ print $NF }' "$R/proc/$pid/maps" 2>/dev/null | grep -i -E 'auxin|usb|udev|iap' | sort -u | sed 's/^/  /'
        case "$comm" in
            vmostAuxIn*|vmostAuxin*)
                echo "string hits in executable (count per pattern):"
                for pat in bConfigurationValue 'use iap' SETCONFIGURATION set_configuration libusb_set_configuration \
                    /sys/bus/usb /dev/bus/usb 'configuration' 'CarPlay' 'iAP2' 'roleswitch' 'RoleSwitch'; do
                    # BusyBox grep may lack -a (it does not skip binary files anyway).
                    c=$(grep -a -c -- "$pat" "$R/proc/$pid/exe" 2>/dev/null)
                    [ -n "$c" ] || c=$(grep -c -- "$pat" "$R/proc/$pid/exe" 2>/dev/null)
                    echo "  '$pat': ${c:-0}"
                done ;;
        esac
    done

    hdr "Cinemo plugins loaded by vmostAuxInUSB (usb/iap/apple/carplay names; string hit counts)"
    for f in "$R"/usr/local/lib/cinemo/* "$R"/usr/local/lib/cinemo/cinemo/*; do
        [ -f "$f" ] || continue
        b=${f##*/}
        case "$b" in
            *[Uu][Ss][Bb]*|*[Ii][Aa][Pp]*|*[Aa]pple*|*[Cc]ar[Pp]lay*|*[Ii][Pp]od*) ;;
            *) continue ;;
        esac
        sz=$(wc -c < "$f" 2>/dev/null | tr -d ' ')
        line="${f#"$R"} size=$sz"
        for pat in bConfigurationValue set_configuration SetConfiguration /dev/bus/usb /sys/bus/usb; do
            c=$(grep -a -c -- "$pat" "$f" 2>/dev/null)
            [ -n "$c" ] || c=$(grep -c -- "$pat" "$f" 2>/dev/null)
            line="$line '$pat'=${c:-0}"
        done
        echo "$line"
    done

    hdr "usbfs node permissions (/dev/bus/usb)"
    for b in "$R"/dev/bus/usb/*; do
        [ -d "$b" ] || continue
        ls -ln "$b" 2>/dev/null | sed "s#^#${b#"$R"}: #"
    done

    hdr "OTG controller mode (/sys/kernel/debug/48890000.usb/mode, read-only)"
    if [ -e "$OTG_MODE_FILE" ]; then
        ls -la "$OTG_MODE_FILE" 2>/dev/null
        if [ -r "$OTG_MODE_FILE" ]; then
            echo "otg mode: $(head -c 64 "$OTG_MODE_FILE" 2>/dev/null | tr -d '\n')"
        else
            echo "otg mode: unreadable"
        fi
    else
        echo "otg mode: absent (${OTG_MODE_FILE#"$R"}; debugfs not mounted or no permission)"
    fi

    hdr "systemd units of vmostAuxIn* (paths + ExecStart / dependencies)"
    for u in "$R"/etc/systemd/system/vmostAux*.service "$R"/lib/systemd/system/vmostAux*.service; do
        [ -r "$u" ] || continue
        echo "--- ${u#"$R"}"
        grep -E '^(ExecStart|ExecStartPre|After|Requires|Wants|User|Group|Restart)=' "$u" 2>/dev/null
    done

    hdr "Holders of /dev/bus/usb/* or bConfigurationValue (pid:comm target)"
    holders_scan

    hdr "dmesg: iap / configuration / usb 3-* lines"
    dmesg 2>/dev/null | grep -i -E 'use iap|configuration|usbfs|usb [0-9]+-[0-9.]+:' | tail -n 60

    hdr "ResetMgr CoreDump slots (names / sizes / mtimes only; contents not read)"
    CD="$R/var/local/data/ResetMgr/CoreDump"
    if [ -d "$CD" ]; then
        ls -la "$CD" 2>/dev/null
        for s in "$CD"/*; do
            [ -d "$s" ] || continue
            echo "--- ${s#"$R"}"
            ls -la "$s" 2>/dev/null
        done
    else
        echo "${CD#"$R"}: not present"
    fi
    clock_line STATIC_END
} > "$STATIC" 2>&1

if [ "$STATIC_ONLY" -eq 1 ]; then
    echo "usb_revert_probe: static inventory written to $STATIC"
    trap - EXIT
    exit 0
fi

# ============================== Phase 2: capture ==============================
rm -f "$STOP_FILE" 2>/dev/null || true
{
    clock_line CAPTURE_START
} > "$CLOCKF"

if [ "$UDEV_MONITOR" -eq 1 ] && command -v udevadm >/dev/null 2>&1; then
    udevadm monitor --kernel --udev --property > "$UDEVMON" 2>&1 &
    UDEV_PID=$!
    echo "udevadm monitor pid=$UDEV_PID" >> "$CLOCKF"
else
    echo "udevadm monitor: not started (missing or --no-udev-monitor)" > "$UDEVMON"
fi

dmesg 2>/dev/null > "$OUT_DIR/dmesg_before.txt" || true

echo "# <uptime> cfg=<bConfigurationValue> dev=<busnum>/<devnum> port=<port> if=[<interfaces>] hold=<usbcfg hold flag 0|1> own=<usbown flag 0|1> node=<ls -ln mode:uid:gid of /dev/bus/usb/BBB/DDD, refreshed every 10 samples>" > "$SAMPLES"
: > "$HOLDERS"

read_uptime
DEADLINE_CS=$((UP_CS + DURATION * 100))
MAX_SAMPLES=$((DURATION * 1000 / INTERVAL_MS + 10))
HOLDER_EVERY=$((HOLDERS_SECS * 1000 / INTERVAL_MS))
[ "$HOLDER_EVERY" -lt 1 ] && HOLDER_EVERY=1
SYNC_EVERY=$((10000 / INTERVAL_MS))
[ "$SYNC_EVERY" -lt 1 ] && SYNC_EVERY=1

drop_capture() {
    printf '=== drop #%s at uptime %s (was: %s) otg=%s\n' "$1" "$UP" "$prev_state" "$otg"
    MPD="$R/tmp/Mediaplayer"
    for f in "$MPD"/*; do
        [ -f "$f" ] || continue
        b=${f##*/}
        case "$b" in
            *_[Dd][Dd][Pp][Ss]_*|*_[Uu][Ss][Bb][Cc]_*) ;;
            *) continue ;;
        esac
        echo "--- ${f#"$R"} (last 80 lines)"
        tail -n 80 "$f" 2>/dev/null
    done
}

drop_caps=0
cur_port=$PORT
node_key=""
node_perm=-
prev_state=""
changes=0
i=0
stop_reason=duration
while [ "$i" -lt "$MAX_SAMPLES" ]; do
    if [ "$STOPPING" -eq 1 ]; then stop_reason=signal; break; fi
    if [ -e "$STOP_FILE" ]; then stop_reason=stop-file; break; fi
    read_uptime
    if [ "$UP_CS" -ge "$DEADLINE_CS" ]; then break; fi

    if [ -z "$PORT" ]; then
        if [ -z "$cur_port" ] || [ ! -e "$SYSUSB/$cur_port/idVendor" ]; then
            cur_port=$(detect_port || true)
        fi
    fi
    cfg=-; bus=-; dev=-; ifs=""
    if [ -n "$cur_port" ] && [ -d "$SYSUSB/$cur_port" ]; then
        d="$SYSUSB/$cur_port"
        cfg=""; bus=""; dev=""
        read -r cfg 2>/dev/null < "$d/bConfigurationValue" || true
        read -r bus 2>/dev/null < "$d/busnum" || true
        read -r dev 2>/dev/null < "$d/devnum" || true
        [ -n "$cfg" ] || cfg=-
        for it in "$d/$cur_port":*; do
            [ -e "$it" ] || continue
            ifs="$ifs${ifs:+,}${it##*/}"
        done
    fi
    hold=0
    [ -e "$HOLD_FLAG" ] && hold=1
    own=0
    [ -e "$OWN_FLAG" ] && own=1
    # alpha.10: node owner/mode (0600 root:root while carplayd owns the iPhone). One ls per
    # device change and every 10th sample, so udev's chmod right after `add` is seen too.
    if [ "$bus/$dev" != "$node_key" ] || [ $((i % 10)) -eq 0 ]; then
        node_key="$bus/$dev"
        node_perm=-
        case "$bus$dev" in
            *[!0-9]*|"") ;;
            *)
                np=$(printf '%s/dev/bus/usb/%03d/%03d' "$R" "$bus" "$dev")
                node_perm=$(ls -ln "$np" 2>/dev/null | awk '{print $1 ":" $3 ":" $4; exit}')
                [ -n "$node_perm" ] || node_perm=-
                ;;
        esac
    fi
    otg=-
    if [ -r "$OTG_MODE_FILE" ]; then
        read -r otg 2>/dev/null < "$OTG_MODE_FILE" || otg=-
        [ -n "$otg" ] || otg=-
    fi
    state="cfg=$cfg dev=$bus/$dev port=${cur_port:--} if=[$ifs] hold=$hold own=$own node=$node_perm otg=$otg"
    if [ "$state" != "$prev_state" ]; then
        # alpha.11: the Apple device vanished -> snapshot DDPServer / vmostAuxInUSB traces.
        case "$prev_state" in
            ""|cfg=-\ *) ;;
            *)
                if [ "$cfg" = "-" ] && [ "$drop_caps" -lt 10 ]; then
                    drop_caps=$((drop_caps + 1))
                    drop_capture "$drop_caps" >> "$OUT_DIR/drops.txt"
                fi
                ;;
        esac
        if [ -n "$prev_state" ]; then
            changes=$((changes + 1))
            printf '%s CHANGE %s (was %s)\n' "$UP" "$state" "$prev_state" >> "$SAMPLES"
        else
            printf '%s FIRST %s\n' "$UP" "$state" >> "$SAMPLES"
        fi
        prev_state=$state
        {
            printf '%s holders at change #%s (%s)\n' "$UP" "$changes" "$state"
            holders_scan | sed 's/^/  /'
        } >> "$HOLDERS"
    else
        printf '%s %s\n' "$UP" "$state" >> "$SAMPLES"
        if [ $((i % HOLDER_EVERY)) -eq 0 ]; then
            {
                printf '%s holders (periodic)\n' "$UP"
                holders_scan | sed 's/^/  /'
            } >> "$HOLDERS"
        fi
    fi
    if [ $((i % SYNC_EVERY)) -eq 0 ]; then
        clock_line SYNC >> "$SAMPLES"
    fi
    i=$((i + 1))
    interval_sleep
done

stop_children

# ============================== Phase 3: after ==============================
{
    clock_line CAPTURE_END
    echo "samples=$i changes=$changes stop_reason=$stop_reason sleep_mode=$SLEEP_MODE"
} >> "$CLOCKF"
dmesg 2>/dev/null > "$OUT_DIR/dmesg_after.txt" || true
if [ -r "$R$SERVICE_LOG" ]; then
    grep -E 'usb|USBMUX|lockdown|scheduling|daemon:' "$R$SERVICE_LOG" 2>/dev/null | tail -n 600 > "$OUT_DIR/service_usb.txt"
else
    echo "$SERVICE_LOG: not present" > "$OUT_DIR/service_usb.txt"
fi
# Visit 6 fix: the old "*_USBC_*" glob matched nothing (that boot only had <pid>_DDPS_<n>.txt and
# the trace names vary by service instance). List the directory, then tail every USB / iAP /
# DDPS trace (case-insensitive, one sub-directory level).
{
    MP="$R/tmp/Mediaplayer"
    if [ -d "$MP" ]; then
        echo "--- ls -la /tmp/Mediaplayer"
        ls -la "$MP" 2>/dev/null
        found=0
        for f in "$MP"/* "$MP"/*/*; do
            [ -f "$f" ] || continue
            b=${f##*/}
            case "$b" in
                *[Uu][Ss][Bb]*|*[Ii][Aa][Pp]*|*[Dd][Dd][Pp][Ss]*|*[Cc][Aa][Rr][Pp][Ll][Aa][Yy]*) ;;
                *) continue ;;
            esac
            found=$((found + 1))
            echo "--- ${f#"$R"} (last 200 lines)"
            tail -n 200 "$f" 2>/dev/null
        done
        echo "--- matching traces: $found"
    else
        echo "/tmp/Mediaplayer: not present"
    fi
} > "$OUT_DIR/mediaplayer_usbc.txt"
{
    echo "usb_revert_probe summary"
    cat "$CLOCKF"
    echo "--- configuration changes (samples.txt)"
    grep -E ' (FIRST|CHANGE) ' "$SAMPLES" | head -n 60
    echo "--- dmesg 'use iap configuration' (after)"
    grep -i 'use iap' "$OUT_DIR/dmesg_after.txt" 2>/dev/null | tail -n 10
    echo "--- carplayd SETCONFIGURATION / revert lines"
    grep -E 'SETCONFIGURATION|reverted|sysfs fallback|kernel configuration is now|usbcfg-hold' \
        "$OUT_DIR/service_usb.txt" 2>/dev/null | tail -n 40
} > "$OUT_DIR/SUMMARY.txt"

trap - EXIT
if [ "$MAKE_TAR" -eq 1 ]; then
    parent=$(dirname -- "$OUT_DIR")
    base=$(basename -- "$OUT_DIR")
    if tar -czf "$OUT_DIR.tar.gz" -C "$parent" "$base" 2>/dev/null; then
        echo "usb_revert_probe: wrote $OUT_DIR.tar.gz"
    else
        echo "usb_revert_probe: tar failed; results are in $OUT_DIR"
    fi
else
    echo "usb_revert_probe: results in $OUT_DIR"
fi
echo "usb_revert_probe: samples=$i changes=$changes stop_reason=$stop_reason"
exit 0
