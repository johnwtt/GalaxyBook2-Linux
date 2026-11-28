# GalaxyBook2-Linux

Open-source Linux hardware enablement modules, kernel patches, devicetree sources, and userspace daemons for the **Samsung Galaxy Book2 (SM-W737, Qualcomm Snapdragon 850 / SDM850)** running Debian 13 (`6.12.x` arm64).

> **Firmware Notice:** Most proprietary firmware blobs (Qualcomm CDSP/MPSS/Wi-Fi/Venus/GPU firmware, Egis `egisfp64.mbn`, etc.) are **not** included and must be extracted from your own device's Windows installation. The one exception is the W737 ADSP image under `firmware/`, added for the audio stack; it is proprietary and not covered by the repository license — see `firmware/README.md`.

## Repository Layout

### `dkms/` — Out-of-Tree Kernel Modules (DKMS)
- `gb2-display-1.0/` — Dual-DSI `ti-sn65dsi86` bridge, `panel-w737` firmware-handoff fallback, and MSM display/gamma patches.
- `gb2-power-1.0/` — USB-C PD / orientation / mux driver (`usbc/gb2_usbc.c` for S2MM005 + PTN36502 + PTN36043) and battery/charger driver (`charger/gb2-charger.c`).
- `gb2-audio-1.0/` — WCD934x / SDM845-class audio codec & machine driver patches.
- `gb2-wifi-1.0/` — `ath10k` WCN3990 Wi-Fi module patches.
- `gb2-venus-1.0/` — Qualcomm Venus hardware video decode/encode patches.
- `gb2-camera-1.0/` — Rear/front camera sensors (`s5k4h5yc`, `s5k5e3yx`) and VCM (`dw9807-vcm`).
- `gb2-ipa-1.0/` — Qualcomm IPA cellular data path driver patches for W737.
- `qsee-listener-0.1/` — Kernel char device (`/dev/qsee_listener`) bridging Qualcomm QSEE TA listener requests to userspace.
- `gb2-egisfp-0.1/` — Egis ET510 TrustZone fingerprint char device (`/dev/egisfp`).
- `gb2-qseecom-1.0/` & `gb2-qseecom-tee-0.1/` — Experimental `qcom_qseecom` / `uefisecapp` modules.

### `patches/` — Kernel & Userspace Patches
- `0001-gb2-ufs-stable-6.12.107.patch` — UFS clock-gating stability fix.
- `0002-gb2-geni-uart-drop-opp-during-system-sleep.patch` — GENI UART sleep OPP fix.
- `0003-panel-dpi-read-dt-bus-format-and-bpc.patch` — Panel DPI bus format / BPC DT binding.
- `0004-gb2-ipa-w737-reset-and-clkon.patch` — IPA W737 reset & clock-on fix.
- `0001-qcom_scm-qseecom-listeners.patch` — `qcom_scm` waitq + `qcom_scm_qseecom_listener_register` / `app_load` / `app_shutdown` support for Egis ET510 fingerprint TA.
- `0002-libfprint-1.94.9-meson-egistz.patch` — Meson integration for the `egistz` libfprint driver.
- `galaxybook2-w737.patch` — Consolidated board bring-up patch.
- `config-6.12.118-gb2fp1` — Reference kernel config for `6.12.118-gb2fp1`.

### `firmware/` — Proprietary Firmware (Audio)
- `qcom/sdm850/samsung/w737/qcadsp850.mbn` — ADSP image required by `remoteproc-adsp` and the `q6afe`/`q6asm` audio stack. Proprietary Qualcomm/Samsung firmware; provenance, checksum and caveats are in `firmware/README.md`.

### `kernel/` — Devicetree & Mainline-Style Board Sources
- `arch/`, `Documentation/`, `drivers/` — Board devicetree and driver sources.
- `dts/w737.dts`, `dts/trial-usbc.dts`, `dts/w737-vs-trial-usbc.diff` — Baseline board DTS and USB-C `ccdir-gpios` / `snps,dis_u3_susphy_quirk` trial diff.

### `userspace/` — Fingerprint Supplicant, `libfprint` Driver & Systemd Units
- `qsee-supplicant/` — Userspace QSEE listener daemon (`qsee-supplicant-egis`) handling RPMB routing, GPFS, and FS callbacks for `egisfp64.mbn`.
- `libfprint-egistz/` — `libfprint` 1.94.9 driver for Egis ET510 WBF (`egistz.c`, `egistz.h`).
- `systemd/` & `scripts/` — `gb2-fp.service`, `qsee-supplicant-egis.service`, `fprintd` drop-in, and build/install helpers.
- `audio/` — ALSA UCM2 profile, WirePlumber rules, SoundWire PM udev rule and the ADSP PD-mapper recovery fix; `install.sh` installs the whole stack and the ADSP firmware.
