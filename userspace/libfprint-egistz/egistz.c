/*
 * Egis ET510 fingerprint driver for the Samsung Galaxy Book2 (SM-W737).
 *
 * The sensor and all biometric logic live in the Egisfp64 QSEE trusted
 * application; Linux only ferries WBF command buffers through /dev/egisfp.
 * This driver implements enroll/identify/delete on top of that, storing the
 * TA's per-print identity and template record in the FpPrint data blob.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#define FP_COMPONENT "egistz"

#include "drivers_api.h"
#include "egistz.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define EGISTZ_DEFAULT_DEV "/dev/egisfp"
#define EGISTZ_MAX_REQ 0x2000
#define EGISTZ_MAX_RSP 0x1000
#define EGISTZ_CAPTURE_ID_LEN 0x30
#define EGISTZ_RECORD_LEN 0x28
#define EGISTZ_IDENTITY_LEN 16
#define EGISTZ_PRINT_DATA_LEN (EGISTZ_IDENTITY_LEN + EGISTZ_RECORD_LEN)

#define CMD_QUERY_INFO 0x0000
#define CMD_LAST_ERROR 0x0001
#define CMD_SENSOR_QUERY_INFO 0x10000
#define CMD_SENSOR_CLEANUP 0x10001
#define CMD_SENSOR_QUERY_STATE 0x10002
#define CMD_SENSOR_POWER_OFF 0x10003
#define CMD_SENSOR_IDLE 0x10004
#define CMD_SENSOR_DETECT_ON 0x10005
#define CMD_SENSOR_DETECT_OFF 0x10006
#define CMD_SENSOR_CAPTURE_ON 0x10007
#define CMD_SENSOR_CAPTURE_OFF 0x10008
#define CMD_ALGO_QUERY_INFO 0x20000
#define CMD_ALGO_CLEANUP 0x20001
#define CMD_ALGO_ACCEPT_SAMPLE 0x20002
#define CMD_ALGO_ENROLL_BEGIN 0x20003
#define CMD_ALGO_ENROLL_UPDATE 0x20004
#define CMD_ALGO_ENROLL_CHECK 0x20005
#define CMD_ALGO_ENROLL_END 0x20006
#define CMD_ALGO_CREATE_KEY 0x20007
#define CMD_ALGO_IDENTIFY 0x20008
#define CMD_DB_QUERY_INFO 0x30000
#define CMD_DB_CLEANUP 0x30001
#define CMD_DB_CREATE 0x30005
#define CMD_DB_OPEN 0x30006
#define CMD_DB_CLOSE 0x30007
#define CMD_DB_DELETE 0x30008
#define CMD_DB_DELETE_RECORD 0x30009

/* Fixed database GUID, identical to the one the Windows driver uses. */
static const guint8 egistz_db_guid[16] = {
  0xef, 0x22, 0xc0, 0xaa, 0xc0, 0xe3, 0xba, 0x45,
  0x87, 0x15, 0x66, 0xf9, 0x51, 0x65, 0x00, 0xca,
};

#define EGISTZ_XFER_IOC ((1u << 30) | (24u << 16) | ((guint)('E') << 8) | 1u)

struct egistz_xfer
{
  guint64 req;
  guint64 rsp;
  guint32 req_len;
  guint32 rsp_len;
} __attribute__((packed));

struct _FpiDeviceEgisTz
{
  FpDevice parent;
  gchar *path;
  int fd;
  GMutex lock;
};

G_DEFINE_TYPE (FpiDeviceEgisTz, fpi_device_egistz, FP_TYPE_DEVICE);

static void
put_le16 (guint8 *p, guint16 v)
{
  p[0] = v & 0xff;
  p[1] = v >> 8;
}

static guint16
get_le16 (const guint8 *p)
{
  return p[0] | (p[1] << 8);
}

static void
put_le32 (guint8 *p, guint32 v)
{
  p[0] = v & 0xff;
  p[1] = (v >> 8) & 0xff;
  p[2] = (v >> 16) & 0xff;
  p[3] = (v >> 24) & 0xff;
}

static guint32
get_le32 (const guint8 *p)
{
  return p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24);
}

