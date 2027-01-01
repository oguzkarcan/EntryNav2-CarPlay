# The only part that changes the head unit. It runs without the computer: launch.sh starts it, the
# app reads log, state and exit. Everything is inside functions and the call is the last line, so an
# incomplete copy of this file does nothing.

# The end of the SSH connection must not stop the job. BusyBox sh switches the hang-up signal on again
# when it starts, even if its parent ignores it, so every new sh has to ignore it by itself.
trap '' HUP INT TERM

run_script() {
    sh -c 'trap "" HUP; script=$1; shift; . "$script"' "$1" "$@"
}

# Settings and pairings. Logs and crash markers are not here: an old one must not come back.
SETTINGS="carplay.conf carplay.conf.bak usb autostart entry-direct vehicle identity.bin
controllers.bin accessory_ltpk.key controller_pairings.tsv lockdown_pairings.bin keep_logs
wireless_dongle car_speakers role_swap.disabled kombi-off cluster_map enable-home-bar update-pubkey.hex
fast_restart.disabled app.disable killswitch oem_icon.png"

ROLL=$JOB/rollback
ROLL_LIST=$JOB/rollback.list
KEPT=$JOB/settings

finish() {
    trap - EXIT
    echo "$2" > "$JOB/state"
    sync
    echo "$1" > "$JOB/exit.tmp"
    mv "$JOB/exit.tmp" "$JOB/exit"
    rm -rf "$R/tmp/carplay-installer.lock"
    exit "$1"
}

step() {
    echo "@@step $1 $2"
}

# Private copies (pairings) do not stay in /tmp longer than needed.
drop_copies() {
    rm -rf "$R/tmp/carplay-installer/rollback" "$R/tmp/carplay-installer/settings"
}

snapshot_settings() {
    (umask 077; mkdir "$KEPT") || return 1
    for n in $SETTINGS; do
        [ -f "$DATA/$n" ] || continue
        cp -p "$DATA/$n" "$KEPT/$n" || return 1
    done
    return 0
}

# uninstall.sh can put an old carplay.conf back, also with --keep-data (RESTORE lines).
restore_settings() {
    rs=0
    for n in $SETTINGS; do
        [ -f "$KEPT/$n" ] || continue
        same "$KEPT/$n" "$DATA/$n" && continue
        mkdir -p "$DATA"
        if cp -p "$KEPT/$n" "$DATA/.$n.restore" && mv -f "$DATA/.$n.restore" "$DATA/$n"; then
            echo "setting restored: $n"
        else
            echo "ERROR: could not restore the setting $n"
            rs=1
        fi
    done
    return $rs
}

