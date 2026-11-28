# W737 touchscreen and tablet-mode stack

Userspace pieces for the Galaxy Book2 touchscreen, Wacom W9013 digitizer and
tablet-mode switch.

| Path | Purpose |
|---|---|
| `gb2-touch-power` + `.service` | Power the touchscreen rail (PM8998 GPIO 18) and bind the Synaptics i2c-hid device. Only needed with the vendor DTB: the native board DTS powers/resets the panel on GPIO 19, so do not enable this unit there. |
| `gb2-i2c-reset` | Rebind the QUP11/GENI I2C controller (`a8c000.i2c`) after a stuck bus or failed touch probe. Dry-run by default; `--apply` performs the rebind. |
| `udev/99-w9013-phantom.rules` | Hide the unused vendor HID collection of the W9013 (`w9013 2D1F:005D`) from libinput while keeping the stylus node. |
| `libwacom/wacom-isdv4-2d1f-005d.tablet` | libwacom definition for the integrated EMR stylus (tilt, hover, side button, eraser). |
| `tablet-mode/` | `w737-tablet-mode` daemon: creates a virtual `SW_TABLET_MODE` switch through `/dev/uinput`, turns it on for finger touch and off for keyboard/mouse, and grabs the touchscreen while the stylus is in proximity. |

## Install

The `gb2-hw` package installs these as:

- `/usr/lib/gb2-hw/gb2-touch-power`, `gb2-touch-power.service`
- `/usr/sbin/gb2-i2c-reset`
- `/usr/lib/udev/rules.d/99-w9013-phantom.rules`
- `/usr/share/libwacom/wacom-isdv4-2d1f-005d.tablet`
- `/usr/bin/w737-tablet-mode`, `w737-tablet-mode.service`

For a source install:

```bash
make -C tablet-mode
sudo make -C tablet-mode install
sudo install -m 0755 gb2-touch-power /usr/lib/gb2-hw/
sudo install -m 0644 gb2-touch-power.service /usr/lib/systemd/system/
sudo install -m 0755 gb2-i2c-reset /usr/sbin/
sudo install -m 0644 udev/99-w9013-phantom.rules /usr/lib/udev/rules.d/
sudo install -m 0644 libwacom/wacom-isdv4-2d1f-005d.tablet /usr/share/libwacom/
sudo install -m 0644 tablet-mode/w737-tablet-mode.service /usr/lib/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now w737-tablet-mode.service
```

See `tablet-mode/README.md` for the behaviour matrix and the stylus proximity
handling.