static gboolean
egistz_xfer (FpiDeviceEgisTz *self, const guint8 *req, gsize req_len,
             guint8 *rsp, gsize rsp_len, GError **error)
{
  struct egistz_xfer x = {
    .req = (guintptr) req,
    .rsp = (guintptr) rsp,
    .req_len = req_len,
    .rsp_len = rsp_len,
  };

  if (ioctl (self->fd, EGISTZ_XFER_IOC, &x) < 0)
    {
      g_set_error (error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "egisfp transfer failed: %s", g_strerror (errno));
      return FALSE;
    }
  return TRUE;
}

/* Run one WBF command. Returns FALSE on transport failure or nonzero status. */
static gboolean
egistz_cmd (FpiDeviceEgisTz *self, guint32 cmd,
            const guint8 *payload, gsize payload_len,
            guint8 *rsp, gsize rsp_len, GError **error)
{
  guint8 req[EGISTZ_MAX_REQ] = { 0 };
  gsize req_len = 8 + payload_len;
  guint32 status;

  /* The TA rejects requests shorter than 12 bytes (size+cmd+one word). */
  if (req_len < 12)
    req_len = 12;
  if (req_len > EGISTZ_MAX_REQ)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "egisfp request too large");
      return FALSE;
    }

  put_le32 (req, req_len);
  put_le32 (req + 4, cmd);
  if (payload_len)
    memcpy (req + 8, payload, payload_len);

  if (!egistz_xfer (self, req, req_len, rsp, rsp_len, error))
    return FALSE;

  status = get_le32 (rsp + 4);
  if (status != 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "egisfp command 0x%x failed with status %u", cmd, status);
      return FALSE;
    }
  return TRUE;
}

static void
egistz_last_error (FpiDeviceEgisTz *self, const gchar *what)
{
  guint8 rsp[EGISTZ_MAX_RSP] = { 0 };
  guint8 req[12] = { 0 };

  put_le32 (req, 12);
  put_le32 (req + 4, CMD_LAST_ERROR);
  if (egistz_xfer (self, req, sizeof (req), rsp, sizeof (rsp), NULL))
    fp_dbg ("%s: %s", what, (const char *) rsp + 0x14);
}

static gboolean
egistz_db_open (FpiDeviceEgisTz *self, GError **error)
{
  guint8 rsp[64] = { 0 };

  /* Create may fail with BUSY when the database already exists, and the
   * very first create after a fresh SFS store may need a second try.
   * Only opening the database is a hard requirement. */
  egistz_cmd (self, CMD_DB_CREATE, egistz_db_guid, 16,
              rsp, sizeof (rsp), NULL);
  egistz_cmd (self, CMD_DB_CREATE, egistz_db_guid, 16,
              rsp, sizeof (rsp), NULL);
  if (!egistz_cmd (self, CMD_DB_OPEN, egistz_db_guid, 16,
                   rsp, sizeof (rsp), error))
    {
      egistz_last_error (self, "db open");
      return FALSE;
    }

  return TRUE;
}

/* --- capture ------------------------------------------------------------ */

static gboolean
egistz_capture (FpiDeviceEgisTz *self, guint8 *capture_id, GError **error)
{
  guint8 rsp[EGISTZ_MAX_RSP] = { 0 };
  guint32 len, off;

  fpi_device_report_finger_status (FP_DEVICE (self), FP_FINGER_STATUS_NEEDED);

  /* Wait for the user to place the finger. fprintd prompts asynchronously,
   * so a single probe is far too early. */
  for (int attempt = 0; attempt < 60; attempt++)
    {
      g_clear_error (error);
      memset (rsp, 0, sizeof (rsp));

      /* Best effort: make sure the sensor is not stuck in a previous capture. */
      egistz_cmd (self, CMD_SENSOR_DETECT_OFF, NULL, 0, rsp, sizeof (rsp), NULL);
      if (!egistz_cmd (self, CMD_SENSOR_CAPTURE_ON, NULL, 0,
                       rsp, sizeof (rsp), NULL))
        {
          g_usleep (100000);
          continue;
        }

      len = get_le16 (rsp + 0x10);
      off = get_le16 (rsp + 0x12);
      if (len == EGISTZ_CAPTURE_ID_LEN && off + len <= sizeof (rsp))
        {
          fpi_device_report_finger_status (FP_DEVICE (self),
                                           FP_FINGER_STATUS_PRESENT);
          memcpy (capture_id, rsp + off, len);
          return TRUE;
        }

      g_usleep (100000);
    }

  fpi_device_report_finger_status (FP_DEVICE (self), FP_FINGER_STATUS_NONE);
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                       "finger not detected");
  return FALSE;
}

