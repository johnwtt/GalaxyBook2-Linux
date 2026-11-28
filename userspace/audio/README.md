# W737 audio stack

Userspace part of the Galaxy Book2 audio bring-up. The kernel side lives in
`dkms/gb2-audio-1.0` and the board DTS; this directory adds the ALSA/PipeWire
configuration, the ADSP PD-mapper ordering fix and the required ADSP firmware.

| Path | Installed as | Purpose |
|---|---|---|
| `alsa/ucm2/Book2/HiFi.conf` | `/usr/share/alsa/ucm2/Book2/HiFi.conf` | speakers, headphones, DMIC and headset-mic routing |
| `alsa/ucm2/conf.d/sdm845/*.conf` | `/usr/share/alsa/ucm2/conf.d/sdm845/` | UCM master files for SM-W737N and SM-W737Y |
| `wireplumber/90-gb2-alsa.conf` | `/usr/share/wireplumber/wireplumber.conf.d/` | force ACP+UCM, stereo capture, keep nodes from suspending |
| `udev/90-qcom-soundwire-no-autosuspend.rules` | `/usr/lib/udev/rules.d/` | keep SoundWire and WSA881x runtime-active |
| `modprobe/gb2-audio-pdr.conf` | `/etc/modprobe.d/` | load `qcom_pd_mapper` before `qcom_q6v5_pas` |
| `audio-pdr/gb2-audio-recover` | `/usr/lib/gb2-hw/` | restart the ADSP if the audio PD map was missed |
| `audio-pdr/gb2-audio-recover.service` | `/usr/lib/systemd/system/` | run the recovery helper once after boot |
| `firmware/qcom/sdm850/samsung/w737/qcadsp850.mbn` | `/lib/firmware/qcom/sdm850/samsung/w737/` | ADSP firmware required by `remoteproc-adsp` |

## Install

From the repository root:

```bash
sudo userspace/audio/install.sh
sudo reboot
```

The script installs the ADSP image from `firmware/`, the UCM/WirePlumber/udev
configuration, the PDR softdep, adds `qcom_pd_mapper` to the initramfs and
enables `gb2-audio-recover.service`.

## Verify

```bash
cat /proc/asound/cards              # 0 [Book2]: sdm845 - Book2
ls /sys/bus/aprbus/devices          # aprsvc:service:4:3 4:4 4:7 4:8
systemctl status gb2-audio-recover
wpctl status                        # Built-in Audio: speakers/mic
```

If PipeWire still shows only "Dummy Output", check that `qcom_pd_mapper` is in
the initramfs and that `qcom_q6v5_pas` was loaded after it. The detailed
diagnosis and rollback steps are in `audio-pdr/README.md`.

## Notes

- The firmware is proprietary and is not covered by the repository license;
  see `firmware/README.md` for provenance and caveats.
- ACDB/Dolby calibration is not used by the Linux path; sound works without it.
- The WirePlumber rules intentionally keep the playback and capture nodes open
  after first use. This avoids WCD934x/SoundWire clicks and the known
  `CMD_CLOSE` wedge, at the cost of a little idle power.
