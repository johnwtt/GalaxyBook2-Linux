#!/bin/sh
# Build the two fingerprint modules against the running patched kernel.
# The kernel must already be built/installed and must contain the qcom_scm
# listener patch, otherwise qsee_listener and gb2-egisfp do not link.
set -e

KVER=${1:-$(uname -r)}
KDIR=/lib/modules/$KVER/build
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)

test -d "$KDIR" || { echo "missing $KDIR"; exit 1; }
grep -q qcom_scm_qseecom_listener_register /proc/kallsyms || {
	echo "running kernel does not expose the QSEECOM listener API"; exit 1;
}

make -C "$KDIR" M="$ROOT/kernel/qsee_listener" modules
make -C "$KDIR" M="$ROOT/kernel/gb2-fingerprint" modules

echo
echo "Built. Install with:"
echo "  sudo make -C $KDIR M=$ROOT/kernel/qsee_listener modules_install"
echo "  sudo make -C $KDIR M=$ROOT/kernel/gb2-fingerprint modules_install"
echo "  sudo depmod -a"
