#!/bin/sh
# The DKMS boot worked: make gb2-native-initrd the normal default again.
set -e
G=/boot/efi/EFI/BOOT/grub.cfg
cp $G $G.bak-before-dkms-promote
sed -i 's/^\(\s*\)set default=gb2-native-predkms$/\1set default=gb2-native-initrd/' $G
grub-script-check $G
grep -n 'set default' $G
sync
echo DKMS-PROMOTED
