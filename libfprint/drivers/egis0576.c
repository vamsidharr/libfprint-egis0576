/*
 * Egis Technology Inc. (aka. LighTuning) 0576 driver for libfprint
 * Copyright (C) 2026 Marcel (Sprayxe) <sprayxe.marcel@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

/*
 * The sensor is only 70x57 pixels, which yields ~12 minutiae per image: far too
 * few for NBIS/bozorth3 to tell fingers apart reliably. This driver therefore
 * does not use the image-device/NBIS path. It stores the processed sensor
 * patches from enrollment inside the print and matches by masked normalized
 * cross-correlation over translations and small rotations, as is common for
 * small area sensors.
 */

#define FP_COMPONENT "egis0576"

#include "egis0576.h"

#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include "drivers_api.h"

/* Sequence types */
typedef enum {
  SEQ_INIT,
  SEQ_REPEAT,
  SEQ_POLL,
  SEQ_IMAGE
} seq_types;

/* SSM States */
enum sm_states {
  DEV_OPEN,
  DEV_START,
  DEV_REQ,
  DEV_RESP,
  DEV_FULFILLED,
  NUM_STATES
};

#define TPL_SIZE EGIS0576_IMG_SIZE
#define PRINT_VERSION 1

/* Struct */
struct _FpDeviceEgis0576
{
  FpDevice      parent;

  gboolean      running;
  gboolean      stop;

  gboolean      has_background;
  guchar        background[EGIS0576_IMG_SIZE];

  guchar        prev[EGIS0576_IMG_SIZE];
  gboolean      have_prev;
  gboolean      need_lift;
  int           present_frames;
  int           settled_frames;

  /* Action state */
  int           enroll_stage;
  int           dup_streak;
  GByteArray   *enroll_tpls;    /* enroll_stage * TPL_SIZE int8 values */
  GError       *action_error;

  seq_types     seq_type;
  int           seq_pkt_index;
  Egis0576Pkt   last_sent_pkt;

  /* The sensor may be out of step with us (aborted transfer, failed action, fresh open) */
  gboolean      usb_dirty;
  /* Resync state (see USB recovery) */
  int           rec_reads;
  gboolean      rec_retried;
  gsize         rec_drained;
};

G_DECLARE_FINAL_TYPE (FpDeviceEgis0576, fpi_device_egis0576, FPI, DEVICE_EGIS0576, FpDevice);
G_DEFINE_TYPE (FpDeviceEgis0576, fpi_device_egis0576, FP_TYPE_DEVICE);

#define W EGIS0576_IMG_WIDTH
#define H EGIS0576_IMG_HEIGHT

/*
 * ========================
 * Capture gating
 * ========================
 */

/* Standard deviation of (img - bg) */
static double
diff_sd (const guchar *bg, const guchar *img)
{
  double s = 0, s2 = 0;

  for (int i = 0; i < EGIS0576_IMG_SIZE; i++)
    {
      double d = (double) img[i] - bg[i];
      s += d;
      s2 += d * d;
    }
  s /= EGIS0576_IMG_SIZE;
  return sqrt (MAX (0.0, s2 / EGIS0576_IMG_SIZE - s * s));
}

/* Fraction of 10x10 blocks of (img - bg) that contain ridge signal */
static double
coverage (const guchar *bg, const guchar *img)
{
  int blocks = 0, covered = 0;

  for (int by = 0; by + 10 <= H; by += 10)
    for (int bx = 0; bx + 10 <= W; bx += 10)
      {
        double s = 0, s2 = 0;
        for (int y = 0; y < 10; y++)
          for (int x = 0; x < 10; x++)
            {
              int i = (by + y) * W + bx + x;
              double d = (double) img[i] - bg[i];
              s += d;
              s2 += d * d;
            }
        s /= 100;
        blocks++;
        if (s2 / 100 - s * s > EGIS0576_BLOCK_VAR)
          covered++;
      }
  return (double) covered / blocks;
}

/* Mean absolute change between two frames, with each frame's mean removed */
static double
motion (const guchar *a, const guchar *b)
{
  double ma = 0, mb = 0, m = 0;

  for (int i = 0; i < EGIS0576_IMG_SIZE; i++)
    {
      ma += a[i];
      mb += b[i];
    }
  ma /= EGIS0576_IMG_SIZE;
  mb /= EGIS0576_IMG_SIZE;
  for (int i = 0; i < EGIS0576_IMG_SIZE; i++)
    m += fabs ((a[i] - ma) - (b[i] - mb));
  return m / EGIS0576_IMG_SIZE;
}

/*
 * ========================
 * Template extraction
 * ========================
 */

/*
 * Average two settled frames, subtract the background, remove the local mean
 * (9x9 box), smooth lightly (gaussian, sigma 0.7) and normalize to zero mean,
 * unit variance. Stored as int8 with a scale of EGIS0576_TPL_SCALE.
 */
