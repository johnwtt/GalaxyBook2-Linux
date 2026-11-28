# gb2-ipa DKMS candidate

This is the Linux 6.12.107 Qualcomm IPA driver with the W737 IPA 3.5.1
bring-up candidate described in `patches/0004-gb2-ipa-w737-reset-and-clkon.patch`.
It builds the in-tree composite `ipa.ko` as a DKMS module so the device does
not receive a hand-installed `.ko`.

Device-specific changes:

- Pulse IPA 3.5.1 software reset at register offset `0x40` for 1–1.5 ms
  before baseline hardware configuration.
- Apply `CLKON_MISC` ungating on IPA 3.5.1.
- Enable DCD in the shared `ipa_setup()` after GSI readiness, including the
  modem-loader path, rather than before PAS authentication.
- Log the IPA reserved image base/size and the PAS-15 authentication boundary.

This is a test candidate, not a confirmed fix. The driver still requires a
guarded one-shot boot test with the known-good GRUB entry as fallback. Never
make the test entry the persistent default based solely on a successful bind;
confirm stable setup and data-path behavior first.