static gboolean
egistz_accept_sample (FpiDeviceEgisTz *self, const guint8 *capture_id,
                      GError **error)
{
  guint8 req[EGISTZ_MAX_REQ] = { 0 };
  guint8 rsp[EGISTZ_MAX_RSP] = { 0 };
  const guint32 off = 0x10;

  put_le32 (req, off + EGISTZ_CAPTURE_ID_LEN);
  put_le32 (req + 4, CMD_ALGO_ACCEPT_SAMPLE);
  put_le16 (req + 8, EGISTZ_CAPTURE_ID_LEN);
  put_le16 (req + 10, off);
  memcpy (req + off, capture_id, EGISTZ_CAPTURE_ID_LEN);

  if (!egistz_xfer (self, req, off + EGISTZ_CAPTURE_ID_LEN,
                    rsp, sizeof (rsp), error))
    return FALSE;
  if (get_le32 (rsp + 4) != 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "sample rejected");
      return FALSE;
    }
  return TRUE;
}

/* --- enroll ------------------------------------------------------------- */

static gboolean
egistz_enroll_begin (FpiDeviceEgisTz *self, GError **error)
{
  guint8 rsp[64] = { 0 };
  return egistz_cmd (self, CMD_ALGO_ENROLL_BEGIN, NULL, 0, rsp, sizeof (rsp), error);
}

static gboolean
egistz_enroll_update (FpiDeviceEgisTz *self, gboolean *done, GError **error)
{
  guint8 rsp[64] = { 0 };

  if (!egistz_cmd (self, CMD_ALGO_ENROLL_UPDATE, NULL, 0,
                   rsp, sizeof (rsp), error))
    return FALSE;
  /* +8 is the TA's enrollment progress code: 1 means coverage > 99%. */
  *done = get_le32 (rsp + 8) == 1;
  return TRUE;
}

static gboolean
egistz_enroll_end (FpiDeviceEgisTz *self, const guint8 *identity,
                   guint8 *record, GError **error)
{
  guint8 req[EGISTZ_MAX_REQ] = { 0 };
  guint8 rsp[EGISTZ_MAX_RSP] = { 0 };
  const guint32 appid_off = 0x20;
  const guint32 off = 0x30;
  guint32 len, roff;

  /* The TA requires a database app identity when committing a template.
   * Without it EnrollEnd succeeds, but Identify later fails with
   * manager_get_app_identity (the per-database WBF.bin stays empty).
   * The identity is database-wide, so a fixed value is enough. */
  static const guint8 app_id[EGISTZ_IDENTITY_LEN] = {
    0x45, 0x67, 0x69, 0x73, 0x54, 0x7a, 0x2d, 0x45,
    0x54, 0x35, 0x31, 0x30, 0x2d, 0x57, 0x42, 0x46,
  };

  put_le32 (req, off + EGISTZ_IDENTITY_LEN);
  put_le32 (req + 4, CMD_ALGO_ENROLL_END);
  put_le32 (req + 8, 1);
  put_le16 (req + 0x0c, EGISTZ_IDENTITY_LEN);
  put_le16 (req + 0x0e, appid_off);
  put_le16 (req + 0x10, EGISTZ_IDENTITY_LEN);
  put_le16 (req + 0x12, off);
  put_le32 (req + 0x14, 0);
  memcpy (req + appid_off, app_id, EGISTZ_IDENTITY_LEN);
  memcpy (req + off, identity, EGISTZ_IDENTITY_LEN);

  if (!egistz_xfer (self, req, off + EGISTZ_IDENTITY_LEN, rsp, sizeof (rsp), error))
    return FALSE;
  if (get_le32 (rsp + 4) != 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "enrollment commit failed");
      return FALSE;
    }

  len = get_le16 (rsp + 8);
  roff = get_le16 (rsp + 10);
  if (len != EGISTZ_RECORD_LEN || roff + len > sizeof (rsp))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "unexpected enrollment response");
      return FALSE;
    }
  memcpy (record, rsp + roff, len);
  return TRUE;
}

/* --- identify ----------------------------------------------------------- */

