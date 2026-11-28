#!/bin/sh
exec >/var/log/gb2-fp.log 2>&1
set -x

# The patched qcom_scm exports this symbol. Without it (stock kernel) the
# listener API is absent and the TA cannot be reloaded with listeners.
if ! grep -q qcom_scm_qseecom_listener_register /proc/kallsyms; then
	echo "No QSEECOM listener API in this kernel; skipping the fingerprint stack."
	exit 0
fi

modprobe qsee_listener || exit 0
[ -e /dev/qsee_listener ] || { echo "no /dev/qsee_listener"; exit 0; }

systemctl start qsee-supplicant-egis || true
sleep 1

modprobe gb2-egisfp || true
sleep 1

# Reload Egisfp64 after the listeners exist. The boot chain loaded it before
# Linux listeners were available, and its storage state is unusable until it
# is restarted.
if [ -x /usr/sbin/gb2-egisfp ]; then
	/usr/sbin/gb2-egisfp reload || true
elif [ -x /usr/local/lib/gb2-fp/gb2-fp-reload.py ]; then
	python3 /usr/local/lib/gb2-fp/gb2-fp-reload.py || true
fi
sleep 1

systemctl start fprintd || true
