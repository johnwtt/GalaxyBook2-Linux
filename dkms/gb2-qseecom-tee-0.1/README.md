# GB2 QSEECOM listener bridge (prototype)

This DKMS module provides the Linux TEE client and privileged supplicant
devices needed by `qsee-supplicant`. It is deliberately attach-only: sessions
resolve an already resident QSEE application, and the privileged open-session
path rejects firmware-image loading. Do not add MBN/MDT loading to this
W737-specific prototype.

The module is not sufficient by itself. It requires the matching 6.12.107
kernel-core listener patch in `kernel-deb612/qseecom-patch-work/modified/`:

* `qcom_scm_qseecom_app_send()` must service bounded QSEE OS listener requests
  while holding the existing global QSEECOM call lock.
* SCM listener registration/unregistration entry points must be exported for
  this module.
* The optional TEE `close_context` callback is needed on 6.12 so a stopped or
  crashed supplicant can withdraw its listeners before TEE shared-memory
  references keep its context alive.

The listener callback waits at most ten seconds for the userspace supplicant.
The kernel-core path answers unknown listener IDs with failure, rejects
malformed listener responses, limits callback rounds, and reports
`BLOCKED_ON_LISTENER` as `-EBUSY`. A callback runs under the global QSEECOM
lock, so it must never issue another SCM request.

The TEE module creates its own platform device because the stock 6.12 SCM
allowlist skips unvalidated machines. That does not enable the stock
`qcom_qseecom` device or broaden the built-in allowlist. Keep
`qsee-supplicant` enabled without enabling `qsee-app-loader`; Egisfp64 is
firmware-loaded on this device.

This is a prototype until the matching kernel and module are boot-tested with
the live W737 device and secure-storage recovery behavior has been audited.