static void
make_template (const guchar *bg, const guchar *a, const guchar *b, gint8 *tpl)
{
  float diff[TPL_SIZE], hp[TPL_SIZE], tmp[TPL_SIZE], sm[TPL_SIZE];
  const float k[5] = { 0.0169f, 0.3604f, 1.0f, 0.3604f, 0.0169f };
  const int r = 4;

  for (int i = 0; i < TPL_SIZE; i++)
    diff[i] = ((float) a[i] + b[i]) / 2.0f - bg[i];

  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      {
        float s = 0;
        for (int dy = -r; dy <= r; dy++)
          for (int dx = -r; dx <= r; dx++)
            {
              int yy = CLAMP (y + dy, 0, H - 1), xx = CLAMP (x + dx, 0, W - 1);
              s += diff[yy * W + xx];
            }
        hp[y * W + x] = diff[y * W + x] - s / ((2 * r + 1) * (2 * r + 1));
      }

  /* separable gaussian, edges clamped */
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      {
        float s = 0, ws = 0;
        for (int d = -2; d <= 2; d++)
          {
            s += k[d + 2] * hp[y * W + CLAMP (x + d, 0, W - 1)];
            ws += k[d + 2];
          }
        tmp[y * W + x] = s / ws;
      }
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      {
        float s = 0, ws = 0;
        for (int d = -2; d <= 2; d++)
          {
            s += k[d + 2] * tmp[CLAMP (y + d, 0, H - 1) * W + x];
            ws += k[d + 2];
          }
        sm[y * W + x] = s / ws;
      }

  double mean = 0, var = 0;
  for (int i = 0; i < TPL_SIZE; i++)
    mean += sm[i];
  mean /= TPL_SIZE;
  for (int i = 0; i < TPL_SIZE; i++)
    var += (sm[i] - mean) * (sm[i] - mean);
  double sd = sqrt (var / TPL_SIZE) + 1e-6;

  for (int i = 0; i < TPL_SIZE; i++)
    {
      double v = (sm[i] - mean) / sd * EGIS0576_TPL_SCALE;
      tpl[i] = (gint8) CLAMP (lround (v), -127, 127);
    }
}

/*
 * ========================
 * Matching
 * ========================
 */

#define N EGIS0576_FFT_SIZE
#define NN (N * N)

typedef struct
{
  float re[NN];
  float im[NN];
} Spectrum;

static void
fft1d (float *re, float *im, int stride, gboolean inverse)
{
  /* bit reversal */
  for (int i = 1, j = 0; i < N; i++)
    {
      int bit = N >> 1;
      for (; j & bit; bit >>= 1)
        j ^= bit;
      j ^= bit;
      if (i < j)
        {
          float t = re[i * stride];
          re[i * stride] = re[j * stride];
          re[j * stride] = t;
          t = im[i * stride];
          im[i * stride] = im[j * stride];
          im[j * stride] = t;
        }
    }

  for (int len = 2; len <= N; len <<= 1)
    {
      double ang = 2 * G_PI / len * (inverse ? 1 : -1);
      float wr = cos (ang), wi = sin (ang);
      for (int i = 0; i < N; i += len)
        {
          float cr = 1, ci = 0;
          for (int j = 0; j < len / 2; j++)
            {
              int u = (i + j) * stride, v = (i + j + len / 2) * stride;
              float xr = re[v] * cr - im[v] * ci;
              float xi = re[v] * ci + im[v] * cr;
              re[v] = re[u] - xr;
              im[v] = im[u] - xi;
              re[u] += xr;
              im[u] += xi;
              float ncr = cr * wr - ci * wi;
              ci = cr * wi + ci * wr;
              cr = ncr;
            }
        }
    }
}

static void
fft2d (Spectrum *s, gboolean inverse)
{
  for (int y = 0; y < N; y++)
    fft1d (&s->re[y * N], &s->im[y * N], 1, inverse);
  for (int x = 0; x < N; x++)
    fft1d (&s->re[x], &s->im[x], N, inverse);
  if (inverse)
    for (int i = 0; i < NN; i++)
      {
        s->re[i] /= NN;
        s->im[i] /= NN;
      }
}

/* Load a W x H real image into the top-left of a zero padded spectrum and transform */
static void
spectrum_of (Spectrum *s, const float *img)
{
  memset (s, 0, sizeof (*s));
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      s->re[y * N + x] = img[y * W + x];
  fft2d (s, FALSE);
}

/* out = IFFT (A * conj (B) + i * C * conj (D)); gives two real correlations at once */
static void
correlate2 (Spectrum *out, const Spectrum *A, const Spectrum *B,
            const Spectrum *C, const Spectrum *D)
{
  for (int i = 0; i < NN; i++)
    {
      float r1 = A->re[i] * B->re[i] + A->im[i] * B->im[i];
      float i1 = A->im[i] * B->re[i] - A->re[i] * B->im[i];
      float r2 = 0, i2 = 0;
      if (C)
        {
          r2 = C->re[i] * D->re[i] + C->im[i] * D->im[i];
          i2 = C->im[i] * D->re[i] - C->re[i] * D->im[i];
        }
      out->re[i] = r1 - i2;
      out->im[i] = i1 + r2;
    }
  fft2d (out, TRUE);
}

/* Probe data for one rotation */
typedef struct
{
  Spectrum fp;        /* F(p * m) */
  Spectrum fm;        /* F(m) */
  float    ov[NN];    /* overlap count per shift */
  float    sp[NN];    /* sum of p over overlap */
  float    sp2[NN];   /* sum of p^2 over overlap */
  float    min_ov;
} ProbeRot;

typedef struct
{
  ProbeRot rot[EGIS0576_NUM_ROT];
  Spectrum ft, ft2, tmp, tmp2;
} Matcher;

static void
tpl_to_float (const gint8 *tpl, float *out)
{
  for (int i = 0; i < TPL_SIZE; i++)
    out[i] = tpl[i] / (float) EGIS0576_TPL_SCALE;
}

