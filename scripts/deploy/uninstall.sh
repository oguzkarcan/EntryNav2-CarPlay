#!/bin/sh
# Safe uninstaller / rollback for EntryNav2-CarPlay (BusyBox / POSIX sh).
#
# Reads <root>/var/local/data/CarPlay/.install-backup/manifest.txt and:
#   * Restores every backed-up pre-existing file byte-for-byte with original mode
#   * Removes every file newly added by install.sh
#   * Removes newly created directories in reverse order (only if empty)
#   * Removes the udev USB configuration hold rule + the /run hold flag and reloads udev rules

set -eu

ROOT="${CARPLAY_ROOT:-/}"
DRY_RUN=0
NO_REMOUNT=0
KEEP_DATA=0

usage() {
    cat <<'EOF'
Usage: uninstall.sh [options]
  --root PATH          Target root directory (default: /; override for fake-root tests)
  --keep-data          Keep user data files in <root>/var/local/data/CarPlay after restoring backups
  --no-remount         Skip mount -o remount,rw/ro /
  --dry-run            Print every action without modifying anything
  -h, --help           Show help
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --root)
            ROOT=$2; shift 2 ;;
        --keep-data)
            KEEP_DATA=1; shift ;;
        --no-remount)
            NO_REMOUNT=1; shift ;;
        --dry-run)
            DRY_RUN=1; shift ;;
        -h|--help)
            usage; exit 0 ;;
        *)
            echo "uninstall.sh: unknown option: $1" >&2
            usage >&2
            exit 2 ;;
    esac
done

if [ "$ROOT" = "/" ]; then
    R=""
    IS_LIVE_ROOT=1
else
    R=${ROOT%/}
    IS_LIVE_ROOT=0
    NO_REMOUNT=1
fi

BACKUP_REL="var/local/data/CarPlay/.install-backup"
BACKUP_DIR="$R/$BACKUP_REL"
MANIFEST="$BACKUP_DIR/manifest.txt"
DIRS_LOG="$BACKUP_DIR/created_dirs.txt"
FILES_DIR="$BACKUP_DIR/files"
DATA_DIR="$R/var/local/data/CarPlay"
UDEV_RULE_REL="etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules"
USBCFG_HOLD_FLAG="$R/run/entry-carplayd-usbcfg-hold"
USB_OWN_FLAG="$R/run/entry-carplayd-usbown"
UDEV_RULE_REMOVED=0

# Runtime files created by carplayd / libEntryCarPlay.so in /var/local/data/CarPlay
# (not in install manifest; removed on full uninstall unless --keep-data is given).
RUNTIME_DATA_FILES="
app-guard
bootguard
usb
autostart
entry-direct
maintenance
vehicle
app.log
app.old.log
app.disable
killswitch
identity.bin
controllers.bin
accessory_ltpk.key
controller_pairings.tsv
lockdown_pairings.bin
last_run.txt
keep_logs
wireless_dongle
car_speakers
car_speakers.refused
voice_key_off
role_swap.disabled
role_swap.reset
role_swap.trial
role_swap.log
settings-restart
ddp-needs-reboot
kombi-off
kombi-up
enable-home-bar
carplayd.log
carplayd.old.log
update-pending
carplay.conf.bak
update-pubkey.hex
role_swap.trial
role_swap.log
role_swap.old.log
fast_restart.disabled
update-report.txt
"

remove_runtime_data_files() {
    if [ "$KEEP_DATA" -eq 1 ] || [ ! -d "$DATA_DIR" ]; then
        return 0
    fi
    for _rdf in $RUNTIME_DATA_FILES; do
        _p="$DATA_DIR/$_rdf"
        if [ -e "$_p" ] || [ -L "$_p" ]; then
            log_act "rm -f $_p"
            [ "$DRY_RUN" -eq 1 ] || rm -f "$_p"
        fi
    done
}

log_act() {
    if [ "$DRY_RUN" -eq 1 ]; then
        printf '[dry-run] %s\n' "$*"
    else
        printf '[uninstall] %s\n' "$*"
    fi
}

REMOUNTED_RW=0
remount_root_ro() {
    sync || true
    if ! mount -o remount,ro /; then
        echo "WARNING: mount -o remount,ro / failed (/ is busy, e.g. HmiMain3D still maps the deleted plugin .so); run 'systemctl reboot' to unload the plugin and return / to read-only." >&2
    fi
    return 0
}
cleanup_ro() {
    if [ "$REMOUNTED_RW" -eq 1 ] && [ "$DRY_RUN" -eq 0 ]; then
        REMOUNTED_RW=0
        remount_root_ro
    fi
}
trap cleanup_ro EXIT INT TERM

