#!/usr/bin/env python3
"""
Add KTD2026 "operating status LED" description to the Galaxy Book2 (W737)
device tree that gb2-hw passes to the kernel via GRUB.

The LED is described in the PLAT service partition's ACPI tables as
\\_SB.LED1 (_HID SAM0608): KTD2026 on I2C3 (0x888000) at address 0x30.
The vendor DTB only contains a bare "status-led@30" node with compatible
"samsung,sam0608", for which mainline Linux has no driver.

This script replaces that node with a mainline "kinetic,ktd2026" node
(RGB multi-led) and adds a dummy always-on fixed
regulator because the ktd202x driver requires vin/vio supplies.

Usage: patch-dtb.py <input.dtb> <output.dtb>
"""
import os
import subprocess
import sys
import tempfile

NEW_LED = '''\t\t\tstatus-led@30 {
\t\t\t\tcompatible = "kinetic,ktd2026";
\t\t\t\treg = <0x30>;
\t\t\t\tstatus = "okay";
\t\t\t\t#address-cells = <0x01>;
\t\t\t\t#size-cells = <0x00>;
\t\t\t\tvin-supply = <&led_vreg>;
\t\t\t\tvio-supply = <&led_vreg>;

\t\t\t\tmulti-led {
\t\t\t\t\tcolor = <0x09>;
\t\t\t\t\tfunction = "status";
\t\t\t\t\t#address-cells = <0x01>;
\t\t\t\t\t#size-cells = <0x00>;

\t\t\t\t\tled@0 {
\t\t\t\t\t\treg = <0x00>;
\t\t\t\t\t\tcolor = <0x01>;
\t\t\t\t\t};

\t\t\t\t\tled@1 {
\t\t\t\t\t\treg = <0x01>;
\t\t\t\t\t\tcolor = <0x02>;
\t\t\t\t\t};

\t\t\t\t\tled@2 {
\t\t\t\t\t\treg = <0x02>;
\t\t\t\t\t\tcolor = <0x03>;
\t\t\t\t\t};
\t\t\t\t};
\t\t\t};'''

NEW_REG = '''\tled_vreg: led-vreg {
\t\tcompatible = "regulator-fixed";
\t\tregulator-name = "gb2-led-vreg";
\t\tregulator-min-microvolt = <0x325aa0>;
\t\tregulator-max-microvolt = <0x325aa0>;
\t\tregulator-always-on;
\t\tregulator-boot-on;
\t};

'''


def find_block(text, header):
    i = text.index(header)
    depth = 0
    j = text.index('{', i)
    while j < len(text):
        c = text[j]
        if c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return i, text.index('\n', j) + 1
        j += 1
    raise RuntimeError('unbalanced braces around ' + header)


def dtc(args, **kw):
    return subprocess.run(['dtc'] + args, capture_output=True, text=True, **kw)


def main():
    if len(sys.argv) != 3:
        sys.exit('usage: patch-dtb.py <input.dtb> <output.dtb>')
    src, dst = sys.argv[1], sys.argv[2]

    r = dtc(['-I', 'dtb', '-O', 'dts', src])
    if r.returncode:
        sys.exit('dtc decompile failed:\n' + r.stderr)
    dts = r.stdout

    if 'status-led@30 {' not in dts:
        sys.exit('status-led@30 node not found in ' + src)

    start, end = find_block(dts, 'status-led@30 {')
    dts = dts[:start] + NEW_LED + '\n' + dts[end:]

    if 'led-vreg {' in dts:
        # node left by a previous run of this script; make sure it has a label
        # so that &led_vreg resolves to it
        if 'led_vreg: led-vreg {' not in dts:
            dts = dts.replace('\tled-vreg {', '\tled_vreg: led-vreg {', 1)
    elif 'led_vreg:' not in dts:
        marker = '\tnative-bridge-refclk {'
        if marker in dts:
            dts = dts.replace(marker, NEW_REG + marker, 1)
        else:
            sys.exit('cannot find insertion point for led-vreg')

    with tempfile.TemporaryDirectory() as tmp:
        dts_path = os.path.join(tmp, 'w737.dts')
        with open(dts_path, 'w') as f:
            f.write(dts)
        r = dtc(['-I', 'dts', '-O', 'dtb', '-o', dst, dts_path])
        if r.returncode:
            sys.exit('dtc compile failed:\n' + r.stderr)

    # sanity check the result
    r = dtc(['-I', 'dtb', '-O', 'dts', dst])
    if r.returncode or 'compatible = "kinetic,ktd2026"' not in r.stdout \
            or 'multi-led {' not in r.stdout \
            or 'function = "status"' not in r.stdout \
            or 'led@2 {' not in r.stdout:
        sys.exit('verification of the patched DTB failed')

    print('patched %s -> %s' % (src, dst))


if __name__ == '__main__':
    main()