static Matcher *
matcher_new (const gint8 *probe_tpl)
{
  Matcher *m = g_new0 (Matcher, 1);
  float p[TPL_SIZE], pr[TPL_SIZE], mr[TPL_SIZE], ones[TPL_SIZE], pr2[TPL_SIZE];
  Spectrum *fmt = g_new0 (Spectrum, 1);
  Spectrum *fp2 = g_new0 (Spectrum, 1);

  tpl_to_float (probe_tpl, p);
  for (int i = 0; i < TPL_SIZE; i++)
    ones[i] = 1;
  spectrum_of (fmt, ones);

  for (int r = 0; r < EGIS0576_NUM_ROT; r++)
    {
      ProbeRot *pr_ = &m->rot[r];
      double ang = (-EGIS0576_MAX_ROT + r * EGIS0576_ROT_STEP) * G_PI / 180.0;
      double ca = cos (ang), sa = sin (ang);
      double cx = (W - 1) / 2.0, cy = (H - 1) / 2.0;
      double area = 0;

      /* rotate the probe about its centre (bilinear); mask keeps a 1px margin */
      for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
          {
            double sx = ca * (x - cx) + sa * (y - cy) + cx;
            double sy = -sa * (x - cx) + ca * (y - cy) + cy;
            int i = y * W + x;
            if (sx < 1 || sy < 1 || sx > W - 2 || sy > H - 2)
              {
                pr[i] = mr[i] = 0;
                continue;
              }
            int x0 = (int) sx, y0 = (int) sy;
            double tx = sx - x0, ty = sy - y0;
            pr[i] = (p[y0 * W + x0] * (1 - tx) + p[y0 * W + x0 + 1] * tx) * (1 - ty) +
                    (p[(y0 + 1) * W + x0] * (1 - tx) + p[(y0 + 1) * W + x0 + 1] * tx) * ty;
            mr[i] = 1;
            area += 1;
          }
      for (int i = 0; i < TPL_SIZE; i++)
        pr2[i] = pr[i] * pr[i];

      spectrum_of (&pr_->fp, pr);
      spectrum_of (&pr_->fm, mr);
      spectrum_of (fp2, pr2);

      /* ov = corr (mt, m), sp = corr (mt, p) */
      correlate2 (&m->tmp, fmt, &pr_->fm, fmt, &pr_->fp);
      memcpy (pr_->ov, m->tmp.re, sizeof (pr_->ov));
      memcpy (pr_->sp, m->tmp.im, sizeof (pr_->sp));
      correlate2 (&m->tmp, fmt, fp2, NULL, NULL);
      memcpy (pr_->sp2, m->tmp.re, sizeof (pr_->sp2));
      pr_->min_ov = EGIS0576_MIN_OVERLAP * area;
    }

  g_free (fmt);
  g_free (fp2);
  return m;
}

/* Best NCC of the probe against one template over all rotations and shifts */
static double
matcher_score (Matcher *m, const gint8 *tpl)
{
  float t[TPL_SIZE], t2[TPL_SIZE];
  double best = -1;

  tpl_to_float (tpl, t);
  for (int i = 0; i < TPL_SIZE; i++)
    t2[i] = t[i] * t[i];
  spectrum_of (&m->ft, t);
  spectrum_of (&m->ft2, t2);

  for (int r = 0; r < EGIS0576_NUM_ROT; r++)
    {
      ProbeRot *pr = &m->rot[r];

      /* num = corr (t, p), st = corr (t, m); st2 = corr (t^2, m) */
      correlate2 (&m->tmp, &m->ft, &pr->fp, &m->ft, &pr->fm);
      correlate2 (&m->tmp2, &m->ft2, &pr->fm, NULL, NULL);

      for (int i = 0; i < NN; i++)
        {
          float ov = pr->ov[i];
          if (ov < pr->min_ov)
            continue;
          float num = m->tmp.re[i], st = m->tmp.im[i], st2 = m->tmp2.re[i];
          float vt = st2 - st * st / ov;
          float vp = pr->sp2[i] - pr->sp[i] * pr->sp[i] / ov;
          if (vt <= 1e-3f || vp <= 1e-3f)
            continue;
          double c = (num - st * pr->sp[i] / ov) / sqrt ((double) vt * vp);
          if (c > best)
            best = c;
        }
    }
  return best;
}

#undef N
#undef NN

/* Returns the template block stored in a print, or NULL */
static const gint8 *
print_templates (FpPrint *print, gsize *count, GVariant **holder)
{
  g_autoptr(GVariant) data = NULL;
  g_autoptr(GVariant) arr = NULL;
  guint32 version, n;
  gsize len;
  const gint8 *tpls;

  g_object_get (print, "fpi-data", &data, NULL);
  if (!data || !g_variant_check_format_string (data, "(uu@ay)", FALSE))
    return NULL;
  g_variant_get (data, "(uu@ay)", &version, &n, &arr);
  tpls = g_variant_get_fixed_array (arr, &len, 1);
  if (version != PRINT_VERSION || len != (gsize) n * TPL_SIZE)
    return NULL;
  *count = n;
  *holder = g_steal_pointer (&arr);
  return tpls;
}

/*
 * Best score of the probe against all templates of a print. With stop_early,
 * returns as soon as one template reaches the match threshold: enough for
 * verify, but not for identify, which has to compare true maxima across prints.
 */
static double
match_print (Matcher *m, FpPrint *print, gboolean stop_early)
{
  g_autoptr(GVariant) holder = NULL;
  gsize n = 0;
  const gint8 *tpls = print_templates (print, &n, &holder);
  double best = -1;

  if (!tpls)
    {
      fp_warn ("Print has no usable egis0576 template data");
      return -1;
    }
  for (gsize j = 0; j < n; j++)
    {
      double s = matcher_score (m, tpls + j * TPL_SIZE);
      best = MAX (best, s);
      if (stop_early && best >= EGIS0576_MATCH_THRESHOLD)
        break;
    }
  return best;
}

#undef W
#undef H

/*
 * ========================
 * Action handling
 * ========================
 */

/*
 * Debug aid: with EGIS0576_DUMP_DIR=<dir>, write a buffer to <dir>/<run>/<name>,
 * where <run> is the time this process first dumped. A subdirectory per run
 * keeps dumps from separate fprintd runs from overwriting each other.
 * <dir> must belong to this process's user and be writable by no one else,
 * since dumps are fingerprint images and the run name is predictable.
 */
