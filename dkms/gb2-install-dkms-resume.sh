#!/bin/sh
# Resume gb2-install-dkms.sh after step 5 failed (Debian trixie ships
# modules under /usr/lib/modules). DKMS already installed all 14 modules
# and archived the replaced ones in /var/lib/dkms/<pkg>/original_module.
# Here: restore stock snd-soc-wsa881x (speaker amps; the debug copy is in
# /var/backups/gb2-modules), then depmod, initramfs, grub backup entry.
set -e
KR=$(uname -r)
M=/lib/modules/$KR
G=/boot/efi/EFI/BOOT/grub.cfg
W=kernel/sound/soc/codecs/snd-soc-wsa881x.ko.xz

echo "== 5. stock wsa881x"
if [ ! -e $M/$W ]; then
	T=$(mktemp -d); chmod 755 $T
	KP=$(dpkg -S /boot/vmlinuz-$KR | cut -d: -f1)
	(cd $T && apt-get download "$KP" && dpkg-deb -x ./*.deb x)
	S=$(find $T/x -path "*/$KR/$W" | head -1)
	[ -n "$S" ] && install -m644 "$S" $M/$W
	rm -rf $T
fi
ls -l $M/$W

echo "== 6. depmod: DKMS first"
printf 'search updates/dkms updates extra built-in\n' > /etc/depmod.d/gb2-dkms.conf
depmod $KR
for m in msm ti_sn65dsi86 panel_w737 gb2_usbc gb2_charger q6afe q6asm_dai snd_soc_sdm845 snd_soc_wsa881x ath ath10k_core ath10k_snoc venus_core; do
	printf '  %-16s %s\n' $m "$(modinfo -n $m)"
done

echo "== 7. initramfs"
update-initramfs -u -k $KR
B=/home/valadis/gb2-native-dual-test
xz -dc $M/updates/dkms/ti-sn65dsi86.ko.xz > $B/ti-sn65dsi86-brightness.ko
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
grep -n "menuentry" "$G" | grep native
ls -l /boot/initrd*
dkms status
sync
echo DKMS-OK
