/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

#define FPI_TYPE_DEVICE_EGISTZ (fpi_device_egistz_get_type ())
G_DECLARE_FINAL_TYPE (FpiDeviceEgisTz, fpi_device_egistz, FPI, DEVICE_EGISTZ,
                      FpDevice)

G_END_DECLS