static gboolean
egistz_identify_record (FpiDeviceEgisTz *self, const guint8 *capture_id,
                        guint8 *record, GError **error)
{
  guint8 req[EGISTZ_MAX_REQ] = { 0 };
  guint8 rsp[EGISTZ_MAX_RSP] = { 0 };
  guint32 len, off;

  put_le32 (req, 0x18);
  put_le32 (req + 4, CMD_ALGO_IDENTIFY);
  /* No HMAC input, no identity filter: match against every stored print. */
  put_le32 (req + 0x14, 0);

  if (!egistz_xfer (self, req, 0x18, rsp, sizeof (rsp), error))
    return FALSE;
  if (get_le32 (rsp + 4) != 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                           "no matching fingerprint");
      return FALSE;
    }

  len = get_le16 (rsp + 0x18);
  off = get_le16 (rsp + 0x1a);
  if (len != EGISTZ_RECORD_LEN || off + len > sizeof (rsp))
    {
      /* An empty database returns success without a record: no match. */
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                           "no matching fingerprint");
      return FALSE;
    }
  memcpy (record, rsp + off, len);
  return TRUE;
}

/* --- print data --------------------------------------------------------- */

static GVariant *
egistz_pack_print_data (const guint8 *identity, const guint8 *record)
{
  guint8 data[EGISTZ_PRINT_DATA_LEN];

  memcpy (data, identity, EGISTZ_IDENTITY_LEN);
  memcpy (data + EGISTZ_IDENTITY_LEN, record, EGISTZ_RECORD_LEN);

  return g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, data,
                                    sizeof (data), 1);
}

static gboolean
egistz_unpack_print_data (FpPrint *print, guint8 *identity, guint8 *record)
{
  g_autoptr(GVariant) data = NULL;
  g_autoptr(GVariant) bytes = NULL;
  const guint8 *raw;
  gsize len;

  g_object_get (print, "fpi-data", &data, NULL);
  if (!data || !g_variant_check_format_string (data, "(@ay)", FALSE))
    return FALSE;

  g_variant_get (data, "(@ay)", &bytes);
  raw = g_variant_get_fixed_array (bytes, &len, 1);
  if (len != EGISTZ_PRINT_DATA_LEN)
    return FALSE;

  memcpy (identity, raw, EGISTZ_IDENTITY_LEN);
  memcpy (record, raw + EGISTZ_IDENTITY_LEN, EGISTZ_RECORD_LEN);
  return TRUE;
}

static void
egistz_probe (FpDevice *device)
{
  const gchar *env = fpi_device_get_virtual_env (device);
  const gchar *path = env && *env ? env : EGISTZ_DEFAULT_DEV;

  if (access (path, R_OK | W_OK) != 0)
    {
      g_autoptr(GError) error = NULL;
      g_set_error (&error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "cannot access %s: %s", path, g_strerror (errno));
      fpi_device_probe_complete (device, NULL, NULL, g_steal_pointer (&error));
      return;
    }

  fpi_device_probe_complete (device, "egistz", "Egis ET510 (QSEE)", NULL);
}

/* --- open/close --------------------------------------------------------- */

static void
egistz_open (FpDevice *device)
{
  FpiDeviceEgisTz *self = FPI_DEVICE_EGISTZ (device);
  g_autoptr(GError) error = NULL;
  const gchar *env;

  env = fpi_device_get_virtual_env (device);
  self->path = g_strdup (env && *env ? env : EGISTZ_DEFAULT_DEV);

  self->fd = open (self->path, O_RDWR | O_CLOEXEC);
  if (self->fd < 0)
    {
      g_set_error (&error, G_IO_ERROR, g_io_error_from_errno (errno),
                   "cannot open %s: %s", self->path, g_strerror (errno));
      fpi_device_open_complete (device, g_steal_pointer (&error));
      return;
    }

  if (!egistz_db_open (self, &error))
    {
      close (self->fd);
      self->fd = -1;
      fpi_device_open_complete (device, g_steal_pointer (&error));
      return;
    }

  fpi_device_open_complete (device, NULL);
}

static void
egistz_close (FpDevice *device)
{
  FpiDeviceEgisTz *self = FPI_DEVICE_EGISTZ (device);
  guint8 rsp[64] = { 0 };

  if (self->fd >= 0)
    {
      egistz_cmd (self, CMD_SENSOR_CAPTURE_OFF, NULL, 0, rsp, sizeof (rsp), NULL);
      egistz_cmd (self, CMD_SENSOR_IDLE, NULL, 0, rsp, sizeof (rsp), NULL);
      close (self->fd);
      self->fd = -1;
    }
  g_clear_pointer (&self->path, g_free);
  fpi_device_close_complete (device, NULL);
}