static void
debug_dump (const char *name, const void *data, gsize len)
{
  static char *run_dir = NULL;
  static gboolean refused = FALSE;
  const char *dump_dir = g_getenv ("EGIS0576_DUMP_DIR");
  g_autofree char *path = NULL;

  if (!dump_dir || refused)
    return;
  if (!run_dir)
    {
      GStatBuf st;

      if (g_stat (dump_dir, &st) != 0 || !S_ISDIR (st.st_mode) ||
          st.st_uid != geteuid () || (st.st_mode & 022))
        {
          fp_warn ("Not dumping to %s: it must be a directory owned by uid %u "
                   "and not writable by group or others", dump_dir, (guint) geteuid ());
          refused = TRUE;
          return;
        }
      run_dir = g_strdup_printf ("%s/%" G_GINT64_FORMAT, dump_dir,
                                 g_get_real_time () / G_USEC_PER_SEC);
      if (g_mkdir (run_dir, 0700) != 0)
        {
          fp_warn ("Cannot create dump directory %s", run_dir);
          g_clear_pointer (&run_dir, g_free);
          refused = TRUE;
          return;
        }
    }
  path = g_build_filename (run_dir, name, NULL);
  g_file_set_contents_full (path, data, len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
}

static void
finish_capture_loop (FpDeviceEgis0576 *self)
{
  self->stop = TRUE;
}

static void
handle_capture (FpDevice *dev, const gint8 *tpl)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  switch (fpi_device_get_current_action (dev))
    {
    case FPI_DEVICE_ACTION_ENROLL:
      /*
       * Reject captures that nearly duplicate an existing template so the
       * enrolled patches cover as much of the finger as possible. Accept
       * anyway after a few duplicates in a row so enrollment can't get stuck.
       *
       * There is deliberately no check that a capture comes from the finger
       * being enrolled: a new area of the same finger barely overlaps the
       * patches so far and scores 0.18-0.5 against them, as low as other
       * fingers do, so any such threshold rejects genuine captures.
       */
      if (self->enroll_stage > 0 && self->dup_streak < EGIS0576_MAX_DUP_STREAK)
        {
          g_autofree Matcher *m = matcher_new (tpl);
          double best = -1;

          for (int j = 0; j < self->enroll_stage && best < EGIS0576_DUP_THRESHOLD; j++)
            best = MAX (best, matcher_score (m, (const gint8 *) self->enroll_tpls->data + j * TPL_SIZE));
          fp_info ("Enroll capture: best score vs existing templates %.3f", best);
          if (best >= EGIS0576_DUP_THRESHOLD)
            {
              self->dup_streak++;
              fpi_device_enroll_progress (dev, self->enroll_stage, NULL,
                                          fpi_device_retry_new_msg (FP_DEVICE_RETRY_GENERAL,
                                                                    "Area already enrolled, move your finger"));
              break;
            }
        }
      self->dup_streak = 0;
      g_byte_array_append (self->enroll_tpls, (const guint8 *) tpl, TPL_SIZE);
      self->enroll_stage++;
      fp_dbg ("Enroll stage %d/%d", self->enroll_stage, EGIS0576_ENROLL_STAGES);
      fpi_device_enroll_progress (dev, self->enroll_stage, NULL, NULL);
      if (self->enroll_stage >= EGIS0576_ENROLL_STAGES)
        finish_capture_loop (self);
      break;

    case FPI_DEVICE_ACTION_VERIFY:
      {
        FpPrint *print = NULL;
        g_autofree Matcher *m = matcher_new (tpl);
        gint64 t0 = g_get_monotonic_time ();

        fpi_device_get_verify_data (dev, &print);
        /* EGIS0576_FULL_SCORES (debug): log the true maximum instead of stopping at a match */
        double s = match_print (m, print, !g_getenv ("EGIS0576_FULL_SCORES"));
        fp_info ("Verify score %.3f (threshold %.2f), %.0f ms", s, EGIS0576_MATCH_THRESHOLD,
                 (g_get_monotonic_time () - t0) / 1000.0);
        fpi_device_verify_report (dev, s >= EGIS0576_MATCH_THRESHOLD ? FPI_MATCH_SUCCESS : FPI_MATCH_FAIL,
                                  NULL, NULL);
        finish_capture_loop (self);
        break;
      }

    case FPI_DEVICE_ACTION_IDENTIFY:
      {
        GPtrArray *prints = NULL;
        FpPrint *match = NULL;
        double best = -1;
        g_autofree Matcher *m = matcher_new (tpl);
        g_autoptr(GEnumClass) fingers = g_type_class_ref (FP_TYPE_FINGER);

        fpi_device_get_identify_data (dev, &prints);
        for (guint i = 0; i < prints->len; i++)
          {
            FpPrint *p = g_ptr_array_index (prints, i);
            GEnumValue *finger = g_enum_get_value (fingers, fp_print_get_finger (p));
            double s = match_print (m, p, FALSE);
            fp_info ("Identify score vs print %u (%s): %.3f", i,
                     fp_print_get_finger (p) && finger ? finger->value_nick : "?", s);
            if (s >= EGIS0576_MATCH_THRESHOLD && s > best)
              {
                best = s;
                match = p;
              }
          }
        fpi_device_identify_report (dev, match, NULL, NULL);
        finish_capture_loop (self);
        break;
      }

    default:
      finish_capture_loop (self);
      break;
    }
}

