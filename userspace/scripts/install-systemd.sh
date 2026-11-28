#!/bin/sh
# Install the systemd files and helper scripts. Run as root after building
# and installing the kernel modules, the supplicant and libfprint.
set -e

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)

install -m 0755 "$ROOT/systemd/gb2-fp-start.sh" /usr/local/sbin/gb2-fp-start.sh
install -d /usr/local/lib/gb2-fp
install -m 0755 "$ROOT/scripts/gb2-fp-reload.py" /usr/local/lib/gb2-fp/gb2-fp-reload.py

install -m 0644 "$ROOT/systemd/gb2-fp.service" /etc/systemd/system/gb2-fp.service
install -m 0644 "$ROOT/systemd/qsee-supplicant-egis.service" /etc/systemd/system/qsee-supplicant-egis.service
install -d -m 0700 /var/lib/qsee-supplicant
install -d -m 0700 /var/lib/qsee-supplicant/egis

install -d /usr/lib/systemd/system/fprintd.service.d
install -m 0644 "$ROOT/systemd/fprintd-gb2-egistz.conf" \
	/usr/lib/systemd/system/fprintd.service.d/gb2-egistz.conf

systemctl daemon-reload
systemctl enable gb2-fp.service
# The supplicant is started by gb2-fp.service after the listener module is
# loaded. Do not start it on stock kernels where qsee_listener cannot load.
systemctl disable qsee-supplicant-egis 2>/dev/null || true

echo "Installed. Reboot, then check /var/log/gb2-fp.log."
