#!/bin/sh
# Host CI test for probe and deployment scripts (`car_visit.sh`, `bt_probe.sh`,
# `usb_probe.sh`, `usb_revert_probe.sh`, `install.sh`, `uninstall.sh`) using a fake root and
# stubbed tools.
# Runs completely unprivileged without touching host system files.

set -eu

SCRIPT_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH='' cd -- "$SCRIPT_DIR/../.." && pwd)
cd "$REPO_ROOT"

TMP_BASE=$(mktemp -d)
cleanup() {
    rm -rf "$TMP_BASE"
}
trap cleanup EXIT INT TERM

FAKE_ROOT="$TMP_BASE/fake_root"
STUB_BIN="$TMP_BASE/stub_bin"
OUT_DIR="$TMP_BASE/visit_out"
STAGE_DIR="$TMP_BASE/stage"

mkdir -p "$STUB_BIN" "$OUT_DIR"

# ---- 0. Lint: every shipped shell script must parse (sh -n); shellcheck when installed ----
for f in scripts/probe/*.sh scripts/deploy/*.sh scripts/ci/*.sh; do
    if ! sh -n "$f"; then
        echo "FAIL: sh -n $f" >&2
        exit 1
    fi
done
if command -v shellcheck >/dev/null 2>&1; then
    shellcheck -s sh -S error scripts/probe/*.sh scripts/deploy/*.sh
fi
# The revert probe must stay signal-safe on the car: no SIGKILL, no writes outside its output dir.
if grep -nE 'kill[[:space:]]+-(9|KILL)' scripts/probe/usb_revert_probe.sh; then
    echo "FAIL: usb_revert_probe.sh uses SIGKILL" >&2
    exit 1
fi
if grep -nE '>[[:space:]]*"?\$R?/?(sys|proc|dev)/' scripts/probe/usb_revert_probe.sh; then
    echo "FAIL: usb_revert_probe.sh redirects into /sys, /proc or /dev" >&2
    exit 1
fi

# ---- 1. Build realistic HU_ENTRYNAV2 fake root ----
mkdir -p \
    "$FAKE_ROOT/etc/dbus-1/system.d" \
    "$FAKE_ROOT/etc/wayland" \
    "$FAKE_ROOT/etc/layermanager" \
    "$FAKE_ROOT/etc/systemd/system" \
    "$FAKE_ROOT/lib/modules/3.12.25-FR21.0/kernel/drivers/net/usb" \
    "$FAKE_ROOT/usr/lib" \
    "$FAKE_ROOT/usr/local/lib" \
    "$FAKE_ROOT/usr/local/bin" \
    "$FAKE_ROOT/usr/sbin" \
    "$FAKE_ROOT/opt/app/usr/BTMedia/evolution/stack/lib" \
    "$FAKE_ROOT/opt/app/usr/BTMedia/evolution/stack/etc" \
    "$FAKE_ROOT/opt/app/usr/MediaPlayer/bin" \
    "$FAKE_ROOT/opt/hmi/lib" \
    "$FAKE_ROOT/opt/hmi/data/ro/Plugins/ExistingBmwPlugin" \
    "$FAKE_ROOT/var/run/hostapd" \
    "$FAKE_ROOT/var/local/data" \
    "$FAKE_ROOT/tmp/wland" \
    "$FAKE_ROOT/run/system/0" \
    "$FAKE_ROOT/dev/bus/usb/001" \
    "$FAKE_ROOT/dev/net" \
    "$FAKE_ROOT/proc/101/fd" \
    "$FAKE_ROOT/proc/102/fd" \
    "$FAKE_ROOT/proc/103/fd" \
    "$FAKE_ROOT/proc/101/net" \
    "$FAKE_ROOT/proc/102/net" \
    "$FAKE_ROOT/proc/103/net" \
    "$FAKE_ROOT/proc/104/fd" \
    "$FAKE_ROOT/proc/104/net" \
    "$FAKE_ROOT/proc/105/fd" \
    "$FAKE_ROOT/etc/udev/rules.d" \
    "$FAKE_ROOT/var/local/data/ResetMgr/CoreDump/17" \
    "$FAKE_ROOT/tmp/Mediaplayer" \
    "$FAKE_ROOT/var/local/data/MediaPlayer" \
    "$FAKE_ROOT/proc/sys/net/ipv6/conf/all" \
    "$FAKE_ROOT/proc/sys/net/ipv6/conf/default" \
    "$FAKE_ROOT/proc/sys/net/ipv6/conf/wlan0" \
    "$FAKE_ROOT/proc/asound" \
    "$FAKE_ROOT/proc/net" \
    "$FAKE_ROOT/sys/bus/usb/devices/1-1" \
    "$FAKE_ROOT/sys/bus/usb/devices/1-1:1.0" \
    "$FAKE_ROOT/sys/bus/i2c/devices/0-0021" \
    "$FAKE_ROOT/sys/bus/i2c/devices/1-0020" \
    "$FAKE_ROOT/sys/class/net/wlan0" \
    "$FAKE_ROOT/sys/class/udc/48890000.usb"

printf '202402191339\n' > "$FAKE_ROOT/etc/version"
printf 'genivi-flip-renderorder = 1\n' > "$FAKE_ROOT/etc/wayland/compositor.conf"
printf 'genivi-flip-renderorder=1\n' > "$FAKE_ROOT/etc/layermanager/compositor.conf"
printf 'pcm.carplay_alt { type dshare }\npcm.mic1 { type dsnoop }\n' > "$FAKE_ROOT/etc/asound.conf"
printf '0 - dra7-entryevo\n' > "$FAKE_ROOT/proc/asound/cards"
printf '00-00: raw_tdm_dirana-0\n' > "$FAKE_ROOT/proc/asound/pcm"
printf 'wl18xx 12345 0 - Live 0xbf000000\nwlcore 54321 1 wl18xx, Live 0xbf010000\n' > "$FAKE_ROOT/proc/modules"
printf '1234.56 2000.00\n' > "$FAKE_ROOT/proc/uptime"
printf 'console=ttyO0,115200n8\n' > "$FAKE_ROOT/proc/cmdline"
printf '/dev/root / ext4 ro,relatime 0 0\nnone /var/local ext4 rw,noexec 0 0\n' > "$FAKE_ROOT/proc/mounts"
printf '0\n' > "$FAKE_ROOT/proc/sys/net/ipv6/conf/all/disable_ipv6"
printf '0\n' > "$FAKE_ROOT/proc/sys/net/ipv6/conf/default/disable_ipv6"
printf '0\n' > "$FAKE_ROOT/proc/sys/net/ipv6/conf/wlan0/disable_ipv6"
printf 'fe80000000000000020000fffe000001 05 40 20 80 wlan0\n' > "$FAKE_ROOT/proc/net/if_inet6"
printf 'wlan0: 0 0 0 0\n' > "$FAKE_ROOT/proc/net/dev"
printf '1234-5678\n' > "$FAKE_ROOT/opt/app/usr/BTMedia/evolution/stack/lib/libevo_btappl.so"
printf '<configuration><name>"supported_services"</name><id>0x01</id><instance>0x01</instance><value>0x00000000decafadedecadeafdecacaff</value></configuration>\n' \
    > "$FAKE_ROOT/opt/app/usr/BTMedia/evolution/stack/etc/evo_config.xml"
printf '76543000-76544000 r-xp 00000000 b3:02 123 /opt/app/usr/BTMedia/evolution/stack/lib/libevo_btappl.so\n' \
    > "$FAKE_ROOT/proc/101/maps"
printf 'BTMedia\n' > "$FAKE_ROOT/proc/101/comm"
printf 'BTMedia\0--daemon\0' > "$FAKE_ROOT/proc/101/cmdline"
printf 'Uid:\t0\t0\t0\t0\n' > "$FAKE_ROOT/proc/101/status"
ln -s /dev/bus/usb/001/002 "$FAKE_ROOT/proc/101/fd/10"
printf 'CARPLAY\n' > "$FAKE_ROOT/proc/102/comm"
printf '/usr/local/bin/CARPLAY\0' > "$FAKE_ROOT/proc/102/cmdline"
printf 'Name:\tCARPLAY\nUid:\t1000\t1000\t1000\t1000\n' > "$FAKE_ROOT/proc/102/status"
printf 'PATH=/usr/bin\0CARPLAY_SECRET_TOKEN=TOPSECRETVALUE999\0' > "$FAKE_ROOT/proc/102/environ"
printf '00010000-00020000 r-xp 00000000 00:00 0 /opt/app/usr/MediaPlayer/bin/CARPLAY\n' > "$FAKE_ROOT/proc/102/maps"
printf 'Num RefCount Protocol Flags Type St Inode Path\n00000000: 00000002 00000000 00010000 0001 01 12345 /run/vmost_sockstream\n' > "$FAKE_ROOT/proc/102/net/unix"
ln -s /dev/i2c-0 "$FAKE_ROOT/proc/102/fd/7"
printf 'DDPServer\n' > "$FAKE_ROOT/proc/103/comm"
printf '/usr/local/bin/DDPServer\0' > "$FAKE_ROOT/proc/103/cmdline"
printf 'Name:\tDDPServer\nUid:\t1001\t1001\t1001\t1001\n' > "$FAKE_ROOT/proc/103/status"
printf 'API_KEY=DO_NOT_LEAK\0LANG=C\0' > "$FAKE_ROOT/proc/103/environ"
printf '00030000-00040000 r-xp 00000000 00:00 0 /usr/local/bin/DDPServer\n' > "$FAKE_ROOT/proc/103/maps"
printf 'Num RefCount Protocol Flags Type St Inode Path\n00000000: 00000002 00000000 00010000 0001 01 22222 /run/ddp_sock\n' > "$FAKE_ROOT/proc/103/net/unix"
ln -s /dev/i2c-0 "$FAKE_ROOT/proc/103/fd/40"
printf '[Unit]\nDescription=CARPLAY\n[Service]\nUser=carplay\nExecStart=/usr/local/bin/CARPLAY\n' > "$FAKE_ROOT/etc/systemd/system/CARPLAY.service"
printf '393.76 DDPS NmeIAP2Link OnNowPlayingUpdate\n' > "$FAKE_ROOT/tmp/Mediaplayer/103_DDPS_1.txt"
printf '400.10 USBC USB connected iPod\n' > "$FAKE_ROOT/tmp/Mediaplayer/104_USBC_1.txt"
printf 'sh\n' > "$FAKE_ROOT/proc/104/comm"
printf 'sh\0-c\0sh /tmp/car_visit.sh --native --watch 20\0' > "$FAKE_ROOT/proc/104/cmdline"
printf 'Name:\tsh\nUid:\t0\t0\t0\t0\n' > "$FAKE_ROOT/proc/104/status"
printf 'va_API_APPLE_AUTH_CHIP_ON_OFF=1\n' > "$FAKE_ROOT/tmp/hmi_coding_dump.txt"
printf 'vmostAuxInUSB\n' > "$FAKE_ROOT/proc/105/comm"
printf '/usr/local/bin/vmostAuxInUSB\0-i\00012\0' > "$FAKE_ROOT/proc/105/cmdline"
printf 'Name:\tvmostAuxInUSB\nState:\tS (sleeping)\nPPid:\t1\n' > "$FAKE_ROOT/proc/105/status"
printf 'FAKE_ELF use iap bConfigurationValue /dev/bus/usb\n' > "$FAKE_ROOT/proc/105/exe"
ln -s /dev/bus/usb/001/002 "$FAKE_ROOT/proc/105/fd/9"
printf 'SUBSYSTEM=="usb", ATTR{idVendor}=="05ac", ATTR{bConfigurationValue}="2"\n' \
    > "$FAKE_ROOT/etc/udev/rules.d/90-fake-apple.rules"
printf 'slot-metadata\n' > "$FAKE_ROOT/var/local/data/ResetMgr/CoreDump/17/reason"
mkdir -p "$FAKE_ROOT/usr/local/lib/cinemo/cinemo"
printf 'FAKE bConfigurationValue\n' > "$FAKE_ROOT/usr/local/lib/cinemo/cinemo/libcinemo_iap2.so"

printf '05ac\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/idVendor"
printf '12a8\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/idProduct"
printf '1\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/busnum"
printf '2\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/devnum"
printf '4\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/bConfigurationValue"
printf '4\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/bNumConfigurations"
printf '00\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/bDeviceClass"
printf '00\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/bDeviceSubClass"
printf '00\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/bDeviceProtocol"
printf '480\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/speed"
printf 'removable\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/removable"
printf 'Apple Inc.\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/manufacturer"
printf 'iPhone\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/product"
printf 'FAKE1234\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1/serial"
printf '01\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1:1.0/bInterfaceNumber"
printf '00\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1:1.0/bAlternateSetting"
printf 'ff\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1:1.0/bInterfaceClass"
printf 'fe\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1:1.0/bInterfaceSubClass"
printf '02\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1:1.0/bInterfaceProtocol"
printf '02\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1:1.0/bNumEndpoints"
printf 'usbmux\n' > "$FAKE_ROOT/sys/bus/usb/devices/1-1:1.0/interface"

printf 'adv7182\n' > "$FAKE_ROOT/sys/bus/i2c/devices/0-0021/name"
printf 'i2c:adv7182\n' > "$FAKE_ROOT/sys/bus/i2c/devices/0-0021/modalias"
printf 'tca6416\n' > "$FAKE_ROOT/sys/bus/i2c/devices/1-0020/name"
printf 'i2c:tca6416\n' > "$FAKE_ROOT/sys/bus/i2c/devices/1-0020/modalias"

printf 'interface=wlan0\nssid=BMW-CarPlay\nchannel=36\nwpa_passphrase=SUPERSECRET\n' > "$FAKE_ROOT/tmp/wland/ap.conf"
: > "$FAKE_ROOT/dev/i2c-0"
: > "$FAKE_ROOT/dev/i2c-1"
: > "$FAKE_ROOT/dev/net/tun"
: > "$FAKE_ROOT/dev/bus/usb/001/002"
: > "$FAKE_ROOT/usr/local/bin/mdnsd"
: > "$FAKE_ROOT/usr/local/lib/libdns_sd.so.0"
: > "$FAKE_ROOT/usr/local/lib/libvmostclient.so.1"
: > "$FAKE_ROOT/opt/hmi/lib/libAppFramework.A.so"
: > "$FAKE_ROOT/opt/hmi/lib/libhmicoding.so"
: > "$FAKE_ROOT/opt/app/usr/MediaPlayer/bin/CARPLAY"

# ---- 2. Create stubbed commands in STUB_BIN ----
cat > "$STUB_BIN/uname" <<'EOF'
#!/bin/sh
echo "Linux xse-j6-apn-entryevo 3.12.25-FR21.0 #1 SMP PREEMPT armv7l GNU/Linux"
EOF
cat > "$STUB_BIN/iw" <<'EOF'
#!/bin/sh
echo "phy#0 Interface wlan0 type AP channel 36 (5180 MHz)"
EOF
cat > "$STUB_BIN/vmostctl" <<'EOF'
#!/bin/sh
echo "FBlock 0xA0 Inst 0x01; FBlock 0xE5 Inst 0x01"
EOF
cat > "$STUB_BIN/dns-sd" <<'EOF'
#!/bin/sh
echo "Browsing for _airplay._tcp.local."
EOF
cat > "$STUB_BIN/LayerManagerControl" <<'EOF'
#!/bin/sh
case "$*" in
    *"get screen 0"*) echo "screen 0 (0x0) resolution: x=800, y=480" ;;
    *) echo "layer 0x80000000" ;;
esac
EOF
cat > "$STUB_BIN/dbus-send" <<'EOF'
#!/bin/sh
echo 'string "org.alps.evolution"'
EOF
cat > "$STUB_BIN/readelf" <<'EOF'
#!/bin/sh
echo "  10: 00010000 15032 OBJECT GLOBAL DEFAULT 10 app"
echo "  11: 00020000   480 OBJECT GLOBAL DEFAULT 10 spp_info"
echo "  12: 00030000    36 OBJECT GLOBAL DEFAULT 10 spp_connected"
echo "  99: 00040000   172 OBJECT GLOBAL DEFAULT 10 _ZTVN3bmw9PluginAppE"
echo "  50: 00001000    64 FUNC GLOBAL DEFAULT 10 DNSServiceRegister"
EOF
cat > "$STUB_BIN/fake-carplayd" <<'EOF'
#!/bin/sh
echo "@ok|libasound|libasound.so.2 (10/10 symbols)"
echo "@ok|alps|pid=101 slot=5"
echo "@ok|tap|/dev/net/tun openable"
echo "@info|mfi|disabled (default off)"
exit 0
EOF
cat > "$STUB_BIN/dmesg" <<'EOF'
#!/bin/sh
echo "[  279.449835] usb 1-1: use iap configuration"
EOF
cat > "$STUB_BIN/udevadm" <<EOF
#!/bin/sh
case "\$1" in
    --version) echo 204; exit 0 ;;
    monitor)
        echo \$\$ > "$TMP_BASE/udevadm_monitor.pid"
        echo "KERNEL[100.000000] change /devices/fake/usb1/1-1 (usb)"
        trap 'echo "udevadm stub: got INT" >> "$TMP_BASE/udevadm_signals.log"; exit 0' INT
        trap 'echo "udevadm stub: got TERM" >> "$TMP_BASE/udevadm_signals.log"; exit 0' TERM
        i=0
        while [ "\$i" -lt 600 ]; do sleep 0.1; i=\$((i + 1)); done
        exit 0 ;;
esac
exit 0
EOF
cat > "$STUB_BIN/i2cget" <<EOF
#!/bin/sh
echo "CALLED \$*" >> "$TMP_BASE/i2cget_calls.log"
echo "0x05"
EOF
cat > "$STUB_BIN/i2cset" <<EOF
#!/bin/sh
echo "CALLED \$*" >> "$TMP_BASE/i2cset_calls.log"
exit 99
EOF
chmod +x "$STUB_BIN"/*

# Record checksums of fake root before car_visit.sh to prove read-only behavior
BEFORE_HASH=$(find "$FAKE_ROOT" -type f -exec sha256sum {} + | sort | sha256sum)

# ---- 3. Run car_visit.sh against fake root ----
PATH="$STUB_BIN:$PATH" sh scripts/probe/car_visit.sh \
    --probe-root "$FAKE_ROOT" \
    --out-dir "$OUT_DIR" \
    --daemon "$STUB_BIN/fake-carplayd" \
    --timeout 2

AFTER_HASH=$(find "$FAKE_ROOT" -type f -exec sha256sum {} + | sort | sha256sum)
if [ "$BEFORE_HASH" != "$AFTER_HASH" ]; then
    echo "FAIL: car_visit.sh modified files inside PROBE_ROOT!" >&2
    exit 1
fi

TARBALL=$(find "$OUT_DIR" -maxdepth 1 -name 'carplay-visit-*.tar*' | head -n 1)
if [ -z "$TARBALL" ] || [ ! -s "$TARBALL" ]; then
    echo "FAIL: car_visit.sh did not produce a non-empty tarball" >&2
    exit 1
fi

UNPACK="$TMP_BASE/unpack"
mkdir -p "$UNPACK"
tar -xf "$TARBALL" -C "$UNPACK"
VISIT_DIR=$(find "$UNPACK" -mindepth 1 -maxdepth 1 -type d | head -n 1)
for f in MANIFEST.txt SUMMARY.txt bt_probe.txt usb_probe.txt wifi_wland.txt vmost_mdns.txt hmi_display_audio.txt system_mounts_init.txt i2c_mfi.txt compat.txt; do
    if [ ! -f "$VISIT_DIR/$f" ]; then
        echo "FAIL: tarball missing $f" >&2
        exit 1
    fi
done

# Check key summary & redaction invariants
if [ -e "$TMP_BASE/i2cget_calls.log" ] || [ -e "$TMP_BASE/i2cset_calls.log" ]; then
    echo "FAIL: default car_visit.sh invoked i2cget or i2cset!" >&2
    exit 1
fi
grep -q 'adv7182' "$VISIT_DIR/i2c_mfi.txt"
grep -q 'pid=102 comm=CARPLAY' "$VISIT_DIR/i2c_mfi.txt"
grep -q 'i2cget=' "$VISIT_DIR/i2c_mfi.txt"
grep -q 'va_API_APPLE_AUTH_CHIP_ON_OFF=1' "$VISIT_DIR/i2c_mfi.txt"
grep -q 'skipped (default read-only mode' "$VISIT_DIR/i2c_mfi.txt"
grep -q '05ac' "$VISIT_DIR/usb_probe.txt"
grep -q '15032' "$VISIT_DIR/bt_probe.txt"
grep -q 'wpa_passphrase=<REDACTED>' "$VISIT_DIR/wifi_wland.txt"
if grep -q 'SUPERSECRET' "$VISIT_DIR/wifi_wland.txt"; then
    echo "FAIL: wpa_passphrase leaked into wifi_wland.txt!" >&2
    exit 1
fi
grep -q '1.1 ALPS' "$VISIT_DIR/SUMMARY.txt"
grep -q '4.4 HMI Plugin ABI' "$VISIT_DIR/SUMMARY.txt"
grep -q '5.1 I2C buses' "$VISIT_DIR/SUMMARY.txt"
grep -q '5.2 /dev/i2c-\* FD owners' "$VISIT_DIR/SUMMARY.txt"
grep -q '5.3 i2c-tools & coding refs' "$VISIT_DIR/SUMMARY.txt"
grep -q '5.4 Optional CP version' "$VISIT_DIR/SUMMARY.txt"
grep -q '@ok|libasound|' "$VISIT_DIR/compat.txt"

# Explicit --mfi-read run invokes i2cget only when requested
OUT_DIR_MFI="$TMP_BASE/visit_out_mfi"
mkdir -p "$OUT_DIR_MFI"
PATH="$STUB_BIN:$PATH" sh scripts/probe/car_visit.sh \
    --probe-root "$FAKE_ROOT" \
    --out-dir "$OUT_DIR_MFI" \
    --daemon "$STUB_BIN/fake-carplayd" \
    --mfi-read \
    --no-tar \
    --timeout 2 >/dev/null
[ -s "$TMP_BASE/i2cget_calls.log" ]
if [ -e "$TMP_BASE/i2cset_calls.log" ]; then
    echo "FAIL: car_visit.sh --mfi-read invoked i2cset!" >&2
    exit 1
fi
VISIT_MFI_DIR=$(find "$OUT_DIR_MFI" -mindepth 1 -maxdepth 1 -type d | head -n 1)
grep -q 'bus=0 addr=0x10 reg=0x00: 0x05' "$VISIT_MFI_DIR/i2c_mfi.txt"

# Visit 2: car_visit.sh --native + standalone native_carplay_probe.sh --watch 2
OUT_DIR_NATIVE="$TMP_BASE/visit_out_native"
NATIVE_STAND_DIR="$TMP_BASE/native_stand"
mkdir -p "$OUT_DIR_NATIVE" "$NATIVE_STAND_DIR"
BEFORE_NATIVE_HASH=$(find "$FAKE_ROOT" -type f -exec sha256sum {} + | sort | sha256sum)
PATH="$STUB_BIN:$PATH" sh scripts/probe/car_visit.sh \
    --probe-root "$FAKE_ROOT" \
    --out-dir "$OUT_DIR_NATIVE" \
    --daemon "$STUB_BIN/fake-carplayd" \
    --native \
    --timeout 2 >/dev/null
PATH="$STUB_BIN:$PATH" sh scripts/probe/native_carplay_probe.sh \
    --probe-root "$FAKE_ROOT" \
    --out-dir "$NATIVE_STAND_DIR" \
    --timeout 2 \
    --watch 2 >/dev/null 2>&1
AFTER_NATIVE_HASH=$(find "$FAKE_ROOT" -type f -exec sha256sum {} + | sort | sha256sum)
if [ "$BEFORE_NATIVE_HASH" != "$AFTER_NATIVE_HASH" ]; then
    echo "FAIL: native_carplay_probe.sh or car_visit.sh --native modified files inside PROBE_ROOT!" >&2
    exit 1
fi

NAT_TAR=$(find "$OUT_DIR_NATIVE" -maxdepth 1 -name 'carplay-visit-*.tar*' | head -n 1)
[ -n "$NAT_TAR" ] && [ -s "$NAT_TAR" ]
UNPACK_NAT="$TMP_BASE/unpack_nat"
mkdir -p "$UNPACK_NAT"
tar -xf "$NAT_TAR" -C "$UNPACK_NAT"
NAT_VISIT_DIR=$(find "$UNPACK_NAT" -mindepth 1 -maxdepth 1 -type d | head -n 1)
[ -f "$NAT_VISIT_DIR/native_carplay.txt" ]
grep -q 'N.1 CARPLAY/DDPServer/MediaPlayer procs' "$NAT_VISIT_DIR/SUMMARY.txt"
! grep -E 'N\.2 .*:7:cmdline:' "$NAT_VISIT_DIR/SUMMARY.txt"
grep -qE 'N\.2 .*genivi-flip-renderorder|/etc/(wayland|layermanager)/compositor\.conf' "$NAT_VISIT_DIR/SUMMARY.txt"
grep -q 'comm=CARPLAY' "$NAT_VISIT_DIR/native_carplay.txt"
grep -q 'comm=DDPServer' "$NAT_VISIT_DIR/native_carplay.txt"
if grep -q 'comm=sh' "$NAT_VISIT_DIR/native_carplay.txt" || grep -q 'comm=sh ' "$NAT_VISIT_DIR/usb_probe.txt"; then
    echo "FAIL: wrapper sh process falsely matched as CARPLAY/MediaPlayer target!" >&2
    exit 1
fi
grep -q 'CARPLAY_SECRET_TOKEN=<REDACTED>' "$NAT_VISIT_DIR/native_carplay.txt"
grep -q 'API_KEY=<REDACTED>' "$NAT_VISIT_DIR/native_carplay.txt"
if grep -qE 'TOPSECRETVALUE999|DO_NOT_LEAK' "$NAT_VISIT_DIR/native_carplay.txt"; then
    echo "FAIL: secret leaked into native_carplay.txt!" >&2
    exit 1
fi
grep -q 'WATCH SAMPLE 1/1' "$NATIVE_STAND_DIR/native_carplay.txt"
grep -q '05ac' "$NATIVE_STAND_DIR/native_carplay.txt"
grep -q '104_USBC_1.txt' "$NATIVE_STAND_DIR/native_carplay.txt"

echo "[PASS] car_visit.sh + native_carplay_probe.sh (--native, --watch, redaction, read-only)"

# ---- 3b. usb_revert_probe.sh: static (read-only), capture with a simulated revert, stop file ----
REVERT_OUT="$TMP_BASE/revert_static"
# Visit 6 holder regression: carplayd holding /dev/bus/usb/003/106 among other processes,
# including one whose fd directory is unreadable/vanished.
mkdir -p "$FAKE_ROOT/proc/106/fd" "$FAKE_ROOT/proc/107"
printf 'carplayd\n' > "$FAKE_ROOT/proc/106/comm"
ln -s /dev/null "$FAKE_ROOT/proc/106/fd/0"
ln -s /dev/bus/usb/003/106 "$FAKE_ROOT/proc/106/fd/12"
printf 'bash\n' > "$FAKE_ROOT/proc/107/comm"
mkdir -p "$FAKE_ROOT/sys/kernel/debug/48890000.usb"
printf 'host\n' > "$FAKE_ROOT/sys/kernel/debug/48890000.usb/mode"
BEFORE_REVERT_HASH=$(find "$FAKE_ROOT" -type f -exec sha256sum {} + | sort | sha256sum)
PATH="$STUB_BIN:$PATH" sh scripts/probe/usb_revert_probe.sh --probe-root "$FAKE_ROOT" \
    --out-dir "$REVERT_OUT" --static-only --no-tar >/dev/null
AFTER_REVERT_HASH=$(find "$FAKE_ROOT" -type f -exec sha256sum {} + | sort | sha256sum)
if [ "$BEFORE_REVERT_HASH" != "$AFTER_REVERT_HASH" ]; then
    echo "FAIL: usb_revert_probe.sh --static-only modified files inside PROBE_ROOT!" >&2
    exit 1
fi
grep -q '90-fake-apple.rules' "$REVERT_OUT/static.txt"
grep -q 'ATTR{bConfigurationValue}="2"' "$REVERT_OUT/static.txt"
grep -q -- '--- pid 105 comm=vmostAuxInUSB' "$REVERT_OUT/static.txt"
grep -q 'cmdline: /usr/local/bin/vmostAuxInUSB -i 12' "$REVERT_OUT/static.txt"
grep -q "'bConfigurationValue': 1" "$REVERT_OUT/static.txt"
grep -q '^105:vmostAuxInUSB /dev/bus/usb/001/002' "$REVERT_OUT/static.txt"
grep -q '^101:BTMedia /dev/bus/usb/001/002' "$REVERT_OUT/static.txt"
grep -q '^106:carplayd /dev/bus/usb/003/106' "$REVERT_OUT/static.txt"
grep -q '^# fd links scanned: [1-9]' "$REVERT_OUT/static.txt"
if grep -q '^106:carplayd /dev/null' "$REVERT_OUT/static.txt"; then
    echo "FAIL: holders_scan reported a non-usb fd" >&2
    exit 1
fi
grep -q 'rule: MISSING (/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules)' "$REVERT_OUT/static.txt"
grep -q 'flag: absent (/run/entry-carplayd-usbcfg-hold)' "$REVERT_OUT/static.txt"
grep -q 'otg mode: host' "$REVERT_OUT/static.txt"
grep -q 'own flag: absent (/run/entry-carplayd-usbown)' "$REVERT_OUT/static.txt"
grep -q 'use iap configuration' "$REVERT_OUT/static.txt"
grep -q '/usr/local/lib/cinemo/cinemo/libcinemo_iap2.so size=.*bConfigurationValue.=1' "$REVERT_OUT/static.txt"
grep -q '/dev/bus/usb/001: ' "$REVERT_OUT/static.txt"
grep -q -- '--- /var/local/data/ResetMgr/CoreDump/17' "$REVERT_OUT/static.txt"
grep -q 'reason' "$REVERT_OUT/static.txt"
if grep -q 'slot-metadata' "$REVERT_OUT/static.txt"; then
    echo "FAIL: usb_revert_probe.sh read CoreDump slot contents" >&2
    exit 1
fi
[ ! -e "$REVERT_OUT/samples.txt" ]

# Capture: a copy of the fake root flips 1-1 from configuration 6 to 2 while the probe runs.
CAP_ROOT="$TMP_BASE/cap_root"
mkdir -p "$CAP_ROOT"
cp -a "$FAKE_ROOT/." "$CAP_ROOT/"
D11="$CAP_ROOT/sys/bus/usb/devices/1-1"
printf '6\n' > "$D11/bConfigurationValue"
mkdir -p "$D11/1-1:6.0" "$D11/1-1:6.3"
REVERT_CAP="$TMP_BASE/revert_cap"
REVERT_STOP="$TMP_BASE/revert.stop"
mkdir -p "$CAP_ROOT/run"
(
    sleep 1
    printf 'pid=106 test\n' > "$CAP_ROOT/run/entry-carplayd-usbcfg-hold"
    printf '2\n' > "$D11/bConfigurationValue"
    mkdir "$D11/1-1:2.0"
    rmdir "$D11/1-1:6.0" "$D11/1-1:6.3"
    sleep 1
    # alpha.11: the iPhone drops off the bus -> drops.txt captures the DDPS/USBC traces.
    mv "$D11" "$CAP_ROOT/sys/bus/usb/gone-1-1"
) &
FLIP_PID=$!
PATH="$STUB_BIN:$PATH" sh scripts/probe/usb_revert_probe.sh --probe-root "$CAP_ROOT" \
    --out-dir "$REVERT_CAP" --duration 3 --interval-ms 100 --stop-file "$REVERT_STOP" \
    --service-log /tmp/no-such-service.log > "$TMP_BASE/revert_cap.out"
wait "$FLIP_PID"
[ -s "$REVERT_CAP.tar.gz" ]
grep -q ' FIRST cfg=6 dev=1/2 port=1-1 if=\[1-1:6.0,1-1:6.3\] hold=0' "$REVERT_CAP/samples.txt"
grep -q ' CHANGE cfg=2 dev=1/2 port=1-1 if=\[1-1:2.0\] hold=1 ' "$REVERT_CAP/samples.txt"
grep -q '106:carplayd /dev/bus/usb/003/106' "$REVERT_CAP/holders.txt"
grep -q '^SYNC ' "$REVERT_CAP/samples.txt"
grep -q 'holders at change #1' "$REVERT_CAP/holders.txt"
grep -q ' otg=host' "$REVERT_CAP/samples.txt"
grep -q '^=== drop #1 at uptime .* otg=host' "$REVERT_CAP/drops.txt"
grep -q -- '--- /tmp/Mediaplayer/103_DDPS_1.txt (last 80 lines)' "$REVERT_CAP/drops.txt"
grep -q -- '--- /tmp/Mediaplayer/104_USBC_1.txt (last 80 lines)' "$REVERT_CAP/drops.txt"
grep -q '105:vmostAuxInUSB /dev/bus/usb/001/002' "$REVERT_CAP/holders.txt"
grep -q 'KERNEL\[100.000000\]' "$REVERT_CAP/udev_monitor.txt"
grep -q 'stop_reason=duration' "$REVERT_CAP/clock.txt"
grep -q 'CHANGE cfg=2' "$REVERT_CAP/SUMMARY.txt"
grep -q 'udevadm stub: got TERM' "$TMP_BASE/udevadm_signals.log"
UDEV_STUB_PID=$(cat "$TMP_BASE/udevadm_monitor.pid")
if kill -0 "$UDEV_STUB_PID" 2>/dev/null; then
    echo "FAIL: usb_revert_probe.sh left its udevadm monitor child running" >&2
    exit 1
fi
grep -q '104_USBC_1.txt' "$REVERT_CAP/mediaplayer_usbc.txt"
grep -q 'USB connected iPod' "$REVERT_CAP/mediaplayer_usbc.txt"
grep -q '103_DDPS_1.txt' "$REVERT_CAP/mediaplayer_usbc.txt"
grep -q 'NmeIAP2Link' "$REVERT_CAP/mediaplayer_usbc.txt"
grep -q -- '--- matching traces: 2' "$REVERT_CAP/mediaplayer_usbc.txt"
grep -q -- '--- ls -la /tmp/Mediaplayer' "$REVERT_CAP/mediaplayer_usbc.txt"
for f in static.txt samples.txt holders.txt udev_monitor.txt clock.txt dmesg_before.txt dmesg_after.txt service_usb.txt mediaplayer_usbc.txt SUMMARY.txt; do
    [ -f "$REVERT_CAP/$f" ] || { echo "FAIL: usb_revert_probe.sh missing $f" >&2; exit 1; }
done

# Stop file ends a long capture early and cleanly.
REVERT_STOPPED="$TMP_BASE/revert_stopped"
PATH="$STUB_BIN:$PATH" sh scripts/probe/usb_revert_probe.sh --probe-root "$CAP_ROOT" \
    --out-dir "$REVERT_STOPPED" --duration 120 --no-udev-monitor --no-tar \
    --stop-file "$REVERT_STOP" >/dev/null &
PROBE_PID=$!
sleep 1
: > "$REVERT_STOP"
n=0
while kill -0 "$PROBE_PID" 2>/dev/null && [ "$n" -lt 50 ]; do
    sleep 0.1
    n=$((n + 1))
done
if kill -0 "$PROBE_PID" 2>/dev/null; then
    kill -TERM "$PROBE_PID" 2>/dev/null || true
    echo "FAIL: usb_revert_probe.sh ignored its stop file" >&2
    exit 1
fi
wait "$PROBE_PID"
grep -q 'stop_reason=stop-file' "$REVERT_STOPPED/clock.txt"

# SIGTERM ends a capture cleanly (summary written, exit 0).
rm -f "$REVERT_STOP"
REVERT_TERM="$TMP_BASE/revert_term"
PATH="$STUB_BIN:$PATH" sh scripts/probe/usb_revert_probe.sh --probe-root "$CAP_ROOT" \
    --out-dir "$REVERT_TERM" --duration 120 --no-tar --stop-file "$REVERT_STOP" >/dev/null &
PROBE_PID=$!
sleep 1
kill -TERM "$PROBE_PID"
n=0
while kill -0 "$PROBE_PID" 2>/dev/null && [ "$n" -lt 50 ]; do
    sleep 0.1
    n=$((n + 1))
done
if kill -0 "$PROBE_PID" 2>/dev/null; then
    echo "FAIL: usb_revert_probe.sh did not exit after SIGTERM" >&2
    exit 1
fi
wait "$PROBE_PID"
grep -q 'stop_reason=signal' "$REVERT_TERM/clock.txt"
[ -f "$REVERT_TERM/SUMMARY.txt" ]

# car_visit.sh wiring: static part always present, R.* summary rows.
grep -q 'R.1 udev rules' "$VISIT_DIR/SUMMARY.txt"
grep -q 'R.2 vmostAuxIn\* processes .*static.txt' "$VISIT_DIR/SUMMARY.txt"
[ -f "$VISIT_DIR/usb_revert/static.txt" ]

echo "[PASS] usb_revert_probe.sh (static read-only, simulated revert capture, udevadm child, stop file, SIGTERM)"

# ---- 4. Test install.sh + uninstall.sh (--dry-run, safe defaults, byte-for-byte restore) ----
mkdir -p \
    "$STAGE_DIR/opt/carplay" \
    "$STAGE_DIR/opt/hmi/data/ro/Plugins/EntryCarPlay"
printf 'FAKE_CARPLAYD_ELF_V2' > "$STAGE_DIR/opt/carplay/carplayd"
chmod +x "$STAGE_DIR/opt/carplay/carplayd"
printf 'FAKE_THIRD_PARTY_NOTICES\n' > "$STAGE_DIR/opt/carplay/THIRD_PARTY_NOTICES.md"
printf 'FAKE_PLUGIN_SO' > "$STAGE_DIR/opt/hmi/data/ro/Plugins/EntryCarPlay/libEntryCarPlay.so"
printf 'FAKE_MANIFEST' > "$STAGE_DIR/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.manifest"
printf 'FAKE_XML' > "$STAGE_DIR/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.xml"

# Pre-existing files in FAKE_ROOT to verify byte-for-byte backup & restore
mkdir -p "$FAKE_ROOT/var/local/data/CarPlay"
printf 'ORIGINAL_CONFIG_BYTES\n# keep me exact\nwireless=1\n' > "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
chmod 0640 "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
printf 'ORIGINAL_UNIT_BYTES\n' > "$FAKE_ROOT/etc/systemd/system/entry-carplay.service"
printf 'KEEP_ME_EXISTING_PLUGIN\n' > "$FAKE_ROOT/opt/hmi/data/ro/Plugins/ExistingBmwPlugin/plugin.xml"

# BMW's revert rule must never be touched by install/uninstall (the hold rule is additive).
printf 'SUBSYSTEM=="usb", ATTRS{idVendor}=="05ac", ATTRS{bConfigurationValue}!="2", RUN="/bin/true"\n' \
    > "$FAKE_ROOT/etc/udev/rules.d/99-ipod.rules"
ORIG_IPOD_HASH=$(sha256sum "$FAKE_ROOT/etc/udev/rules.d/99-ipod.rules" | awk '{print $1}')
HOLD_RULE="$FAKE_ROOT/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules"

ORIG_CONF_HASH=$(sha256sum "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf" | awk '{print $1}')
ORIG_UNIT_HASH=$(sha256sum "$FAKE_ROOT/etc/systemd/system/entry-carplay.service" | awk '{print $1}')
ORIG_PLUG_HASH=$(sha256sum "$FAKE_ROOT/opt/hmi/data/ro/Plugins/ExistingBmwPlugin/plugin.xml" | awk '{print $1}')

# 4a. Dry-run must make ZERO changes
DRY_OUT=$(sh scripts/deploy/install.sh --root "$FAKE_ROOT" --stage "$STAGE_DIR" --with-systemd --dry-run)
printf '%s\n' "$DRY_OUT" | grep -q '^\[dry-run\]'
if [ -e "$FAKE_ROOT/opt/carplay/carplayd" ]; then
    echo "FAIL: install.sh --dry-run created carplayd!" >&2
    exit 1
fi
if [ "$(sha256sum "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf" | awk '{print $1}')" != "$ORIG_CONF_HASH" ]; then
    echo "FAIL: install.sh --dry-run modified carplay.conf!" >&2
    exit 1
fi
printf '%s\n' "$DRY_OUT" | grep -q "install .*99-ipod_entrycarplay-usbcfg.rules -> $HOLD_RULE (mode 0644)"
printf '%s\n' "$DRY_OUT" | grep -q 'skip udevadm reload (root=.* is not the live system)'
if [ -e "$HOLD_RULE" ]; then
    echo "FAIL: install.sh --dry-run created the udev hold rule!" >&2
    exit 1
fi

# 4b. Install in default safe mode
sh scripts/deploy/install.sh --root "$FAKE_ROOT" --stage "$STAGE_DIR" --with-systemd >/dev/null
[ -x "$FAKE_ROOT/opt/carplay/carplayd" ]
[ -f "$FAKE_ROOT/opt/carplay/THIRD_PARTY_NOTICES.md" ]
[ -f "$FAKE_ROOT/opt/carplay/.installed-by-entrycarplay" ]
[ -f "$FAKE_ROOT/opt/hmi/data/ro/Plugins/EntryCarPlay/EntryCarPlay.manifest" ]
[ -f "$FAKE_ROOT/etc/systemd/system/entry-carplay.service" ]
# The service starts with the car, for units whose iDrive cannot show the menu (#110).
WANTS_LINK="$FAKE_ROOT/etc/systemd/system/multi-user.target.wants/entry-carplay.service"
[ "$(readlink "$WANTS_LINK")" = "../entry-carplay.service" ]
grep -q -- ' --without-menu ' "$FAKE_ROOT/etc/systemd/system/entry-carplay.service"
[ -f "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/manifest.txt" ]
[ -f "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" ]
grep -q '^wireless=0$' "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
grep -q '^wired=0$' "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
grep -q '^detach_usbfs_driver=0$' "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
grep -q '^ddp_handoff=0$' "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
grep -q '^# mfi_i2c=' "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
grep -q '^usb_cfg_hold=1$' "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
# udev hold rule: installed byte-identical, recorded in the manifest, BMW rule untouched.
cmp -s scripts/deploy/99-ipod_entrycarplay-usbcfg.rules "$HOLD_RULE"
grep -q '^REMOVE etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules$' \
    "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/manifest.txt"
grep -q 'TEST=="/run/entry-carplayd-usbcfg-hold"' "$HOLD_RULE"
# alpha.10 Path A: the same file carries the USB ownership rule (final 0600 root:root).
grep -q 'TEST=="/run/entry-carplayd-usbown", OWNER:="root", GROUP:="root", MODE:="0600"' "$HOLD_RULE"
grep -q '^ACTION=="add|change", SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{idVendor}=="05ac"' "$HOLD_RULE"
[ "$(grep -c '^[^#]' "$HOLD_RULE")" -eq 2 ]
[ "$(sha256sum "$FAKE_ROOT/etc/udev/rules.d/99-ipod.rules" | awk '{print $1}')" = "$ORIG_IPOD_HASH" ]
# udev 206 orders rules by strcmp(basename): the hold rule must sort right after 99-ipod.rules.
ORDER=$(ls "$FAKE_ROOT/etc/udev/rules.d" | LC_ALL=C sort | grep -n -E '^99-ipod(\.|_)' | tr '\n' ' ')
case "$ORDER" in
    *"99-ipod.rules "*"99-ipod_entrycarplay-usbcfg.rules "*) ;;
    *) echo "FAIL: udev hold rule does not sort after 99-ipod.rules: $ORDER" >&2; exit 1 ;;
esac

# Create app-created runtime files before uninstall to verify cleanup
: > "$FAKE_ROOT/var/local/data/CarPlay/app-guard"
: > "$FAKE_ROOT/var/local/data/CarPlay/bootguard"
: > "$FAKE_ROOT/var/local/data/CarPlay/usb"
: > "$FAKE_ROOT/var/local/data/CarPlay/car_speakers.refused"
: > "$FAKE_ROOT/var/local/data/CarPlay/voice_key_off"
printf 'runtime log\n' > "$FAKE_ROOT/var/local/data/CarPlay/app.log"
printf 'id\n' > "$FAKE_ROOT/var/local/data/CarPlay/identity.bin"
printf 'ctrl\n' > "$FAKE_ROOT/var/local/data/CarPlay/controllers.bin"
printf 'ltpk\n' > "$FAKE_ROOT/var/local/data/CarPlay/accessory_ltpk.key"
printf 'pair\n' > "$FAKE_ROOT/var/local/data/CarPlay/controller_pairings.tsv"
printf 'lockdown\n' > "$FAKE_ROOT/var/local/data/CarPlay/lockdown_pairings.bin"
printf 'user note\n' > "$FAKE_ROOT/var/local/data/CarPlay/unrelated_user_file.txt"

# 4c. Uninstall dry-run makes ZERO changes
mkdir -p "$FAKE_ROOT/run"
printf 'pid=1 stale\n' > "$FAKE_ROOT/run/entry-carplayd-usbcfg-hold"
printf 'pid=1 stale\n' > "$FAKE_ROOT/run/entry-carplayd-usbown"
UNDRY_OUT=$(sh "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$FAKE_ROOT" --dry-run)
printf '%s\n' "$UNDRY_OUT" | grep -q '^\[dry-run\]'
printf '%s\n' "$UNDRY_OUT" | grep -q "rm -f $HOLD_RULE"
printf '%s\n' "$UNDRY_OUT" | grep -q "rm -f $FAKE_ROOT/run/entry-carplayd-usbcfg-hold"
printf '%s\n' "$UNDRY_OUT" | grep -q "rm -f $FAKE_ROOT/run/entry-carplayd-usbown"
printf '%s\n' "$UNDRY_OUT" | grep -q 'skip udevadm reload'
[ -f "$HOLD_RULE" ]
[ -f "$FAKE_ROOT/run/entry-carplayd-usbcfg-hold" ]
[ -f "$FAKE_ROOT/run/entry-carplayd-usbown" ]
[ -x "$FAKE_ROOT/opt/carplay/carplayd" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/app-guard" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/usb" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/identity.bin" ]

# 4d. Uninstall with --keep-data preserves runtime & pairing files & carplay.conf backup restore
sh "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$FAKE_ROOT" --keep-data >/dev/null
[ ! -e "$FAKE_ROOT/opt/carplay" ]
[ ! -e "$HOLD_RULE" ]
[ ! -e "$FAKE_ROOT/run/entry-carplayd-usbcfg-hold" ]
[ ! -e "$FAKE_ROOT/run/entry-carplayd-usbown" ]
[ "$(sha256sum "$FAKE_ROOT/etc/udev/rules.d/99-ipod.rules" | awk '{print $1}')" = "$ORIG_IPOD_HASH" ]
[ ! -e "$FAKE_ROOT/opt/hmi/data/ro/Plugins/EntryCarPlay" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/app-guard" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/usb" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/identity.bin" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/controllers.bin" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/accessory_ltpk.key" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/controller_pairings.tsv" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/lockdown_pairings.bin" ]

# Reinstall cleanly then full uninstall (without --keep-data) removes app-created runtime files
rm -f "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
printf 'ORIGINAL_CONFIG_BYTES\n# keep me exact\nwireless=1\n' > "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
chmod 0640 "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf"
sh scripts/deploy/install.sh --root "$FAKE_ROOT" --stage "$STAGE_DIR" --with-systemd >/dev/null

# 4e. Uninstall directly from .install-backup restores every file byte-for-byte, removes runtime files, & removes backup dir
sh "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$FAKE_ROOT" >/dev/null
[ ! -e "$FAKE_ROOT/opt/carplay" ]
[ ! -e "$FAKE_ROOT/opt/hmi/data/ro/Plugins/EntryCarPlay" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/.install-backup" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/app-guard" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/bootguard" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/usb" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/car_speakers.refused" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/voice_key_off" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/app.log" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/identity.bin" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/controllers.bin" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/accessory_ltpk.key" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/controller_pairings.tsv" ]
[ ! -e "$FAKE_ROOT/var/local/data/CarPlay/lockdown_pairings.bin" ]
[ -e "$FAKE_ROOT/var/local/data/CarPlay/unrelated_user_file.txt" ]
[ "$(sha256sum "$FAKE_ROOT/var/local/data/CarPlay/carplay.conf" | awk '{print $1}')" = "$ORIG_CONF_HASH" ]
# entry-carplay.service is a name only this project uses: a copy found before the install is a
# leftover of ours, so it is removed with the rest instead of being put back.
[ ! -e "$FAKE_ROOT/etc/systemd/system/entry-carplay.service" ]
[ ! -L "$WANTS_LINK" ]
[ "$(sha256sum "$FAKE_ROOT/opt/hmi/data/ro/Plugins/ExistingBmwPlugin/plugin.xml" | awk '{print $1}')" = "$ORIG_PLUG_HASH" ]
[ ! -e "$HOLD_RULE" ]
[ "$(sha256sum "$FAKE_ROOT/etc/udev/rules.d/99-ipod.rules" | awk '{print $1}')" = "$ORIG_IPOD_HASH" ]

# 4e1a. Too little free space: stops before anything is changed.
FULL_ROOT="$TMP_BASE/full_root"
mkdir -p "$FULL_ROOT/etc/systemd/system" "$FULL_ROOT/opt/hmi/data/ro/Plugins"
if FULL_OUT=$(CARPLAY_TEST_FREE_KB=1 sh scripts/deploy/install.sh --root "$FULL_ROOT" \
        --stage "$STAGE_DIR" --with-systemd 2>&1); then
    echo "FAIL: install.sh went ahead with 1 KB free" >&2
    exit 1
fi
printf '%s\n' "$FULL_OUT" | grep -q 'not enough free space'
[ ! -e "$FULL_ROOT/opt/carplay" ]
[ ! -e "$FULL_ROOT/var/local/data/CarPlay/.install-backup" ]
[ ! -e "$FULL_ROOT/etc/systemd/system/entry-carplay.service" ]
# ext4 keeps blocks for root that df does not count as available. The installer is root (#90).
mkdir -p "$TMP_BASE/fake_df"
cat > "$TMP_BASE/fake_df/df" <<'DF'
#!/bin/sh
echo "Filesystem 1024-blocks Used Available Capacity Mounted on"
echo "/dev/mmcblk0p3 500000 $FAKE_DF_USED 0 100% /"
DF
chmod 755 "$TMP_BASE/fake_df/df"
if FULL_OUT=$(FAKE_DF_USED=499900 PATH="$TMP_BASE/fake_df:$PATH" sh scripts/deploy/install.sh \
        --root "$FULL_ROOT" --stage "$STAGE_DIR" --with-systemd 2>&1); then
    echo "FAIL: install.sh went ahead with 100 KB left for root" >&2
    exit 1
fi
printf '%s\n' "$FULL_OUT" | grep -q ': 100 KB free'
[ ! -e "$FULL_ROOT/opt/carplay" ]
FULL_OUT=$(FAKE_DF_USED=400000 PATH="$TMP_BASE/fake_df:$PATH" sh scripts/deploy/install.sh \
    --root "$FULL_ROOT" --stage "$STAGE_DIR" --with-systemd --dry-run 2>&1) || {
    echo "FAIL: install.sh did not count the blocks reserved for root" >&2
    printf '%s\n' "$FULL_OUT" >&2
    exit 1
}

# 4e1b. The car reset /var/local, so the install record is gone but our files are still there:
#     they are replaced, not backed up as originals, and the uninstaller leaves none behind.
WIPED_ROOT="$TMP_BASE/wiped_root"
mkdir -p "$WIPED_ROOT/etc/systemd/system" "$WIPED_ROOT/etc/udev/rules.d" "$WIPED_ROOT/opt/carplay" \
    "$WIPED_ROOT/opt/hmi/data/ro/Plugins/EntryCarPlay"
printf 'OLD_CARPLAYD' > "$WIPED_ROOT/opt/carplay/carplayd"
printf 'OLD_PLUGIN' > "$WIPED_ROOT/opt/hmi/data/ro/Plugins/EntryCarPlay/libEntryCarPlay.so"
printf 'OLD_UNIT\n' > "$WIPED_ROOT/etc/systemd/system/entry-carplay.service"
printf 'OLD_RULE\n' > "$WIPED_ROOT/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules"
sh scripts/deploy/install.sh --root "$WIPED_ROOT" --stage "$STAGE_DIR" --with-systemd >/dev/null
WIPED_MANIFEST="$WIPED_ROOT/var/local/data/CarPlay/.install-backup/manifest.txt"
if grep -q '^RESTORE ' "$WIPED_MANIFEST"; then
    echo "FAIL: install.sh kept our own leftover files as originals:" >&2
    grep '^RESTORE ' "$WIPED_MANIFEST" >&2
    exit 1
fi
[ "$(cat "$WIPED_ROOT/opt/carplay/carplayd")" = "FAKE_CARPLAYD_ELF_V2" ]
[ -z "$(find "$WIPED_ROOT" -name '*.new')" ]
sh "$WIPED_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$WIPED_ROOT" >/dev/null
[ ! -e "$WIPED_ROOT/opt/carplay" ]
[ ! -e "$WIPED_ROOT/opt/hmi/data/ro/Plugins/EntryCarPlay" ]
[ ! -e "$WIPED_ROOT/etc/systemd/system/entry-carplay.service" ]
[ ! -e "$WIPED_ROOT/etc/udev/rules.d/99-ipod_entrycarplay-usbcfg.rules" ]

# 4e1c. A copy that cannot be made leaves the old file whole, says how to undo the half install,
#     and the saved uninstaller does undo it.
HALF_ROOT="$TMP_BASE/half_root"
mkdir -p "$HALF_ROOT/etc/systemd/system" "$HALF_ROOT/opt/carplay" "$HALF_ROOT/opt/hmi/data/ro/Plugins"
printf 'OLD_CARPLAYD' > "$HALF_ROOT/opt/carplay/carplayd"
mkdir -p "$HALF_ROOT/opt/carplay/carplayd.new/in-the-way"
if HALF_OUT=$(sh scripts/deploy/install.sh --root "$HALF_ROOT" --stage "$STAGE_DIR" --with-systemd 2>&1); then
    echo "FAIL: install.sh reported success although carplayd could not be copied" >&2
    exit 1
fi
[ "$(cat "$HALF_ROOT/opt/carplay/carplayd")" = "OLD_CARPLAYD" ]
printf '%s\n' "$HALF_OUT" | grep -q 'the install did not finish'
printf '%s\n' "$HALF_OUT" | grep -q "sh $HALF_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh"
[ -f "$HALF_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" ]
rm -rf "$HALF_ROOT/opt/carplay/carplayd.new"
sh "$HALF_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$HALF_ROOT" >/dev/null
[ ! -e "$HALF_ROOT/opt/carplay/carplayd" ]
[ ! -e "$HALF_ROOT/var/local/data/CarPlay/.install-backup" ]
sh scripts/deploy/install.sh --root "$HALF_ROOT" --stage "$STAGE_DIR" --with-systemd >/dev/null
[ "$(cat "$HALF_ROOT/opt/carplay/carplayd")" = "FAKE_CARPLAYD_ELF_V2" ]

# 4e2. No install record left (#25): the uninstaller still removes everything, the service too.
BARE_ROOT="$TMP_BASE/bare_root"
mkdir -p "$BARE_ROOT/etc/systemd/system/multi-user.target.wants" "$BARE_ROOT/opt/hmi/data/ro/Plugins"
sh scripts/deploy/install.sh --root "$BARE_ROOT" --stage "$STAGE_DIR" --with-systemd >/dev/null
[ -L "$BARE_ROOT/etc/systemd/system/multi-user.target.wants/entry-carplay.service" ]
printf 'OTHER\n' > "$BARE_ROOT/etc/systemd/system/other.service"
rm -rf "$BARE_ROOT/var/local/data/CarPlay/.install-backup"
sh scripts/deploy/uninstall.sh --root "$BARE_ROOT" >/dev/null
[ ! -e "$BARE_ROOT/opt/carplay" ]
[ ! -e "$BARE_ROOT/opt/hmi/data/ro/Plugins/EntryCarPlay" ]
[ ! -e "$BARE_ROOT/etc/systemd/system/entry-carplay.service" ]
[ ! -L "$BARE_ROOT/etc/systemd/system/multi-user.target.wants/entry-carplay.service" ]
[ -e "$BARE_ROOT/etc/systemd/system/other.service" ]

# 4f. --no-udev-rule skips the rule (and records nothing for it); a pre-existing file with the
#     rule's name is a leftover of ours, so it is replaced and removed again, not restored.
sh scripts/deploy/install.sh --root "$FAKE_ROOT" --stage "$STAGE_DIR" --no-udev-rule >/dev/null
[ ! -e "$HOLD_RULE" ]
if grep -q '99-ipod_entrycarplay-usbcfg.rules' "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/manifest.txt"; then
    echo "FAIL: --no-udev-rule still recorded the udev rule" >&2
    exit 1
fi
sh "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$FAKE_ROOT" >/dev/null
printf 'OLD_HOLD_RULE\n' > "$HOLD_RULE"
sh scripts/deploy/install.sh --root "$FAKE_ROOT" --stage "$STAGE_DIR" >/dev/null
cmp -s scripts/deploy/99-ipod_entrycarplay-usbcfg.rules "$HOLD_RULE"
sh "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$FAKE_ROOT" >/dev/null
[ ! -e "$HOLD_RULE" ]

# 4g. Visit 7 wired firewall hole: the unit cleans up after a crash (ExecStopPost), and
#     uninstall.sh removes only ENTRYCARPLAY_IN/OUT (+ their INPUT/OUTPUT jumps) via a fake
#     ip6tables that models the filter table in a state file. BMW rules/policies stay identical.
# Not after the service only found that the menu starts CarPlay: that CarPlay may be running.
STOP_DIR="$TMP_BASE/stop_post"
mkdir -p "$STOP_DIR/run"
printf '#!/bin/sh\necho "$1" >> "%s/calls"\n' "$STOP_DIR" > "$STOP_DIR/carplayd"
chmod 0755 "$STOP_DIR/carplayd"
[ "$(grep -c '^ExecStopPost=' scripts/deploy/entry-carplay.service)" -eq 1 ]
sed -n "s|^ExecStopPost=-/bin/sh -c '\(.*\)'\$|\1|p" scripts/deploy/entry-carplay.service |
    sed "s|/run/|$STOP_DIR/run/|g; s|/opt/carplay/carplayd|$STOP_DIR/carplayd|g" > "$STOP_DIR/stop.sh"
[ -s "$STOP_DIR/stop.sh" ]
: > "$STOP_DIR/run/entry-carplayd-usbcfg-hold"
: > "$STOP_DIR/run/entry-carplayd-usbown"
: > "$STOP_DIR/run/entry-carplayd-menu-starts"
sh "$STOP_DIR/stop.sh"
[ -e "$STOP_DIR/run/entry-carplayd-usbcfg-hold" ]
[ -e "$STOP_DIR/run/entry-carplayd-usbown" ]
[ ! -e "$STOP_DIR/calls" ]
rm -f "$STOP_DIR/run/entry-carplayd-menu-starts"
sh "$STOP_DIR/stop.sh"
[ ! -e "$STOP_DIR/run/entry-carplayd-usbcfg-hold" ]
[ ! -e "$STOP_DIR/run/entry-carplayd-usbown" ]
[ "$(cat "$STOP_DIR/calls")" = "--firewall-cleanup" ]
# Issue #58: carplayd starts after iDrive at a cold start (one After= line, dbus and network kept).
[ "$(grep -c '^After=' scripts/deploy/entry-carplay.service)" -eq 1 ]
grep -q '^After=dbus.service network.target HmiMain3D.service$' scripts/deploy/entry-carplay.service
FW_DIR="$FAKE_ROOT/fw"
mkdir -p "$FW_DIR"
FW_STATE="$FW_DIR/state"
FAKE_IP6T="$FW_DIR/ip6tables"
cat > "$FAKE_IP6T" <<'FAKEFW'
#!/bin/sh
st=${FAKE_FW_STATE:?}
op=$1; ch=${2:-}; shift; [ "$#" -gt 0 ] && shift
spec="$*"
case "$op" in
    -S) cat "$st"; exit 0 ;;
    -P) echo "$op $ch $spec" >> "$st.policy_changes"; exit 0 ;;
    -D)
        line="-A $ch $spec"
        grep -qxF -- "$line" "$st" || exit 1
        awk -v l="$line" 'd == 0 && $0 == l { d = 1; next } { print }' "$st" > "$st.tmp" && mv "$st.tmp" "$st"
        exit 0 ;;
    -F)
        grep -qxF -- "-N $ch" "$st" || exit 1
        awk -v p="-A $ch " 'index($0, p) != 1 { print }' "$st" > "$st.tmp" && mv "$st.tmp" "$st"
        exit 0 ;;
    -X)
        grep -qxF -- "-N $ch" "$st" || exit 1
        if grep -q -- "^-A $ch " "$st" || grep -q -- "-j $ch\$" "$st"; then exit 1; fi
        awk -v l="-N $ch" '$0 != l { print }' "$st" > "$st.tmp" && mv "$st.tmp" "$st"
        exit 0 ;;
esac
exit 2
FAKEFW
chmod 0755 "$FAKE_IP6T"
cat > "$FW_STATE" <<'FWSTATE'
-P INPUT DROP
-P FORWARD DROP
-P OUTPUT DROP
-N ECALLINPUT
-N INPUTFILTER
-A INPUT -j ECALLINPUT
-A INPUT -j INPUTFILTER
-A INPUT -i lo -j ACCEPT
-A OUTPUT -o lo -j ACCEPT
FWSTATE
cp "$FW_STATE" "$FW_DIR/bmw_only"
{
    echo '-N ENTRYCARPLAY_IN'
    echo '-N ENTRYCARPLAY_OUT'
    echo '-A INPUT -j ENTRYCARPLAY_IN'
    echo '-A INPUT -j ENTRYCARPLAY_IN'
    echo '-A OUTPUT -j ENTRYCARPLAY_OUT'
    echo '-A ENTRYCARPLAY_IN -i carplay0 -j ACCEPT'
    echo '-A ENTRYCARPLAY_OUT -o carplay0 -j ACCEPT'
    echo '-N ENTRYCARPLAY_TOUCH'
    echo '-A INPUT -j ENTRYCARPLAY_TOUCH'
    echo '-A ENTRYCARPLAY_TOUCH -p udp --dport 30567 -j DROP'
} >> "$FW_STATE"
cp "$FW_STATE" "$FW_DIR/with_hole"
sh scripts/deploy/install.sh --root "$FAKE_ROOT" --stage "$STAGE_DIR" >/dev/null
FWDRY_OUT=$(FAKE_FW_STATE="$FW_STATE" CARPLAY_IP6TABLES="$FAKE_IP6T" \
    sh "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$FAKE_ROOT" --dry-run)
printf '%s\n' "$FWDRY_OUT" | grep -q "$FAKE_IP6T -D INPUT -j ENTRYCARPLAY_IN"
printf '%s\n' "$FWDRY_OUT" | grep -q "$FAKE_IP6T -F ENTRYCARPLAY_OUT; $FAKE_IP6T -X ENTRYCARPLAY_OUT"
cmp -s "$FW_STATE" "$FW_DIR/with_hole"
FAKE_FW_STATE="$FW_STATE" CARPLAY_IP6TABLES="$FAKE_IP6T" \
    sh "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$FAKE_ROOT" >/dev/null
if ! cmp -s "$FW_STATE" "$FW_DIR/bmw_only"; then
    echo "FAIL: uninstall.sh firewall cleanup left a different rule set:" >&2
    diff "$FW_DIR/bmw_only" "$FW_STATE" >&2 || true
    exit 1
fi
[ ! -e "$FW_STATE.policy_changes" ]
# Nothing left: a second run is a no-op that says so.
sh scripts/deploy/install.sh --root "$FAKE_ROOT" --stage "$STAGE_DIR" >/dev/null
FWNONE_OUT=$(FAKE_FW_STATE="$FW_STATE" CARPLAY_IP6TABLES="$FAKE_IP6T" \
    sh "$FAKE_ROOT/var/local/data/CarPlay/.install-backup/uninstall.sh" --root "$FAKE_ROOT")
printf '%s\n' "$FWNONE_OUT" | grep -q "no ENTRYCARPLAY_IN/OUT/WIN/WOUT/TOUCH chains"
cmp -s "$FW_STATE" "$FW_DIR/bmw_only"
rm -rf "$FW_DIR"
echo "[PASS] uninstall.sh wired firewall cleanup (ENTRYCARPLAY_IN/OUT only, BMW rules untouched)"

echo "[PASS] install.sh & uninstall.sh (--dry-run, safe defaults, byte-for-byte restore)"
echo "check_probe_scripts: all checks passed"