static void
process_finger (FpDevice *dev, FpiUsbTransfer *transfer)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  guchar *img = transfer->buffer;

  gint variance = fpi_std_sq_dev (img, EGIS0576_IMG_SIZE);

  if (g_getenv ("EGIS0576_DUMP_DIR"))
    {
      static int frame_n = 0;
      g_autofree char *name = g_strdup_printf ("f%04d_%s.raw", frame_n++,
                                               self->has_background ? "img" : "bg");
      debug_dump (name, img, EGIS0576_IMG_SIZE);
    }

  self->seq_type = SEQ_REPEAT;

  if (!self->has_background)
    {
      /* Need an image without a finger as reference first. */
      if (variance < EGIS0576_BG_VARIANCE)
        {
          memcpy (self->background, img, EGIS0576_IMG_SIZE);
          self->has_background = TRUE;
          self->have_prev = FALSE;
          self->present_frames = 0;
          self->settled_frames = 0;
          fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NEEDED,
                                                   FP_FINGER_STATUS_PRESENT);
        }
      else
        {
          fp_dbg ("Waiting for finger to be removed to capture background");
        }
      fpi_ssm_next_state_delayed (transfer->ssm, 50);
      return;
    }

  double sd = diff_sd (self->background, img);
  double cov = sd > EGIS0576_FINGER_SD ? coverage (self->background, img) : 0;
  double mot = self->have_prev ? motion (self->prev, img) : 99;
  gboolean finger_on = sd > EGIS0576_FINGER_SD;
  gboolean finger_present = finger_on && cov >= EGIS0576_MIN_COVERAGE;

  if (self->need_lift)
    {
      if (!finger_on)
        self->need_lift = FALSE;
      finger_present = FALSE;
    }

  if (finger_present)
    {
      self->present_frames++;
      if (mot < EGIS0576_MAX_MOTION)
        self->settled_frames++;
      else
        self->settled_frames = 0;
    }
  else
    {
      self->present_frames = 0;
      self->settled_frames = 0;
    }

  gboolean capture = finger_present &&
                     (self->settled_frames >= EGIS0576_SETTLED_FRAMES ||
                      self->present_frames >= EGIS0576_MAX_WAIT_FRAMES);

  fp_dbg ("Finger: sd %.2f coverage %.2f motion %.2f present %d settled %d lift %d capture %d",
          sd, cov, mot, self->present_frames, self->settled_frames, self->need_lift, capture);

  if (finger_on)
    fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_PRESENT, FP_FINGER_STATUS_NONE);
  else
    fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NONE, FP_FINGER_STATUS_PRESENT);

  if (capture)
    {
      gint8 tpl[TPL_SIZE];

      make_template (self->background, self->prev, img, tpl);
      if (g_getenv ("EGIS0576_DUMP_DIR"))
        {
          static int tpl_n = 0;
          g_autofree char *name = g_strdup_printf ("t%04d.tpl", tpl_n++);
          debug_dump (name, tpl, TPL_SIZE);
        }
      self->present_frames = 0;
      self->settled_frames = 0;
      self->need_lift = TRUE;
      handle_capture (dev, tpl);
    }

  memcpy (self->prev, img, EGIS0576_IMG_SIZE);
  self->have_prev = TRUE;
  fpi_ssm_next_state_delayed (transfer->ssm, 50);
}

static void
process_poll_transfer (FpDevice *dev, FpiUsbTransfer *transfer)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  if (transfer->actual_length < 7)
    {
      GError *error
        = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID, "Device reported invalid poll.");
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }

  /* The poll loop doesn't pass DEV_START, so check for cancellation here too. */
  if (self->stop)
    {
      fpi_ssm_jump_to_state (transfer->ssm, DEV_START);
      return;
    }

  if ((transfer->buffer[6] & 0x01) == 0x01)
    {
      self->seq_type = SEQ_IMAGE;
      fpi_ssm_jump_to_state (transfer->ssm, DEV_REQ);
      return;
    }

  self->seq_pkt_index += 1;
  if (self->seq_pkt_index < EGIS0576_POLL_COUNT)
    {
      fpi_ssm_jump_to_state (transfer->ssm, DEV_REQ);
      return;
    }

  GError *error
    = fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL, "Device exceeded maximum poll count.");
  fpi_ssm_mark_failed (transfer->ssm, error);
}

/* Verifies that received data is processable. */
static void
process_image_transfer (FpDevice *dev, FpiUsbTransfer *transfer)
{
  guchar *buffer = transfer->buffer;
  gssize buffer_len = transfer->actual_length;

  if (buffer_len != EGIS0576_IMG_SIZE)
    {
      GError *error = fpi_device_error_new_msg (
        FP_DEVICE_ERROR_DATA_INVALID, "Device image data size does not match expected size.");
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }

  uint sum = 0;
  /* Roughly check whether the buffer is empty aka invalid. */
  for (int i = 0; i < MIN (buffer_len, 255); i++)
    sum += buffer[i];

  /* No/invalid data was present. */
  if (sum == 0)
    {
      GError *error
        = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID, "Device reported invalid data.");
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }

  process_finger (dev, transfer);
}

/*
 * ========================
 * I / O
 * ========================
 */
static void
cmd_resp_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  if (error)
    {
      fp_dbg ("During the %d sequence an error occurred at pkt index %d", self->seq_type,
              self->seq_pkt_index);
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }

  switch (self->seq_type)
    {
    /* not processed */
    case SEQ_INIT:
    case SEQ_REPEAT:
      fpi_ssm_jump_to_state (transfer->ssm, DEV_REQ);
      break;

    case SEQ_POLL:
      process_poll_transfer (dev, transfer);
      break;

    case SEQ_IMAGE:
      process_image_transfer (dev, transfer);
      break;
    }
}

