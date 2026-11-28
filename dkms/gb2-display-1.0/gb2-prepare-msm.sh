#!/bin/sh
# DKMS PRE_BUILD for gb2-display: msm must match the target kernel's DRM
# API (Debian 6.12.x stable updates carry newer DRM). The shipped msm tree
# is 6.12.107; for any other kernel, take drivers/gpu/drm/msm from the
# matching linux-source-6.12 and apply the W737 patches.
set -eu
kv=$1; base=${kv%%+*}; base=${base%%-*}
[ "$base" = "6.12.107" ] && { echo "gb2-display: shipped msm (6.12.107)"; exit 0; }
tar=/usr/src/linux-source-6.12.tar.xz
[ -f "$tar" ] || { echo "gb2-display: install linux-source-6.12 ($base) to build msm" >&2; exit 1; }
sv=$(dpkg-query -W -f '${Version}' linux-source-6.12); sv=${sv%%-*}
if [ "$sv" != "$base" ]; then
	case "$sv:$base" in
		6.12.*:6.12.*) echo "gb2-display: using linux-source $sv for kernel $base" >&2 ;;
		*) echo "gb2-display: linux-source-6.12 is $sv, kernel is $base" >&2; exit 1 ;;
	esac
fi
rm -rf drm/msm drm_crtc_internal.h
mkdir -p drm
tar -xJf "$tar" -C drm --strip-components=4 linux-source-6.12/drivers/gpu/drm/msm
tar -xJf "$tar" -C . --strip-components=4 linux-source-6.12/drivers/gpu/drm/drm_crtc_internal.h
python3 patches/patch-dsi-10nm-handoff.py drm/msm/dsi/phy/dsi_phy_10nm.c
python3 patches/patch-msm-gamma-pcc.py drm/msm
sed -i 's,^#define TRACE_INCLUDE_PATH \.\./\.\./drivers/gpu/drm/msm$,#define TRACE_INCLUDE_PATH .,' \
	drm/msm/msm_gpu_trace.h drm/msm/msm_atomic_trace.h
echo "gb2-display: msm from linux-source $sv with W737 patches"