/* --- enrollment action -------------------------------------------------- */

typedef struct
{
  FpPrint *print;
  GError *error;
} EnrollData;

static gboolean
enroll_progress_idle (gpointer user_data)
{
  FpDevice *device = user_data;
  gint stage = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (device), "stage"));

  /* The print is only passed on enroll_complete(); passing it on every
   * progress step makes fprintd's refcounting trip over itself. */
  fpi_device_enroll_progress (device, stage, NULL, NULL);
  return G_SOURCE_REMOVE;
}

static void
enroll_task (GTask *task, gpointer source, gpointer task_data,
             GCancellable *cancellable)
{
  FpDevice *device = source;
  FpiDeviceEgisTz *self = FPI_DEVICE_EGISTZ (device);
  EnrollData *data = task_data;
  guint8 identity[EGISTZ_IDENTITY_LEN];
  guint8 record[EGISTZ_RECORD_LEN];
  guint8 capture_id[EGISTZ_CAPTURE_ID_LEN];

  for (guint i = 0; i < EGISTZ_IDENTITY_LEN; i++)
    identity[i] = g_random_int_range (0, 256);

  if (!egistz_enroll_begin (self, &data->error))
    goto fail;

  /* The ET510 needs a continuous stream of frames while the finger is
   * rolled over the sensor. Keep capturing until the TA reports that the
   * template has reached full coverage (progress code 1). */
  {
    gboolean done = FALSE;
    gint64 deadline = g_get_monotonic_time () + 45 * G_TIME_SPAN_SECOND;

    for (int stage = 0; stage < 150; stage++)
      {
        if (g_cancellable_is_cancelled (cancellable))
          {
            g_set_error_literal (&data->error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                 "cancelled");
            goto fail;
          }

        if (g_get_monotonic_time () > deadline)
          {
            g_set_error_literal (&data->error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                                 "fingerprint enrollment timed out");
            goto fail;
          }

        if (!egistz_capture (self, capture_id, &data->error))
          {
            /* Capture already waits for a finger; retry until deadline. */
            g_clear_error (&data->error);
            continue;
          }
        if (!egistz_accept_sample (self, capture_id, &data->error))
          {
            g_clear_error (&data->error);
            g_usleep (50000);
            continue;
          }
        if (!egistz_enroll_update (self, &done, &data->error))
          goto fail;

        if ((stage % 4) == 0)
          {
            g_object_set_data (G_OBJECT (device), "stage",
                               GINT_TO_POINTER (MIN (stage / 20 + 1, 5)));
            g_idle_add (enroll_progress_idle, device);
          }

        if (done)
          break;
      }

    if (!done)
      {
        g_set_error_literal (&data->error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT,
                             "fingerprint enrollment did not reach full coverage");
        goto fail;
      }
  }

  if (!egistz_enroll_end (self, identity, record, &data->error))
    goto fail;

  {
    fpi_print_set_type (data->print, FPI_PRINT_RAW);
    fpi_print_set_device_stored (data->print, FALSE);
    /* Both g_variant_new() and g_object_set() consume floating variants;
     * do not unref them from here. */
    g_object_set (data->print, "fpi-data",
                  g_variant_new ("(@ay)",
                                 egistz_pack_print_data (identity, record)),
                  NULL);
  }

  g_task_return_boolean (task, TRUE);
  return;

fail:
  g_task_return_error (task, g_steal_pointer (&data->error));
}

static void
enroll_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
  FpDevice *device = FP_DEVICE (source);
  g_autoptr(GError) error = NULL;
  EnrollData *data = g_task_get_task_data (G_TASK (res));

  if (!g_task_propagate_boolean (G_TASK (res), &error))
    fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
  else
    fpi_device_enroll_complete (device, g_object_ref (data->print), NULL);
}

static void
egistz_enroll (FpDevice *device)
{
  g_autoptr(GTask) task = NULL;
  EnrollData *data;

  data = g_new0 (EnrollData, 1);
  fpi_device_get_enroll_data (device, &data->print);

  task = g_task_new (device, fpi_device_get_cancellable (device), enroll_done, NULL);
  g_task_set_task_data (task, data, g_free);
  g_task_run_in_thread (task, enroll_task);
}

/* --- identify / verify -------------------------------------------------- */

typedef struct
{
  GPtrArray *gallery;
  FpPrint *match;
  GError *error;
} IdentifyData;