if [ "$NO_REMOUNT" -eq 0 ] && [ "$IS_LIVE_ROOT" -eq 1 ]; then
    log_act "mount -o remount,rw /"
    if [ "$DRY_RUN" -eq 0 ]; then
        mount -o remount,rw /
        REMOUNTED_RW=1
    fi
fi

if [ ! -f "$MANIFEST" ]; then
    log_act "no install manifest at $MANIFEST; performing standard cleanup"
    for p in "$R/opt/carplay" "$R/opt/hmi/data/ro/Plugins/EntryCarPlay"; do
        if [ -e "$p" ]; then
            log_act "rm -rf $p"
            [ "$DRY_RUN" -eq 1 ] || rm -rf "$p"
        fi
    done
    if [ -e "$R/$UDEV_RULE_REL" ]; then
        log_act "rm -f $R/$UDEV_RULE_REL"
        [ "$DRY_RUN" -eq 1 ] || rm -f "$R/$UDEV_RULE_REL"
        UDEV_RULE_REMOVED=1
    fi
    for p in "$R/etc/systemd/system/entry-carplay.service" "$R"/etc/systemd/system/*.wants/entry-carplay.service; do
        if [ -e "$p" ] || [ -L "$p" ]; then
            log_act "rm -f $p"
            [ "$DRY_RUN" -eq 1 ] || rm -f "$p"
        fi
    done
    if [ "$KEEP_DATA" -eq 0 ] && [ -e "$R/var/local/data/CarPlay" ]; then
        log_act "rm -rf $R/var/local/data/CarPlay"
        [ "$DRY_RUN" -eq 1 ] || rm -rf "$R/var/local/data/CarPlay"
    fi
else
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        action=${line%% *}
        rest=${line#* }
        case "$action" in
            REMOVE)
                rel=$rest
                target="$R/$rel"
                if [ "$KEEP_DATA" -eq 1 ]; then
                    case "$rel" in
                        var/local/data/CarPlay/*)
                            log_act "keep data file $target (--keep-data)"
                            continue ;;
                    esac
                fi
                if [ -e "$target" ] || [ -L "$target" ]; then
                    log_act "rm -f $target"
                    [ "$DRY_RUN" -eq 1 ] || rm -f "$target"
                    if [ "$rel" = "$UDEV_RULE_REL" ]; then
                        UDEV_RULE_REMOVED=1
                    fi
                fi
                ;;
            RESTORE)
                mode=${rest%% *}
                rel=${rest#* }
                target="$R/$rel"
                src="$FILES_DIR/$rel"
                if [ ! -e "$src" ] && [ ! -L "$src" ]; then
                    echo "uninstall.sh: missing backup file $src" >&2
                    exit 1
                fi
                log_act "restore $src -> $target (mode $mode)"
                if [ "$DRY_RUN" -eq 0 ]; then
                    mkdir -p "${target%/*}"
                    rm -f "$target"
                    cp -p "$src" "$target"
                    chmod "$mode" "$target"
                fi
                ;;
            *)
                echo "uninstall.sh: malformed manifest line: $line" >&2
                exit 1 ;;
        esac
    done < "$MANIFEST"

    if [ -f "$DIRS_LOG" ]; then
        # Reverse order without relying on GNU tac
        rev_list=""
        while IFS= read -r d; do
            [ -n "$d" ] || continue
            rev_list="$d
$rev_list"
        done < "$DIRS_LOG"
        printf '%s' "$rev_list" | while IFS= read -r d; do
            [ -n "$d" ] || continue
            target="$R/$d"
            if [ "$KEEP_DATA" -eq 1 ] && [ "$d" = "var/local/data/CarPlay" ]; then
                continue
            fi
            if [ -d "$target" ]; then
                log_act "rmdir (if empty) $target"
                if [ "$DRY_RUN" -eq 0 ]; then
                    rmdir "$target" 2>/dev/null || true
                fi
            fi
        done
    fi

    remove_runtime_data_files

    log_act "remove backup directory $BACKUP_DIR"
    if [ "$DRY_RUN" -eq 0 ]; then
        rm -rf "$BACKUP_DIR"
        if [ "$KEEP_DATA" -eq 0 ] && [ -d "$DATA_DIR" ]; then
            rmdir "$DATA_DIR" 2>/dev/null || true
        fi
    fi
fi

# The hold flag only exists while carplayd runs a wired session (tmpfs; gone after reboot).
if [ -e "$USBCFG_HOLD_FLAG" ]; then
    log_act "rm -f $USBCFG_HOLD_FLAG"
    [ "$DRY_RUN" -eq 1 ] || rm -f "$USBCFG_HOLD_FLAG"
fi
# alpha.10 USB ownership flag (udev 0600 root:root rule for new Apple USB nodes).
if [ -e "$USB_OWN_FLAG" ]; then
    log_act "rm -f $USB_OWN_FLAG"
    [ "$DRY_RUN" -eq 1 ] || rm -f "$USB_OWN_FLAG"
fi

# Wired CarPlay netfilter hole: carplayd removes its ENTRYCARPLAY_IN/OUT chains (and the single
# jump to each from INPUT/OUTPUT) on exit; this covers a crash. Only our chains are touched, BMW
# chains and policies never. Live root only (CARPLAY_IP6TABLES / CARPLAY_IPTABLES select a binary
# explicitly, e.g. a fake for tests). Netfilter rules are not persistent across reboots anyway.
FW_BINS=""
if [ -n "${CARPLAY_IP6TABLES:-}${CARPLAY_IPTABLES:-}" ]; then
    FW_BINS="${CARPLAY_IP6TABLES:-} ${CARPLAY_IPTABLES:-}"
elif [ "$IS_LIVE_ROOT" -eq 1 ]; then
    for _fw_name in ip6tables iptables; do
        for _fw_dir in /usr/sbin /sbin /usr/bin; do
            if [ -x "$_fw_dir/$_fw_name" ]; then
                FW_BINS="$FW_BINS $_fw_dir/$_fw_name"
                break
            fi
        done
    done
fi
fw_cleanup_one() {
    _fwb=$1
    [ -n "$_fwb" ] && [ -x "$_fwb" ] || return 0
    if ! "$_fwb" -S 2>/dev/null | grep -Eq -- '^-N ENTRYCARPLAY_(IN|OUT|WIN|WOUT|TOUCH)$'; then
        log_act "$_fwb: no ENTRYCARPLAY_IN/OUT/WIN/WOUT/TOUCH chains"
        return 0
    fi
    for _fw_pair in INPUT:ENTRYCARPLAY_IN OUTPUT:ENTRYCARPLAY_OUT INPUT:ENTRYCARPLAY_WIN OUTPUT:ENTRYCARPLAY_WOUT INPUT:ENTRYCARPLAY_TOUCH; do
        _fw_base=${_fw_pair%%:*}
        _fw_chain=${_fw_pair#*:}
        _fw_n=0
        while [ "$_fw_n" -lt 8 ]; do
            log_act "$_fwb -D $_fw_base -j $_fw_chain"
            [ "$DRY_RUN" -eq 0 ] || break
            "$_fwb" -D "$_fw_base" -j "$_fw_chain" 2>/dev/null || break
            _fw_n=$((_fw_n + 1))
        done
    done
    for _fw_chain in ENTRYCARPLAY_IN ENTRYCARPLAY_OUT ENTRYCARPLAY_WIN ENTRYCARPLAY_WOUT ENTRYCARPLAY_TOUCH; do
        log_act "$_fwb -F $_fw_chain; $_fwb -X $_fw_chain"
        if [ "$DRY_RUN" -eq 0 ]; then
            "$_fwb" -F "$_fw_chain" 2>/dev/null || true
            "$_fwb" -X "$_fw_chain" 2>/dev/null ||
                echo "uninstall.sh: WARNING: $_fwb -X $_fw_chain failed; reboot clears it" >&2
        fi
    done
}
for _fwb in $FW_BINS; do
    fw_cleanup_one "$_fwb"
done

if [ "$UDEV_RULE_REMOVED" -eq 1 ]; then
    if [ "$IS_LIVE_ROOT" -eq 1 ]; then
        log_act "udevadm control --reload-rules (non-fatal)"
        if [ "$DRY_RUN" -eq 0 ]; then
            if command -v udevadm >/dev/null 2>&1; then
                udevadm control --reload-rules 2>/dev/null || udevadm control --reload 2>/dev/null ||
                    echo "uninstall.sh: WARNING: udevadm control --reload-rules failed; reboot to unload the rule" >&2
            else
                echo "uninstall.sh: WARNING: udevadm not found; reboot to unload the rule" >&2
            fi
        fi
    else
        log_act "skip udevadm reload (root=$ROOT is not the live system)"
    fi
fi

if [ "$NO_REMOUNT" -eq 0 ] && [ "$IS_LIVE_ROOT" -eq 1 ]; then
    log_act "sync && mount -o remount,ro /"
    if [ "$DRY_RUN" -eq 0 ]; then
        REMOUNTED_RW=0
        remount_root_ro
    fi
fi

log_act "done (root=$ROOT)"
