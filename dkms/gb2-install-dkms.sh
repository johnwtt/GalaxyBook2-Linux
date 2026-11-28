#!/bin/sh
# Galaxy Book2: move all W737 out-of-tree modules to DKMS so they rebuild
# on kernel updates. Run with sudo from this folder (needs internet for
# dkms and the stock kernel package). Then reboot.
#
# Packages (source in /usr/src/<pkg>-1.0, modules in updates/dkms):
#   gb2-display  msm (DSI 10nm PLL handoff), ti-sn65dsi86 (dual DSI +
#                panel-w737 backlight), panel-w737
#   gb2-power    gb2_usbc (PD, VBUS, SM5508 data switch), gb2-charger
#   gb2-audio    q6afe, q6asm-dai, snd-soc-sdm845
#   gb2-wifi     ath, ath10k_core, ath10k_snoc (MSA fromio, ch 12/13)
#   gb2-venus    venus-core/dec/enc (EOS address for Samsung firmware)
#
# Backups (nothing is deleted):
#   /var/backups/gb2-modules/<date>/  every hand-placed module this replaces
#   /boot/initrd.img-<kr>.pre-dkms, /boot/initrd-native-brightness.img.pre-dkms
#   grub entry "... (pre-DKMS initramfs backup)", id gb2-native-predkms:
#   the old native image with its own msm and bridge, in case the DKMS
#   display modules fail. grub.cfg backup: grub.cfg.bak-before-dkms
set -e
H=$(cd "$(dirname "$0")" && pwd)
KR=$(uname -r)
M=/lib/modules/$KR
BK=/var/backups/gb2-modules/$(date +%Y%m%d-%H%M%S)
G=/boot/efi/EFI/BOOT/grub.cfg
PKGS="gb2-display gb2-power gb2-audio gb2-wifi gb2-venus"

echo "== 1. backups"
mkdir -p "$BK"
cp -n /boot/initrd.img-$KR /boot/initrd.img-$KR.pre-dkms
cp -n /boot/initrd-native-brightness.img /boot/initrd-native-brightness.img.pre-dkms
cp "$G" "$G.bak-before-dkms"

echo "== 2. dkms"
apt-get install -y dkms

echo "== 3. add, build, install"
for p in $PKGS; do
	dkms remove -m $p -v 1.0 --all >/dev/null 2>&1 || true
	rm -rf /usr/src/$p-1.0
	cp -r "$H/$p-1.0" /usr/src/$p-1.0
	find /usr/src/$p-1.0 \( -name "*.o" -o -name "*.ko" -o -name ".*.cmd" -o -name "*.mod" -o -name "*.mod.c" -o -name "modules.order" -o -name "Module.symvers" -o -name "*.log" -o -name generated \) -prune -exec rm -rf {} +
	dkms add -m $p -v 1.0
	dkms build -m $p -v 1.0 -k $KR
	dkms install -m $p -v 1.0 -k $KR --force
done

echo "== 4. move hand-placed copies out of the module path"
for f in extra/gb2_usbc.ko extra/gb2-charger.ko extra/panel-w737.ko \
	 updates/ti-sn65dsi86.ko updates/venus/venus-core.ko \
	 updates/venus/venus-dec.ko updates/venus/venus-enc.ko; do
	[ -e $M/$f ] && mkdir -p "$BK/$(dirname $f)" && mv $M/$f "$BK/$f"
done

echo "== 5. stock Debian files back into kernel/ (custom ones to backup)"
KP=$(dpkg -S /boot/vmlinuz-$KR | cut -d: -f1)
T=$(mktemp -d)
(cd $T && apt-get download "$KP" && dpkg-deb -x ./*.deb x)
for f in sound/soc/codecs/snd-soc-wsa881x sound/soc/qcom/qdsp6/q6afe \
	 sound/soc/qcom/qdsp6/q6asm-dai sound/soc/qcom/snd-soc-sdm845 \
	 drivers/net/wireless/ath/ath drivers/net/wireless/ath/ath10k/ath10k_core \
	 drivers/net/wireless/ath/ath10k/ath10k_snoc drivers/gpu/drm/msm/msm; do
	for e in .ko .ko.xz; do
		[ -e $M/kernel/$f$e ] && mkdir -p "$BK/kernel/$(dirname $f)" && mv $M/kernel/$f$e "$BK/kernel/$f$e"
	done
	cp $T/x/lib/modules/$KR/kernel/$f.ko.xz $M/kernel/$f.ko.xz
done
rm -rf $T

echo "== 6. depmod: DKMS first"
printf 'search updates/dkms updates extra built-in\n' > /etc/depmod.d/gb2-dkms.conf
depmod $KR
for m in msm ti_sn65dsi86 panel_w737 gb2_usbc gb2_charger q6afe q6asm_dai snd_soc_sdm845 ath ath10k_core ath10k_snoc venus_core; do
	printf '  %-15s %s\n' $m "$(modinfo -n $m)"
done

echo "== 7. initramfs"
update-initramfs -u -k $KR
B=/home/valadis/gb2-native-dual-test
xz -dc $M/updates/dkms/ti-sn65dsi86.ko.xz > $B/ti-sn65dsi86-brightness.ko 2>/dev/null || cp $M/updates/dkms/ti-sn65dsi86.ko $B/ti-sn65dsi86-brightness.ko
sh $B/gb2-build-native-initrd.sh
install -m644 $B/initrd-native-brightness.img /boot/initrd-native-brightness.img

echo "== 8. grub backup entry"
python3 - "$G" <<'PY'
import re, sys
p = sys.argv[1]; s = open(p).read()
if "gb2-native-predkms" not in s:
    m = re.search(r'menuentry "[^"\n]*" --id gb2-native-initrd\b.*?\n\}', s, re.S)
    assert m, "native initrd entry not found"
    e = m.group()
    e = re.sub(r'menuentry "([^"]*)" --id gb2-native-initrd',
               r'menuentry "\1 (pre-DKMS initramfs backup)" --id gb2-native-predkms', e, count=1)
    e = e.replace("/boot/initrd-native-brightness.img", "/boot/initrd-native-brightness.img.pre-dkms")
    s = s.replace(m.group(), m.group() + "\n\n" + e, 1)
    open(p, "w").write(s)
PY
grub-script-check "$G"
grep -n "menuentry" "$G" | grep -E "native" 
dkms status
sync
echo "DKMS-OK  backups in $BK"