static void
identify_task (GTask *task, gpointer source, gpointer task_data,
               GCancellable *cancellable)
{
  FpDevice *device = source;
  FpiDeviceEgisTz *self = FPI_DEVICE_EGISTZ (device);
  IdentifyData *data = task_data;
  guint8 capture_id[EGISTZ_CAPTURE_ID_LEN];
  guint8 record[EGISTZ_RECORD_LEN];

  if (!egistz_capture (self, capture_id, &data->error))
    goto fail;
  if (!egistz_accept_sample (self, capture_id, &data->error))
    goto fail;

  if (!egistz_identify_record (self, capture_id, record, &data->error))
    {
      /* "No match" is a regular identify result, not a failure. */
      if (g_error_matches (data->error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
        {
          g_clear_error (&data->error);
          g_task_return_boolean (task, TRUE);
          return;
        }
      goto fail;
    }

  for (guint i = 0; i < data->gallery->len; i++)
    {
      FpPrint *print = g_ptr_array_index (data->gallery, i);
      guint8 identity[EGISTZ_IDENTITY_LEN];
      guint8 stored[EGISTZ_RECORD_LEN];

      if (!egistz_unpack_print_data (print, identity, stored))
        continue;
      if (memcmp (stored, record, EGISTZ_RECORD_LEN) == 0)
        {
          data->match = g_object_ref (print);
          break;
        }
    }

  g_task_return_boolean (task, TRUE);
  return;

fail:
  g_task_return_error (task, g_steal_pointer (&data->error));
}

static void
identify_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
  FpDevice *device = FP_DEVICE (source);
  IdentifyData *data = g_task_get_task_data (G_TASK (res));
  g_autoptr(GError) error = NULL;

  if (!g_task_propagate_boolean (G_TASK (res), &error))
    {
      if (fpi_device_get_current_action (device) == FPI_DEVICE_ACTION_VERIFY)
        {
          fpi_device_verify_report (device, FPI_MATCH_FAIL, NULL, NULL);
          fpi_device_verify_complete (device, g_steal_pointer (&error));
        }
      else
        fpi_device_identify_complete (device, g_steal_pointer (&error));
      return;
    }

  if (!data->match)
    {
      if (fpi_device_get_current_action (device) == FPI_DEVICE_ACTION_VERIFY)
        {
          fpi_device_verify_report (device, FPI_MATCH_FAIL, NULL, NULL);
          fpi_device_verify_complete (device, NULL);
        }
      else
        {
          fpi_device_identify_report (device, NULL, NULL, NULL);
          fpi_device_identify_complete (device, NULL);
        }
      return;
    }

  if (fpi_device_get_current_action (device) == FPI_DEVICE_ACTION_VERIFY)
    {
      fpi_device_verify_report (device, FPI_MATCH_SUCCESS, data->match, NULL);
      fpi_device_verify_complete (device, NULL);
    }
  else
    {
      fpi_device_identify_report (device, data->match, NULL, NULL);
      fpi_device_identify_complete (device, NULL);
    }
}

static void
egistz_identify (FpDevice *device)
{
  IdentifyData *data = g_new0 (IdentifyData, 1);
  g_autoptr(GTask) task = NULL;

  fpi_device_get_identify_data (device, &data->gallery);
  data->gallery = g_ptr_array_ref (data->gallery);

  task = g_task_new (device, fpi_device_get_cancellable (device), identify_done, NULL);
  g_task_set_task_data (task, data, NULL);
  g_task_run_in_thread (task, identify_task);
}

static void
egistz_verify (FpDevice *device)
{
  IdentifyData *data = g_new0 (IdentifyData, 1);
  g_autoptr(GTask) task = NULL;
  FpPrint *print = NULL;

  fpi_device_get_verify_data (device, &print);
  data->gallery = g_ptr_array_new_with_free_func (g_object_unref);
  if (print)
    g_ptr_array_add (data->gallery, g_object_ref (print));

  task = g_task_new (device, fpi_device_get_cancellable (device), identify_done, NULL);
  g_task_set_task_data (task, data, NULL);
  g_task_run_in_thread (task, identify_task);
}

/* --- delete / clear ----------------------------------------------------- */

typedef struct
{
  guint8 identity[EGISTZ_IDENTITY_LEN];
  gboolean clear;
  GError *error;
} DeleteData;

static void
delete_task (GTask *task, gpointer source, gpointer task_data,
             GCancellable *cancellable)
{
  FpDevice *device = source;
  FpiDeviceEgisTz *self = FPI_DEVICE_EGISTZ (device);
  DeleteData *data = task_data;
  guint8 rsp[64] = { 0 };

  if (data->clear)
    {
      if (!egistz_cmd (self, CMD_DB_DELETE, egistz_db_guid, 16,
                       rsp, sizeof (rsp), &data->error))
        goto fail;
      if (!egistz_db_open (self, &data->error))
        goto fail;
    }
  else
    {
      guint8 req[EGISTZ_MAX_REQ] = { 0 };
      const guint32 off = 0x18;

      put_le32 (req, off + EGISTZ_IDENTITY_LEN);
      put_le32 (req + 4, CMD_DB_DELETE_RECORD);
      put_le16 (req + 8, EGISTZ_IDENTITY_LEN);
      put_le16 (req + 10, off);
      put_le32 (req + 0xc, 0);
      memcpy (req + off, data->identity, EGISTZ_IDENTITY_LEN);
      if (!egistz_xfer (self, req, off + EGISTZ_IDENTITY_LEN,
                        rsp, sizeof (rsp), &data->error))
        goto fail;
      if (get_le32 (rsp + 4) != 0 &&
          get_le32 (rsp + 4) != 8) /* NOENT is not an error */
        {
          g_set_error_literal (&data->error, G_IO_ERROR, G_IO_ERROR_FAILED,
                               "delete failed");
          goto fail;
        }
    }

  g_task_return_boolean (task, TRUE);
  return;
fail:
  g_task_return_error (task, g_steal_pointer (&data->error));
}

static void
delete_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
  FpDevice *device = FP_DEVICE (source);
  g_autoptr(GError) error = NULL;
  gboolean clear = GPOINTER_TO_INT (user_data);

  if (!g_task_propagate_boolean (G_TASK (res), &error))
    {
      if (clear)
        fpi_device_clear_storage_complete (device, g_steal_pointer (&error));
      else
        fpi_device_delete_complete (device, g_steal_pointer (&error));
      return;
    }

  if (clear)
    fpi_device_clear_storage_complete (device, NULL);
  else
    fpi_device_delete_complete (device, NULL);
}

