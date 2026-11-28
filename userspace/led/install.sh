#!/bin/sh
# Install the KTD2026 status-LED support for Samsung Galaxy Book2 (W737):
#  - build and install the leds-ktd202x module for the running kernel
#  - patch /usr/lib/gb2-hw/dtbs/w737.dtb (RGB multi-led, backup is kept)
#  - make the module load at boot
#  - install the kernel-trigger helper, the claim helper and the rainbow
# Run as root, then reboot (the multi-led node needs the new DTB).
set -e

DIR=$(cd "$(dirname "$0")" && pwd)
DKMS_DIR=${GB2_LED_DKMS:-$DIR/../../dkms/gb2-led-1.0}
KVER=$(uname -r)
DTB=/usr/lib/gb2-hw/dtbs/w737.dtb

[ "$(id -u)" = 0 ] || { echo "run as root (sudo $0)" >&2; exit 1; }
[ -f "$DTB" ] || { echo "$DTB not found; is gb2-hw installed?" >&2; exit 1; }
[ -f "$DKMS_DIR/leds-ktd202x.c" ] || { echo "module source not found in $DKMS_DIR" >&2; exit 1; }
command -v dtc >/dev/null || { echo "dtc (device-tree-compiler) is required" >&2; exit 1; }

# kbuild cannot handle spaces in the source path, and this project lives in
# "Проект по умолчанию". Build from a temporary directory without spaces.
BUILD=$(mktemp -d /tmp/gb2-led.XXXXXX)
trap 'rm -rf "$BUILD"' EXIT
cp "$DKMS_DIR/leds-ktd202x.c" "$DKMS_DIR/Makefile" "$BUILD"/

echo "==> building leds-ktd202x for $KVER"
make -C "$BUILD" KVERSION="$KVER"

echo "==> installing module"
make -C "$BUILD" install KVERSION="$KVER"

echo "==> patching $DTB"
TS=$(date +%Y%m%d-%H%M%S)
TMP=$(mktemp)
python3 "$DIR/patch-dtb.py" "$DTB" "$TMP"
cp -a "$DTB" "$DTB.bak-led-$TS"
mv "$TMP" "$DTB"
chmod 0644 "$DTB"

echo "==> enabling module at boot"
install -D -m 0644 "$DIR/gb2-led.conf" /etc/modules-load.d/gb2-led.conf

echo "==> installing kernel-trigger helper and userspace tools"
install -D -m 0755 "$DIR/gb2-led-kernel" /usr/lib/gb2-hw/gb2-led-kernel
install -D -m 0644 "$DIR/gb2-led-kernel.service" /usr/lib/systemd/system/gb2-led-kernel.service
install -D -m 0755 "$DIR/gb2-led-claim" /usr/bin/gb2-led-claim
install -D -m 0755 "$DIR/gb2-led-rainbow" /usr/bin/gb2-led-rainbow
install -D -m 0755 "$DIR/gb2-led-check" /usr/bin/gb2-led-check
install -D -m 0644 "$DIR/README.md" /usr/share/doc/gb2-hw/README.gb2-led

# the old userspace daemon is superseded by the kernel trigger
systemctl disable --now gb2-led-status.service >/dev/null 2>&1 || true
rm -f /etc/systemd/system/gb2-led-status.service

systemctl daemon-reload
systemctl enable gb2-led-kernel.service
systemctl restart gb2-led-kernel.service || true

echo
echo "Done. Reboot to switch the LED to the RGB multi-led node, then check:"
echo "  ls /sys/class/leds/            # expect rgb:status"
echo "  cat /sys/class/leds/rgb:status/trigger"
echo "  systemctl status gb2-led-kernel"
echo "Backup of the old DTB: $DTB.bak-led-$TS"
