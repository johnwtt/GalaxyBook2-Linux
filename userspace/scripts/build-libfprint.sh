#!/bin/sh
# Copy the egistz driver into a libfprint 1.94.9 tree, apply the meson entry
# and build it. Run as the normal user; install with sudo.
set -e

if [ -z "$1" ]; then
	echo "usage: $0 /path/to/libfprint-1.94.9"
	exit 1
fi

LF=$1
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)

test -f "$LF/libfprint/meson.build" || { echo "not a libfprint tree"; exit 1; }

mkdir -p "$LF/libfprint/drivers/egistz"
cp "$ROOT/libfprint/egistz/egistz.c" "$ROOT/libfprint/egistz/egistz.h" \
	"$LF/libfprint/drivers/egistz/"

patch -d "$LF" -p1 < "$ROOT/patches/0002-libfprint-1.94.9-meson-egistz.patch"

meson setup "$LF/build-egistz" "$LF" \
	-Ddrivers=egistz -Dintrospection=false -Ddoc=false --prefix=/usr
ninja -C "$LF/build-egistz"

echo
echo "Build finished. Back up the system library, then install:"
echo "  sudo cp -a /usr/lib/aarch64-linux-gnu/libfprint-2.so.2.0.0 /var/backups/"
echo "  sudo ninja -C $LF/build-egistz install"
echo "  sudo ldconfig"
echo "  sudo systemctl restart fprintd"
