#!/bin/sh
# Boot the DKMS native initramfs entry (gb2-native-initrd) once. The
# default becomes the pre-DKMS backup entry (gb2-native-predkms), so a
# panic (panic=20 reboots after 20 s) or a hang + power-hold returns to it.
# If the DKMS boot works: sudo sh gb2-dkms-promote.sh
set -e
G=/boot/efi/EFI/BOOT/grub.cfg
E=/boot/efi/EFI/BOOT/grubenv
KR=$(uname -r)
grep -q -- '--id gb2-native-predkms' $G || { echo "run gb2-install-dkms-resume.sh first"; exit 1; }
[ -e /lib/modules/$KR/kernel/sound/soc/codecs/snd-soc-wsa881x.ko.xz ] || { echo "wsa881x missing: run the resume script first"; exit 1; }
grep -q -- 'panic=20' $G
cp $G $G.bak-before-dkms-test
python3 - $G <<'PY'
import re, sys
p = sys.argv[1]; s = open(p).read()
# one-shot boot support: next_entry from grubenv wins once, then is cleared
if "next_entry" not in s:
    s = s.replace('if [ "${envfile}" != "" ]; then\n    load_env -f ${envfile}\nfi\n',
        'if [ "${envfile}" != "" ]; then\n    load_env -f ${envfile}\nfi\n', 1)
# normal default: pre-DKMS backup entry
s, n = re.subn(r'(if \[ "\$\{entry\}" = "display" \]; then\n(?:\s*#[^\n]*\n)?)\s*set default=[^\n]*\n',
               r'\1    set default=gb2-native-predkms\n', s, count=1)
assert n == 1, "default block not found"
if "next_entry" not in s:
    s = s.replace('# 0 = display DTB, 1 = safe DTB',
        'if [ "${next_entry}" != "" ]; then\n    set gb2_once="${next_entry}"\n    set next_entry=\n'
        '    if [ "${envfile}" != "" ]; then save_env -f ${envfile} next_entry; fi\nfi\n\n# 0 = display DTB, 1 = safe DTB', 1)
    s = s.replace('menuentry ', 'if [ "${gb2_once}" != "" ]; then set default="${gb2_once}"; fi\n\nmenuentry ', 1)
open(p, "w").write(s)
PY
grub-script-check $G
grub-editenv $E set next_entry=gb2-native-initrd
grub-editenv $E list
grep -nE 'next_entry|gb2_once|set default' $G
sync
echo "TEST-ONCE-ARMED: reboot now"