static void
recv_cmd_resp (FpiSsm *ssm, FpDevice *dev, Egis0576Pkt last_pkt)
{
  FpiUsbTransfer *transfer = fpi_usb_transfer_new (dev);

  fpi_usb_transfer_fill_bulk (transfer, EGIS0576_EPIN, last_pkt.res_len);

  transfer->ssm = ssm;

  /* Aborting a transfer can leave the sensor out of step: see USB recovery below */
  fpi_usb_transfer_submit (transfer, EGIS0576_TIMEOUT, fpi_device_get_cancellable (dev),
                           cmd_resp_cb, NULL);
}

static void
send_cmd_req (FpiSsm *ssm, FpDevice *dev, Egis0576Pkt pkt)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);
  FpiUsbTransfer *transfer = fpi_usb_transfer_new (dev);

  self->last_sent_pkt = pkt;
  fpi_usb_transfer_fill_bulk_full (transfer, EGIS0576_EPOUT, pkt.cmd, pkt.len, NULL);

  transfer->ssm = ssm;
  transfer->short_is_error = TRUE;

  /* Aborting a transfer can leave the sensor out of step: see USB recovery below */
  fpi_usb_transfer_submit (transfer, EGIS0576_TIMEOUT, fpi_device_get_cancellable (dev),
                           fpi_ssm_usb_transfer_cb, NULL);
}

static gboolean
init_repeat_last_pkt (FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  int type = self->seq_type;
  int index = self->seq_pkt_index;

  return (type == SEQ_INIT && index == EGIS0576_INIT_PACKETS_LENGTH - 1) ||
         (type == SEQ_REPEAT && index == EGIS0576_REPEAT_PACKETS_LENGTH - 1);
}

static void
recv_cmd (FpiSsm *ssm, FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);
  Egis0576Pkt last_pkt = self->last_sent_pkt;

  switch (self->seq_type)
    {
    case SEQ_INIT:
    case SEQ_REPEAT:
      if (!init_repeat_last_pkt (dev))
        {
          recv_cmd_resp (ssm, dev, last_pkt);
          self->seq_pkt_index += 1;
        }
      else
        {
          self->seq_pkt_index = 0;
          self->seq_type = SEQ_POLL;
          fpi_ssm_jump_to_state (ssm, DEV_REQ);
        }

      break;

    case SEQ_POLL:
    case SEQ_IMAGE:
      recv_cmd_resp (ssm, dev, last_pkt);
      break;
    }
}

static void
send_cmd (FpiSsm *ssm, FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  switch (self->seq_type)
    {
    case SEQ_INIT:
      send_cmd_req (ssm, dev, EGIS0576_INIT_PACKETS[self->seq_pkt_index]);
      break;

    case SEQ_REPEAT:
      send_cmd_req (ssm, dev, EGIS0576_REPEAT_PACKETS[self->seq_pkt_index]);
      break;

    case SEQ_POLL:
      send_cmd_req (ssm, dev, EGIS0576_POLL_PACKET);
      break;

    case SEQ_IMAGE:
      send_cmd_req (ssm, dev, EGIS0576_IMAGE_PACKET);
      break;
    }
}

static void
ssm_run_state (FpiSsm *ssm, FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case DEV_OPEN:
      self->seq_type = SEQ_INIT;
      fpi_ssm_jump_to_state (ssm, DEV_START);
      break;

    case DEV_START:
      if (self->stop)
        {
          fp_dbg ("Deactivating device, marking completed.");
          fpi_ssm_mark_completed (ssm);
          return;
        }

      self->seq_pkt_index = 0;
      fpi_ssm_jump_to_state (ssm, DEV_REQ);
      break;

    case DEV_REQ:
      send_cmd (ssm, dev);
      break;

    case DEV_RESP:
      recv_cmd (ssm, dev);
      break;

    case DEV_FULFILLED:
      fpi_ssm_jump_to_state (ssm, DEV_START);
      break;

    default:
      g_assert_not_reached ();
    }
}

/*
 * ========================
 * USB recovery
 * ========================
 *
 * Cancelling an action aborts the USB transfer in flight. If that was an image
 * read, the rest of the image stays queued in the sensor and every later reply
 * would be out of step; with an earlier driver version this left the sensor
 * not capturing and, soon after, off the bus until power cycled. So whenever
 * an action fails or is cancelled (and after open, when the state left by a
 * previous process is unknown), the next action first resyncs: discard stale
 * data, check that the sensor answers a register read, and discard once more.
 * If it doesn't answer, that action fails and the next one tries again.
 *
 * Closing resyncs too when needed: once closed, the sensor is autosuspended
 * (libfprint's hwdb enables it) and a sensor suspended with an unread reply
 * queued failed to resume and dropped off the bus until power cycled.
 *
 * This runs as an SSM with async transfers, like the capture loop. Not
 * gusb's "sync" transfers: those spin a nested main loop, and a client going
 * away meanwhile made fprintd re-enter the device and deadlock (device left
 * claimed, SIGTERM ignored). No USB reset either: when tried, it left fprintd
 * the same way.
 */

enum rec_states {
  REC_DRAIN,
  REC_PROBE_SEND,
  REC_PROBE_RECV,
  REC_FINAL_DRAIN,
  REC_NUM_STATES
};

#define REC_DRAIN_TIMEOUT 100
#define REC_DRAIN_MAX_READS 8
#define REC_PROBE_TIMEOUT 1000
#define REC_BUF_SIZE 4096   /* holds a whole stale image; less would be an overflow error */

static void start_capture_ssm (FpDevice *dev);
static void finish_close (FpDevice *dev);

/* Cancelled before start (GIO) or in flight (gusb) */
static gboolean
is_cancel_error (const GError *error)
{
  return g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
         g_error_matches (error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_CANCELLED);
}

