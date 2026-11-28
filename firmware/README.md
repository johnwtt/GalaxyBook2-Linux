# Firmware images

This directory holds firmware that cannot be built from source.

## `qcom/sdm850/samsung/w737/qcadsp850.mbn`

- Purpose: ADSP firmware loaded by the `remoteproc-adsp` node
  (`qcom,sdm845-adsp-pas`) and required by the `q6afe`/`q6asm` audio
  stack. Without it the ADSP never boots and the sound card stays in
  deferred probe.
- Size: 10,819,684 bytes.
- SHA-256: `852a27951da525bb5988551bdcb35558750f3ef3d251d217b3a8d336d58a8254`.
- Source: extracted from the Windows installation of the device that owns
  the firmware.

### License / redistribution

This is proprietary Qualcomm/Samsung firmware. It is **not** covered by
the repository license and is not an open-source component. It is kept in
this branch at the device owner's request so the repository owner can
decide whether to keep it. Do not redistribute it without permission from
the rights holder; if you do not want it in the repository, drop this
branch or remove the file.

### Install

```bash
sudo install -D -m 0644 qcom/sdm850/samsung/w737/qcadsp850.mbn \
    /lib/firmware/qcom/sdm850/samsung/w737/qcadsp850.mbn
sudo update-initramfs -u
```

`gb2-firmware check` reports whether the image is present.