roll_paths() {
    echo "$OPT_REL"
    echo "$PLUGIN_REL"
    echo "$SERVICE_REL"
    echo "$UDEV_REL"
    echo "$DATA_REL/.install-backup"
    for l in "$R"/etc/systemd/system/*.wants/entry-carplay.service; do
        [ -L "$l" ] && echo "${l#"$R"/}"
    done
    return 0
}

# Removes one of the paths above. The names are written out, so nothing else can ever be removed.
remove_ours() {
    case "$1" in
        opt/carplay)
            rm -rf "$R/opt/carplay" ;;
        opt/hmi/data/ro/Plugins/EntryCarPlay)
            rm -rf "$R/opt/hmi/data/ro/Plugins/EntryCarPlay" ;;
        var/local/data/CarPlay/.install-backup)
            rm -rf "$R/var/local/data/CarPlay/.install-backup" ;;
        etc/systemd/system/entry-carplay.service)
            rm -f "$R/etc/systemd/system/entry-carplay.service" ;;
        etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules)
            rm -f "$R/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules" ;;
        etc/systemd/system/*.wants/entry-carplay.service)
            rm -f "$R/$1" ;;
        *)
            return 1 ;;
    esac
}

exists() {
    [ -e "$1" ] || [ -L "$1" ]
}

save_rollback() {
    (umask 077; mkdir "$ROLL") || return 1
    : > "$ROLL_LIST"
    for p in $(roll_paths); do
        if exists "$R/$p"; then
            mkdir -p "$ROLL/${p%/*}" || return 1
            cp -pPR "$R/$p" "$ROLL/$p" || return 1
            echo "had $p" >> "$ROLL_LIST"
        else
            echo "new $p" >> "$ROLL_LIST"
        fi
    done
    return 0
}

# Same files with the same content.
same_tree() {
    if [ -L "$1" ]; then
        [ -L "$2" ]
        return
    fi
    if [ ! -d "$1" ]; then
        same "$1" "$2"
        return
    fi
    [ -d "$2" ] || return 1
    (cd "$1" && find . | sort) > "$JOB/tree1" || return 1
    (cd "$2" && find . | sort) > "$JOB/tree2" || return 1
    same "$JOB/tree1" "$JOB/tree2" || return 1
    while IFS= read -r f; do
        [ -f "$1/$f" ] || continue
        same "$1/$f" "$2/$f" || return 1
    done < "$JOB/tree1"
    return 0
}

path_is_as_before() {
    if [ "$1" = had ]; then
        same_tree "$ROLL/$2" "$R/$2"
    else
        ! exists "$R/$2"
    fi
}

is_as_before() {
    while read -r kind p; do
        path_is_as_before "$kind" "$p" || return 1
    done < "$ROLL_LIST"
    return 0
}

MARK=""
WENT_BACK=0
go_back() {
    mount -o remount,rw / || echo "WARNING: could not make / writable"
    while read -r kind p; do
        path_is_as_before "$kind" "$p" && continue
        # Remove first: iDrive can have the plugin open, so its file must not be written over.
        remove_ours "$p" || continue
        if [ "$kind" = had ]; then
            mkdir -p "$R/${p%/*}"
            cp -pPR "$ROLL/$p" "$R/$p" || echo "ERROR: could not put back $p"
        fi
    done < "$ROLL_LIST"
    sync
    WENT_BACK=1
    if ! mount -o remount,ro /; then
        echo "WARNING: / stays writable until the restart"
        MARK=_writable
    fi
    if command -v udevadm >/dev/null 2>&1; then
        udevadm control --reload-rules 2>/dev/null || :
    fi
}

# After a way back: is / still writable? iDrive can keep a removed plugin mapped, and then the
# remount fails until the restart. The app has to tell the user to restart before driving.
# go_back has asked already; without it (uninstall.sh removed a first installation) ask here.
check_writable() {
    if [ "$WENT_BACK" = 1 ] || mount -o remount,ro / 2>/dev/null; then
        return 0
    fi
    echo "WARNING: / stays writable until the restart"
    MARK=_writable
}

# Something went wrong after the copies were made: bring the unit back to where it was.
undo() {
    echo "ERROR: $1"
    step restore running
    if is_as_before && restore_settings; then
        echo "nothing was changed"
        drop_copies
        finish 1 unchanged
    fi
    if [ "$HAD_INSTALL" = 0 ] && [ -f "$BACKUP/manifest.txt" ]; then
        echo "removing the incomplete installation"
        run_script "$STAGE/deploy/uninstall.sh" --keep-data
    fi
    is_as_before || go_back
    if restore_settings && is_as_before; then
        drop_copies
        check_writable
        if [ "$HAD_INSTALL" = 1 ]; then
            echo "the previous version is back"
            finish 1 "rolled_back$MARK"
        fi
        echo "the incomplete installation was removed"
        finish 1 "not_installed$MARK"
    fi
    echo "ERROR: the previous state could not be restored completely; copies are in $JOB"
    finish 1 partial
}

check_file() {
    if ! same "$1" "$2"; then
        echo "ERROR: not the same as in the package: $2"
        VERIFY=1
    fi
}

verify_install() {
    VERIFY=0
    root=$STAGE/install-root
    check_file "$root/$OPT_REL/carplayd" "$R/$OPT_REL/carplayd"
    if [ -f "$root/$OPT_REL/THIRD_PARTY_NOTICES.md" ]; then
        check_file "$root/$OPT_REL/THIRD_PARTY_NOTICES.md" "$R/$OPT_REL/THIRD_PARTY_NOTICES.md"
    fi
    for f in "$root/$PLUGIN_REL"/*; do
        [ -f "$f" ] && check_file "$f" "$R/$PLUGIN_REL/${f##*/}"
    done
    if [ -d "$R/etc/systemd/system" ]; then
        check_file "$STAGE/deploy/entry-carplay.service" "$R/$SERVICE_REL"
    fi
    check_file "$STAGE/deploy/${UDEV_REL##*/}" "$R/$UDEV_REL"
    check_file "$STAGE/deploy/uninstall.sh" "$BACKUP/uninstall.sh"
    [ -x "$R/$OPT_REL/carplayd" ] || VERIFY=1
    [ -f "$BACKUP/manifest.txt" ] || VERIFY=1
    for n in $SETTINGS; do
        [ -f "$KEPT/$n" ] && [ ! -f "$DATA/$n" ] && VERIFY=1
    done
    if [ -f "$KEPT/carplay.conf" ]; then
        check_file "$KEPT/carplay.conf" "$DATA/carplay.conf"
    fi
    return $VERIFY
}

prepare() {
    step backup running
    HAD_INSTALL=0
    have_install && HAD_INSTALL=1
    if ! cp "$(pick_uninstaller)" "$JOB/uninstall.sh" || ! snapshot_settings || ! save_rollback; then
        echo "ERROR: could not copy the current files to /tmp; nothing was changed"
        drop_copies
        finish 1 unchanged
    fi
    step backup done
}

do_install() {
    prepare
    step install running
    if [ "$HAD_INSTALL" = 1 ]; then
        run_script "$JOB/uninstall.sh" --keep-data || undo "removing the old version failed"
    fi
    restore_settings || undo "the settings could not be restored"
    if [ -f "$DATA/carplay.conf" ]; then
        run_script "$STAGE/deploy/install.sh" --stage "$STAGE/install-root" --mode safe --keep-config ||
            undo "install.sh failed"
    else
        run_script "$STAGE/deploy/install.sh" --stage "$STAGE/install-root" --mode safe ||
            undo "install.sh failed"
    fi
    step install done
    step restore running
    restore_settings || undo "the settings could not be restored"
    step restore done
    step verify running
    verify_install || undo "the installed files are not correct"
    # An interrupted USB update must not continue over this installation.
    rm -f "$DATA/update-pending"
    drop_copies
    step verify done
    echo "installation finished"
    finish 0 installed
}

do_uninstall() {
    prepare
    step install running
    if [ "$1" = 1 ]; then
        run_script "$JOB/uninstall.sh" --keep-data || undo "uninstall.sh failed"
        restore_settings || undo "the settings could not be restored"
    else
        run_script "$JOB/uninstall.sh" || undo "uninstall.sh failed"
    fi
    step install done
    drop_copies
    echo "CarPlay was removed"
    finish 0 removed
}

main() {
    trap 'finish 1 unknown' EXIT
    case "$1" in
        install) do_install ;;
        uninstall) do_uninstall "$2" ;;
    esac
}

main "$@"
