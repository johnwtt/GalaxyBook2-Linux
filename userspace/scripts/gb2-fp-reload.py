#!/usr/bin/python3
"""Reload the Egisfp64 TA through /dev/egisfp.

The boot chain loads Egisfp64 before Linux listeners exist.  Once
qsee_listener has registered the FS/GPFS/RPMB listeners, the app has to be
shut down and loaded again so its storage initialization sees them.

GB2_EGISFP_IOC_RELOAD is _IO('E', 0x02) = 0x4502.
"""
import fcntl
import os
import sys

DEV = "/dev/egisfp"
RELOAD = 0x4502


def main() -> int:
    try:
        fd = os.open(DEV, os.O_RDWR)
    except OSError as exc:
        print(f"cannot open {DEV}: {exc}", file=sys.stderr)
        return 1
    try:
        fcntl.ioctl(fd, RELOAD)
    except OSError as exc:
        print(f"reload ioctl failed: {exc}", file=sys.stderr)
        return 1
    finally:
        os.close(fd)
    print("Egisfp64 reloaded")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