static void
rec_drain_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  if (error)
    {
      /* A timeout means nothing is left; a cancel ends the resync */
      if (is_cancel_error (error))
        {
          fpi_ssm_mark_failed (transfer->ssm, error);
          return;
        }
      g_error_free (error);
      fpi_ssm_next_state (transfer->ssm);
      return;
    }

  self->rec_drained += transfer->actual_length;
  if (++self->rec_reads >= REC_DRAIN_MAX_READS)
    fpi_ssm_next_state (transfer->ssm);
  else
    fpi_ssm_jump_to_state (transfer->ssm, fpi_ssm_get_cur_state (transfer->ssm));
}

/* The probe is a register read: its reply is 7 bytes echoing "SIGE" */
static void
rec_probe_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data, GError *error)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);
  gsize n = transfer->actual_length;

  if (error)
    {
      fpi_ssm_mark_failed (transfer->ssm, error);
      return;
    }
  if (n >= 7 && memcmp (transfer->buffer, "SIGE", 4) == 0)
    {
      self->rec_reads = 0;
      fpi_ssm_next_state (transfer->ssm);
      return;
    }
  /* Most likely stale data, e.g. the rest of an image: drain and probe once more */
  if (!self->rec_retried)
    {
      self->rec_retried = TRUE;
      self->rec_reads = 0;
      self->rec_drained += n;   /* the stale data the probe read counts as discarded */
      fpi_ssm_jump_to_state (transfer->ssm, REC_DRAIN);
      return;
    }

  g_autoptr(GString) head = g_string_new (NULL);
  for (gsize i = 0; i < MIN (n, 4); i++)
    g_string_append_printf (head, " %02x", transfer->buffer[i]);
  fpi_ssm_mark_failed (transfer->ssm,
                       g_error_new (G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                    "unexpected reply (%zu bytes:%s)", n, head->str));
}

static void
rec_run_state (FpiSsm *ssm, FpDevice *dev)
{
  FpiUsbTransfer *transfer;
  /*
   * Before close, don't let a cancel cut the resync short: closing with a reply
   * still queued is what we are avoiding. The transfer timeouts bound it.
   */
  GCancellable *cancellable = fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_CLOSE ?
                              NULL : fpi_device_get_cancellable (dev);

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case REC_DRAIN:
    case REC_FINAL_DRAIN:
      /* One read per entry; rec_drain_cb re-enters for the next (rec_reads counts) */
      transfer = fpi_usb_transfer_new (dev);
      fpi_usb_transfer_fill_bulk (transfer, EGIS0576_EPIN, REC_BUF_SIZE);
      transfer->ssm = ssm;
      fpi_usb_transfer_submit (transfer, REC_DRAIN_TIMEOUT, cancellable, rec_drain_cb, NULL);
      break;

    case REC_PROBE_SEND:
      transfer = fpi_usb_transfer_new (dev);
      fpi_usb_transfer_fill_bulk_full (transfer, EGIS0576_EPOUT, EGIS0576_POLL_PACKET.cmd,
                                       EGIS0576_POLL_PACKET.len, NULL);
      transfer->ssm = ssm;
      transfer->short_is_error = TRUE;
      fpi_usb_transfer_submit (transfer, REC_PROBE_TIMEOUT, cancellable,
                               fpi_ssm_usb_transfer_cb, NULL);
      break;

    case REC_PROBE_RECV:
      transfer = fpi_usb_transfer_new (dev);
      fpi_usb_transfer_fill_bulk (transfer, EGIS0576_EPIN, REC_BUF_SIZE);
      transfer->ssm = ssm;
      fpi_usb_transfer_submit (transfer, REC_PROBE_TIMEOUT, cancellable, rec_probe_cb, NULL);
      break;

    default:
      g_assert_not_reached ();
    }
}

static void complete_action (FpDevice *dev, GError *error);

static void
rec_done_cb (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  /* Resync before close: close regardless, it's the best we can do */
  if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_CLOSE)
    {
      if (error)
        {
          fp_warn ("Could not resync sensor before close (%s)", error->message);
          g_error_free (error);
        }
      else
        {
          if (self->rec_drained)
            fp_warn ("Resynchronized sensor before close: discarded %zu stale bytes",
                     self->rec_drained);
          self->usb_dirty = FALSE;
        }
      finish_close (dev);
      return;
    }

  if (!error)
    {
      if (self->rec_drained)
        fp_warn ("Resynchronized sensor: discarded %zu stale bytes", self->rec_drained);
      self->usb_dirty = FALSE;
      start_capture_ssm (dev);
      return;
    }

  /* The sensor stays marked dirty: the next action resyncs again */
  self->running = FALSE;
  if (is_cancel_error (error))
    {
      complete_action (dev, error);
      return;
    }

  fp_warn ("Sensor did not answer after resync (%s)", error->message);
  if (g_error_matches (error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE))
    complete_action (dev, fpi_device_error_new_msg (FP_DEVICE_ERROR_REMOVED,
                                                    "Fingerprint sensor disappeared"));
  else
    complete_action (dev, fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                    "Fingerprint sensor not responding (%s); if this "
                                                    "persists, power off the computer fully",
                                                    error->message));
  g_error_free (error);
}

/*
 * ========================
 * SETUP
 * ========================
 */

