# gb2-led — KTD2026 status LED

DKMS build of the mainline `leds-ktd202x` driver for the RGB status LED on
the Galaxy Book2 (SM-W737).

## Hardware

The side status LED is a Kinetic **KTD2026** on I2C3 (`i2c@888000`) at
address `0x30`. Windows binds it to the ACPI device `\_SB.LED1`
(`_HID = SAM0608`) with `KTD2026_LED.sys`. The vendor DTB describes the
node as `compatible = "samsung,sam0608"`, which has no mainline driver;
`kernel/dts/w737.dts` replaces it with `kinetic,ktd2026` and a `multi-led`
child describing the red/green/blue channels.

The driver needs `vin-supply` and `vio-supply`. The board has no software
controllable rail for the LED, so the DTS adds an always-on fixed
`led-vreg` regulator.

## Difference from mainline

The chip exposes 192 current levels (register values 0..191), while the
LED class, its multicolor sysfs interface and the kernel power-supply LED
triggers use a 0..255 scale. This copy:

- sets `max_brightness` to 255;
- scales 1..255 down to 0..191 when writing `KTD202X_REG_LED_IOUT`
  (`KTD202X_HW_MAX_BRIGHTNESS`).

Without the remap the kernel trigger colours (`255,128,0` for charging,
`0,255,0` for full) are clipped by the LED class.

## Userspace

The LED is driven by the kernel trigger
`sbs-7-000b-charging-orange-full-green`; userspace only selects it once at
boot. Helpers, the systemd unit, the DTB patcher and the reference
documentation live in `userspace/led/`.
