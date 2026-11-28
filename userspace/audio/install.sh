#!/bin/sh
# Install the Galaxy Book2 (SM-W737) audio userspace stack:
#  - ADSP firmware from firmware/
#  - ALSA UCM2 profile and WirePlumber rules
#  - SoundWire runtime-PM udev rule
#  - ADSP PD-mapper ordering fix and recovery service
# Run as root, then reboot.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
fw="$repo/firmware/qcom/sdm850/samsung/w737/qcadsp850.mbn"

[ "$(id -u)" -eq 0 ] || { echo "run as root: sudo $0" >&2; exit 1; }

if [ -f "$fw" ]; then
	echo "==> ADSP firmware"
	install -D -m 0644 "$fw" /lib/firmware/qcom/sdm850/samsung/w737/qcadsp850.mbn
else
	echo "WARNING: $fw is missing; the ADSP will not boot without it" >&2
fi

echo "==> ALSA UCM2"
install -D -m 0644 "$here/alsa/ucm2/Book2/HiFi.conf" \
	/usr/share/alsa/ucm2/Book2/HiFi.conf
for f in "$here"/alsa/ucm2/conf.d/sdm845/*.conf; do
	install -D -m 0644 "$f" "/usr/share/alsa/ucm2/conf.d/sdm845/$(basename "$f")"
done

echo "==> WirePlumber"
install -D -m 0644 "$here/wireplumber/90-gb2-alsa.conf" \
	/usr/share/wireplumber/wireplumber.conf.d/90-gb2-alsa.conf

echo "==> udev"
install -D -m 0644 "$here/udev/90-qcom-soundwire-no-autosuspend.rules" \
	/usr/lib/udev/rules.d/90-qcom-soundwire-no-autosuspend.rules

echo "==> modprobe softdep"
install -D -m 0644 "$here/modprobe/gb2-audio-pdr.conf" \
	/etc/modprobe.d/gb2-audio-pdr.conf

echo "==> ADSP recovery helper"
install -D -m 0755 "$here/audio-pdr/gb2-audio-recover" \
	/usr/lib/gb2-hw/gb2-audio-recover
install -D -m 0644 "$here/audio-pdr/gb2-audio-recover.service" \
	/usr/lib/systemd/system/gb2-audio-recover.service

echo "==> initramfs: qcom_pd_mapper before qcom_q6v5_pas"
touch /etc/initramfs-tools/modules
if ! grep -qxE 'qcom_pd_mapper' /etc/initramfs-tools/modules; then
	printf '\n# gb2: AP-side PD mapper must be up before the ADSP is started\nqcom_pd_mapper\n' \
		>> /etc/initramfs-tools/modules
fi
update-initramfs -u -k all

systemctl daemon-reload
systemctl enable --now gb2-audio-recover.service || true
udevadm control --reload-rules || true
udevadm trigger --subsystem-match=soundwire || true

echo
echo "Done. Reboot, then verify with:"
echo "  cat /proc/asound/cards"
echo "  ls /sys/bus/aprbus/devices"
echo "  wpctl status"