static void
complete_action (FpDevice *dev, GError *error)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  switch (fpi_device_get_current_action (dev))
    {
    case FPI_DEVICE_ACTION_ENROLL:
      if (!error)
        {
          FpPrint *print = NULL;
          GVariant *arr, *data;

          fpi_device_get_enroll_data (dev, &print);
          arr = g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, self->enroll_tpls->data,
                                           self->enroll_tpls->len, 1);
          data = g_variant_new ("(uu@ay)", (guint32) PRINT_VERSION,
                                (guint32) self->enroll_stage, arr);
          fpi_print_set_type (print, FPI_PRINT_RAW);
          fpi_print_set_device_stored (print, FALSE);
          g_object_set (print, "fpi-data", data, NULL);
          fpi_device_enroll_complete (dev, g_object_ref (print), NULL);
        }
      else
        {
          fpi_device_enroll_complete (dev, NULL, error);
        }
      g_clear_pointer (&self->enroll_tpls, g_byte_array_unref);
      break;

    case FPI_DEVICE_ACTION_VERIFY:
      fpi_device_verify_complete (dev, error);
      break;

    case FPI_DEVICE_ACTION_IDENTIFY:
      fpi_device_identify_complete (dev, error);
      break;

    default:
      if (error)
        fpi_device_action_error (dev, error);
      break;
    }
}

static void
sm_cb (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  self->running = FALSE;
  fpi_device_report_finger_status (dev, FP_FINGER_STATUS_NONE);

  /* Covers aborted transfers (they fail the SSM with G_IO_ERROR_CANCELLED) */
  if (error)
    self->usb_dirty = TRUE;

  if (!error && fpi_device_action_is_cancelled (dev))
    error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "Cancelled");

  complete_action (dev, error);
}

static void
start_capture_ssm (FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);
  FpiSsm *ssm = fpi_ssm_new (dev, ssm_run_state, NUM_STATES);

  self->running = TRUE;
  /* Take a fresh background reference for every action. */
  self->has_background = FALSE;
  self->have_prev = FALSE;
  self->need_lift = FALSE;
  self->present_frames = 0;
  self->settled_frames = 0;

  fpi_ssm_start (ssm, sm_cb);
}

/* Resync the sensor; rec_done_cb continues the current action (or close) */
static void
start_resync (FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);
  FpiSsm *ssm = fpi_ssm_new (dev, rec_run_state, REC_NUM_STATES);

  self->rec_reads = 0;
  self->rec_retried = FALSE;
  self->rec_drained = 0;
  fpi_ssm_start (ssm, rec_done_cb);
}

/* Start an action's capture loop, resyncing the sensor first if needed */
static void
start_capture_loop (FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  self->stop = FALSE;
  if (!self->usb_dirty)
    {
      start_capture_ssm (dev);
      return;
    }

  self->running = TRUE;
  start_resync (dev);
}

static void
dev_enroll (FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  self->enroll_stage = 0;
  self->dup_streak = 0;
  g_clear_pointer (&self->enroll_tpls, g_byte_array_unref);
  self->enroll_tpls = g_byte_array_sized_new (EGIS0576_ENROLL_STAGES * TPL_SIZE);
  start_capture_loop (dev);
}

static void
dev_verify_identify (FpDevice *dev)
{
  if (fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_VERIFY)
    {
      FpPrint *print = NULL;
      g_autoptr(GVariant) holder = NULL;
      gsize n = 0;

      fpi_device_get_verify_data (dev, &print);
      if (!print_templates (print, &n, &holder) || n == 0)
        {
          /* e.g. a print from an older template format: tell the user to re-enroll */
          fpi_device_verify_complete (dev, fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID,
                                                                     "Print data is not usable, please re-enroll"));
          return;
        }
    }
  start_capture_loop (dev);
}

static void
dev_cancel (FpDevice *dev)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (dev);

  if (self->running)
    self->stop = TRUE;
}

static void
dev_open (FpDevice *dev)
{
  GError *error = NULL;

  g_usb_device_claim_interface (fpi_device_get_usb_device (dev), EGIS0576_INTF, 0, &error);
  /* State left by a previous process is unknown: resync before the first action */
  FPI_DEVICE_EGIS0576 (dev)->usb_dirty = TRUE;
  fpi_device_open_complete (dev, error);
}

static void
finish_close (FpDevice *dev)
{
  GError *error = NULL;

  g_usb_device_release_interface (fpi_device_get_usb_device (dev), EGIS0576_INTF, 0, &error);
  fpi_device_close_complete (dev, error);
}

static void
dev_close (FpDevice *dev)
{
  /* Don't leave stale data queued in a sensor that is about to be suspended */
  if (FPI_DEVICE_EGIS0576 (dev)->usb_dirty)
    start_resync (dev);
  else
    finish_close (dev);
}

/*
 * Driver ID
 */
static const FpIdEntry id_table[] = {
  {
    .vid = 0x1c7a,
    .pid = 0x0576,
  },
  {
    .vid = 0,
    .pid = 0,
  },
};

static void
fpi_device_egis0576_init (FpDeviceEgis0576 *self)
{
}

static void
fpi_device_egis0576_finalize (GObject *object)
{
  FpDeviceEgis0576 *self = FPI_DEVICE_EGIS0576 (object);

  g_clear_pointer (&self->enroll_tpls, g_byte_array_unref);
  G_OBJECT_CLASS (fpi_device_egis0576_parent_class)->finalize (object);
}

static void
fpi_device_egis0576_class_init (FpDeviceEgis0576Class *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);

  G_OBJECT_CLASS (klass)->finalize = fpi_device_egis0576_finalize;

  dev_class->id = "egis0576";
  dev_class->full_name = "Egis Technology Inc. (aka. LighTuning) 0576";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->id_table = id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = EGIS0576_ENROLL_STAGES;
  /* A passive capacitive area sensor that is only polled; no overheating. */
  dev_class->temp_hot_seconds = -1;

  dev_class->open = dev_open;
  dev_class->close = dev_close;
  dev_class->enroll = dev_enroll;
  dev_class->verify = dev_verify_identify;
  dev_class->identify = dev_verify_identify;
  dev_class->cancel = dev_cancel;

  fpi_device_class_auto_initialize_features (dev_class);
}