static void
egistz_delete (FpDevice *device)
{
  DeleteData *data = g_new0 (DeleteData, 1);
  g_autoptr(GTask) task = NULL;
  FpPrint *print = NULL;
  guint8 record[EGISTZ_RECORD_LEN];

  fpi_device_get_delete_data (device, &print);
  if (!print || !egistz_unpack_print_data (print, data->identity, record))
    {
      fpi_device_delete_complete (device,
                                  fpi_device_error_new (FP_DEVICE_ERROR_DATA_INVALID));
      g_free (data);
      return;
    }

  task = g_task_new (device, fpi_device_get_cancellable (device), delete_done,
                     GINT_TO_POINTER (0));
  g_task_set_task_data (task, data, g_free);
  g_task_run_in_thread (task, delete_task);
}

/* --- class -------------------------------------------------------------- */

static const FpIdEntry id_table[] = {
  { .virtual_envvar = "FP_EGISTZ" },
  { .virtual_envvar = NULL },
};

static void
fpi_device_egistz_init (FpiDeviceEgisTz *self)
{
  g_mutex_init (&self->lock);
  self->fd = -1;
}

static void
fpi_device_egistz_finalize (GObject *object)
{
  FpiDeviceEgisTz *self = FPI_DEVICE_EGISTZ (object);

  g_mutex_clear (&self->lock);
  g_clear_pointer (&self->path, g_free);

  G_OBJECT_CLASS (fpi_device_egistz_parent_class)->finalize (object);
}

static void
fpi_device_egistz_class_init (FpiDeviceEgisTzClass *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->finalize = fpi_device_egistz_finalize;

  dev_class->id = "egistz";
  dev_class->full_name = "Egis ET510 (QSEE, Galaxy Book2)";
  dev_class->type = FP_DEVICE_TYPE_VIRTUAL;
  dev_class->id_table = id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = 6;

  dev_class->probe = egistz_probe;
  dev_class->open = egistz_open;
  dev_class->close = egistz_close;
  dev_class->enroll = egistz_enroll;
  dev_class->verify = egistz_verify;
  dev_class->identify = egistz_identify;
  dev_class->delete = egistz_delete;

  fpi_device_class_auto_initialize_features (dev_class);
}
