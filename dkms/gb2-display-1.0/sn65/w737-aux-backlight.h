/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Samsung W737 brightness over the SN65DSI86 AUX channel.
 *
 * Vendor protocol (PARAAUX-REG / blocks A,C,D,E) as dumped from
 * SAMOPanelARM.sys 0.0.2.5, plus:
 *
 *  - cached "PARAAUX-REG" unlock and panel R33 (re-read only after the panel
 *    lost power), which removed ~60% of the cost of one update;
 *  - W737_BL_MAX backlight steps with interpolated vendor values;
 *  - selectable code curve at runtime, /sys/class/backlight/w737_bl/w737_curve:
 *      0 vendor table, 1 linear, 2 square, 3 sqrt, 4 1.5, 5 cubic;
 *    the duty/gamma blocks follow the vendor level whose code is closest, so
 *    only the position of the code inside its range changes;
 *  - coalesced asynchronous updates (a slider drag applies the last value).
 */
#include <linux/backlight.h>
#include <linux/kernel.h>
#include <linux/math.h>
#include <linux/regmap.h>
#include <linux/pm_runtime.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include "panel-w737-tables.h"

#define W737_BL_MAX		400
#define W737_BL_FINAL_MS	120
#define W737_BL_APPLY_DELAY	1000
#define W737_CODE_MIN		0x0b68	/* table level 1: darkest */
#define W737_CODE_MAX		0x0070	/* table level 100: brightest */

struct w737_aux_backlight {
	struct regmap *regmap;
	struct mutex *comms;		/* the bridge's comms_mutex */
	struct device *pm_dev;
	struct backlight_device *bl;
	struct mutex lock;		/* state + the AUX sequence */
	struct delayed_work work;	/* fast path during motion */
	struct delayed_work finalize;	/* full apply once motion stops */
	bool full_sent;			/* last apply included blocks D+E */
	bool enabled;			/* video running: brightness may be sent */
	bool unlocked;			/* unlock key accepted since power-on */
	int r33;			/* panel R33, -1 when unknown */
	unsigned int applied;		/* level last sent, W737_BL_MAX+1 = none */
};

static int w737_bl_curve;
static bool w737_bl_map_valid;
static u16 w737_bl_map_pts[101];	/* y(t) 0..1000, 101 points over 0..max */
static struct w737_aux_backlight *w737_bl_ctx;

#define W737_DPCD_UNLOCK 0x490
#define W737_DPCD_CTRL 0x491
#define W737_DPCD_DATA 0x492
#define W737_DPCD_READ 0x493
#define W737_AUX_STATUS_ERRORS (BIT(3) | BIT(5) | BIT(6))

/* One DP AUX native transaction of up to 16 bytes through the bridge */
static int w737_aux(struct w737_aux_backlight *ctx, u8 cmd, u32 addr,
		    const u8 *buf, unsigned int len, u8 *rd)
{
	u8 hdr[4] = { (addr >> 16) & 0x0f, addr >> 8, addr, len };
	unsigned int val;
	int i, ret = 0;

	mutex_lock(ctx->comms);
	for (i = 0; cmd == DP_AUX_NATIVE_WRITE && !ret && i < len; i++)
		ret = regmap_write(ctx->regmap, 0x64 + i, buf[i]);
	for (i = 0; !ret && i < ARRAY_SIZE(hdr); i++)
		ret = regmap_write(ctx->regmap, 0x74 + i, hdr[i]);
	if (!ret)
		ret = regmap_write(ctx->regmap, 0xf4, W737_AUX_STATUS_ERRORS);
	if (!ret)
		ret = regmap_write(ctx->regmap, 0x78, cmd << 4 | BIT(0));
	for (i = 0; !ret && i < 50; i++) {
		ret = regmap_read(ctx->regmap, 0x78, &val);
		if (ret || !(val & BIT(0)))
			break;
		usleep_range(100, 150);
	}
	if (!ret && i == 50)
		ret = -ETIMEDOUT;
	if (!ret)
		ret = regmap_read(ctx->regmap, 0xf4, &val);
	if (!ret && (val & W737_AUX_STATUS_ERRORS))
		ret = -EIO;
	if (!ret && rd) {
		ret = regmap_read(ctx->regmap, 0x79, &val);
		*rd = val;
	}
	mutex_unlock(ctx->comms);
	return ret;
}

static int w737_aux_write(struct w737_aux_backlight *ctx, u32 addr,
			  const u8 *buf, unsigned int len)
{
	return w737_aux(ctx, DP_AUX_NATIVE_WRITE, addr, buf, len, NULL);
}

static int w737_aux_read1(struct w737_aux_backlight *ctx, u32 addr)
{
	u8 v;
	int ret = w737_aux(ctx, DP_AUX_NATIVE_READ, addr, NULL, 1, &v);

	return ret ? ret : v;
}

#define W737_AUXW(ctx, addr, ...) ({\
	static const u8 __b[] = { __VA_ARGS__ };\
	w737_aux_write(ctx, addr, __b, sizeof(__b));\
})

/* "PARAAUX-REG" byte by byte into 0x490; it reads back non-zero once open */
static int w737_bl_unlock(struct w737_aux_backlight *ctx)
{
	static const char key[] = "PARAAUX-REG";
	int i, t, ret;

	if (ctx->unlocked)
		return 0;
	for (t = 0; t < 5; t++) {
		for (i = 0; i < sizeof(key) - 1; i++) {
			ret = w737_aux_write(ctx, W737_DPCD_UNLOCK,
					     (const u8 *)&key[i], 1);
			if (ret)
				return ret;
		}
		ret = w737_aux_read1(ctx, W737_DPCD_UNLOCK);
		if (ret < 0)
			return ret;
		if (ret > 0) {
			ctx->unlocked = true;
			return 0;
		}
		msleep(50);
	}
	return -EACCES;
}

/* Panel register read: bank 0x04, offset 0x26 (the "R33" value) */
static int w737_bl_read_r33(struct w737_aux_backlight *ctx)
{
	int ret;

	if (ctx->r33 >= 0)
		return ctx->r33;
	ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x02, 0x7f, 0x01);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x07, 0xff, 0x04);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_DATA, 0x03, 0x04);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_DATA, 0x06, 0x26);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_DATA, 0x0a);
	if (ret)
		return ret;
	ret = w737_aux_read1(ctx, W737_DPCD_READ);
	if (ret >= 0)
		ctx->r33 = ret;
	return ret;
}

static int w737_table_code(unsigned int level)
{
	return (w737_bl_9d9b[level * 2] << 8) | w737_bl_9d9b[level * 2 + 1];
}

/* vendor level whose code is nearest to @code: keeps duty/gamma consistent */
static unsigned int w737_bl_nearest_level(int code)
{
	unsigned int l, best = 1;
	int bestd = 0x7fffffff;

	for (l = 1; l <= 100; l++) {
		int d = w737_table_code(l) - code;

		if (d < 0)
			d = -d;
		if (d < bestd) {
			bestd = d;
			best = l;
		}
	}
	return best;
}

/* map a level onto the vendor table and apply the selected code curve */
static unsigned int w737_bl_map(unsigned int level, u8 *code_hi, u8 *code_lo,
				u8 *r30, u8 *f9, u8 e[9])
{
	unsigned int t16, lo, frac, hi, i;
	int code0, code1, code, idx0, idx1, f9v;

	level = clamp_t(unsigned int, level, 0, W737_BL_MAX);
	t16 = 16 + (u64)level * 99 * 16 / W737_BL_MAX;
	lo = t16 >> 4;
	frac = t16 & 15;
	hi = min(lo + 1, 100u);

	code0 = w737_table_code(lo);
	code1 = w737_table_code(hi);
	code = code0 + (code1 - code0) * (int)frac / 16;

	if (w737_bl_curve == 8 && w737_bl_map_valid) {
		unsigned int p16 = (u64)level * 100 * 16 / W737_BL_MAX;
		unsigned int i = p16 >> 4;
		unsigned int f = p16 & 15;
		unsigned int yv;

		if (i > 99)
			i = 99;
		yv = w737_bl_map_pts[i] +
		     (w737_bl_map_pts[i + 1] - w737_bl_map_pts[i]) * f / 16;
		code = W737_CODE_MIN +
		       (int)(((s64)W737_CODE_MAX - W737_CODE_MIN) * (s64)yv / 1000);
		lo = w737_bl_nearest_level(code);
		hi = min(lo + 1, 100u);
		frac = 0;
	} else if (w737_bl_curve) {
		u64 x = (u64)level * 1000 / W737_BL_MAX;	/* 0..1000 */
		u64 y;

		switch (w737_bl_curve) {
		case 2:
			y = x * x / 1000;
			break;
		case 3:
			y = int_sqrt(x * 1000);
			break;
		case 4:
			y = x * int_sqrt(x * 1000) / 1000;
			break;
		case 5:
			y = x * x / 1000 * x / 1000;
			break;
		case 6:					/* smoothstep: slow ends, fast middle */
			y = 3 * x * x / 1000 - 2 * x * x / 1000 * x / 1000;
			break;
		default:
			y = x;
			break;
		}
		code = W737_CODE_MIN +
		       (int)(((s64)W737_CODE_MAX - W737_CODE_MIN) * (s64)y / 1000);
		lo = w737_bl_nearest_level(code);
		hi = min(lo + 1, 100u);
		frac = 0;
	}

	idx0 = w737_bl_idx[lo];
	idx1 = w737_bl_idx[hi];
	if (frac) {
		idx0 += (idx1 - idx0) * (int)frac / 16;
		idx1 = idx0;
	}
	idx0 = clamp_t(int, idx0, 0, 64);
	idx1 = clamp_t(int, idx1, 0, 64);

	*code_hi = code >> 8;
	*code_lo = code & 0xff;
	*r30 = w737_bl_30[idx0];
	f9v = w737_bl_f9[idx0] + (w737_bl_f9[idx1] - w737_bl_f9[idx0]) *
				 (int)frac / 16;
	*f9 = clamp_t(int, f9v, 0, 255);

	for (i = 0; i < 9; i++) {
		int v0 = w737_bl_e[lo * 9 + i];
		int v1 = w737_bl_e[hi * 9 + i];
		int v = v0 + (v1 - v0) * (int)frac / 16;

		e[i] = clamp_t(int, v, 0, 255);
	}
	return lo;
}

static int w737_bl_set_level(struct w737_aux_backlight *ctx, unsigned int level,
			     bool full)
{
	u8 code_hi, code_lo, r30, f9, e[9];
	unsigned int pos;
	u8 a[][3] = {
		{ 0x0f, 0xff, 0x00 }, { 0x9d, 0 }, { 0x9b, 0 },
		{ 0x0f, 0xff, 0x02 }, { 0x30, 0 }, { 0x33, 0 },
		{ 0x0e, 0x80, 0x90 }, { 0x02, 0x7f, 0x01 },
		{ 0x07, 0xff, 0x04 },
	};
	static const u32 a_addr[] = {
		W737_DPCD_CTRL, W737_DPCD_DATA, W737_DPCD_DATA, W737_DPCD_CTRL,
		W737_DPCD_DATA, W737_DPCD_DATA, W737_DPCD_CTRL, W737_DPCD_CTRL,
		W737_DPCD_CTRL,
	};
	u8 buf[3];
	int i, ret, r33;

	pos = w737_bl_map(level, &code_hi, &code_lo, &r30, &f9, e);
	a[1][1] = code_hi;
	a[2][1] = code_lo;
	a[4][1] = r30;
	a[6][2] = pos >= 100 ? 0x80 : 0x90;

	ret = w737_bl_unlock(ctx);
	if (ret)
		return ret;
	r33 = w737_bl_read_r33(ctx);
	if (r33 < 0)
		return r33;
	a[5][1] = r33;

	/* Block A */
	for (i = 0; i < ARRAY_SIZE(a); i++) {
		ret = w737_aux_write(ctx, a_addr[i], a[i],
				     a_addr[i] == W737_DPCD_CTRL ? 3 : 2);
		if (ret)
			goto lost;
	}

	/* Block C: commit */
	usleep_range(600, 900);
	ret = W737_AUXW(ctx, W737_DPCD_DATA, 0x32, 0x01);

	/* Block D */
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x02, 0xeb, 0x91);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x09, 0xf0, 0xef);
	if (!ret) {
		buf[0] = 0xf9;
		buf[1] = f9;
		ret = w737_aux_write(ctx, W737_DPCD_DATA, buf, 2);
	}
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_DATA, 0xf8, 0x19);

	/* Block E: colour/gamma, only on the settled value */
	if (!full)
		return ret;
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x02, 0xeb, 0x96);
	if (!ret) {
		buf[0] = 0x0e;
		buf[1] = 0x10;
		buf[2] = e[0];
		ret = w737_aux_write(ctx, W737_DPCD_CTRL, buf, 3);
	}
	for (i = 1; !ret && i <= 8; i++) {
		buf[0] = 0x10 + i;
		buf[1] = e[i];
		ret = w737_aux_write(ctx, W737_DPCD_DATA, buf, 2);
	}
	if (ret)
		goto lost;
	return 0;

lost:
	/* the panel may have lost power or reset: drop the cached state */
	ctx->unlocked = false;
	ctx->r33 = -1;
	return ret;
}

static int w737_bl_apply(struct w737_aux_backlight *ctx, bool full)
{
	unsigned int level = backlight_get_brightness(ctx->bl);
	int ret;

	if (level == ctx->applied && (ctx->full_sent || !full))
		return 0;
	pm_runtime_get_sync(ctx->pm_dev);
	ret = w737_bl_set_level(ctx, level, full);
	pm_runtime_put_autosuspend(ctx->pm_dev);
	if (ret) {
		ctx->applied = W737_BL_MAX + 1;
		ctx->full_sent = false;
		dev_err(&ctx->bl->dev, "setting brightness %u failed: %d\n",
			level, ret);
	} else {
		ctx->applied = level;
		ctx->full_sent = full;
	}
	return ret;
}

static int w737_native_bl_update(struct backlight_device *bl)
{
	struct w737_aux_backlight *ctx = bl_get_data(bl);

	/* Coalesce: a burst of writes only schedules one apply. */
	mutex_lock(&ctx->lock);
	if (ctx->enabled && !delayed_work_pending(&ctx->work))
		mod_delayed_work(system_wq, &ctx->work, 0);
	mutex_unlock(&ctx->lock);
	return 0;
}

static void w737_native_bl_work(struct work_struct *work)
{
	struct w737_aux_backlight *ctx =
		container_of(to_delayed_work(work), struct w737_aux_backlight, work);

	mutex_lock(&ctx->lock);
	if (ctx->enabled) {
		w737_bl_apply(ctx, false);
		if (!delayed_work_pending(&ctx->finalize))
			mod_delayed_work(system_wq, &ctx->finalize,
					 msecs_to_jiffies(W737_BL_FINAL_MS));
	}
	mutex_unlock(&ctx->lock);
}

/* once the slider stops, re-send the full sequence so duty/gamma match too */
static void w737_native_bl_finalize(struct work_struct *work)
{
	struct w737_aux_backlight *ctx =
		container_of(to_delayed_work(work), struct w737_aux_backlight,
			     finalize);

	mutex_lock(&ctx->lock);
	if (ctx->enabled)
		w737_bl_apply(ctx, true);
	mutex_unlock(&ctx->lock);
}

/* runtime curve switch: echo 0..5 > /sys/class/backlight/w737_bl/w737_curve */
static ssize_t w737_curve_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", w737_bl_curve);
}

static ssize_t w737_curve_store(struct device *dev,
				struct device_attribute *attr, const char *buf,
				size_t count)
{
	struct w737_aux_backlight *ctx = w737_bl_ctx;
	int v, ret;

	ret = kstrtoint(buf, 0, &v);
	if (ret)
		return ret;
	if (v < 0 || v > 5)
		return -EINVAL;

	mutex_lock(&ctx->lock);
	w737_bl_curve = v;
	ctx->applied = W737_BL_MAX + 1;	/* force a re-apply */
	if (ctx->enabled)
		mod_delayed_work(system_wq, &ctx->work, 0);
	mutex_unlock(&ctx->lock);
	return count;
}

/* custom curve: 101 values 0..1000, y(t) from dark to bright */
static ssize_t w737_map_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	int i, n = 0;

	for (i = 0; i < 101; i++)
		n += sysfs_emit_at(buf, n, "%u ", w737_bl_map_pts[i]);
	n += sysfs_emit_at(buf, n, "%c", 10);
	return n;
}

static ssize_t w737_map_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	u16 pts[101];
	int n = 0;
	const char *p = buf;

	while (*p && n < 101) {
		unsigned int v = 0;
		bool got = false;

		while (*p == ' ' || *p == ',' || *p == 9 || *p == 10)
			p++;
		if (!*p)
			break;
		while (*p >= '0' && *p <= '9') {
			v = v * 10 + (*p - '0');
			p++;
			got = true;
			if (v > 100000)
				return -EINVAL;
		}
		if (!got)
			return -EINVAL;
		pts[n++] = min(v, 1000u);
	}
	if (n != 101)
		return -EINVAL;

	mutex_lock(&w737_bl_ctx->lock);
	memcpy(w737_bl_map_pts, pts, sizeof(pts));
	w737_bl_map_valid = true;
	w737_bl_curve = 8;
	w737_bl_ctx->applied = W737_BL_MAX + 1;
	if (w737_bl_ctx->enabled)
		mod_delayed_work(system_wq, &w737_bl_ctx->work, 0);
	mutex_unlock(&w737_bl_ctx->lock);
	return count;
}

static DEVICE_ATTR_RW(w737_map);


static DEVICE_ATTR_RW(w737_curve);

static void w737_native_bl_disable(struct w737_aux_backlight *ctx)
{
	if (!ctx)
		return;
	mutex_lock(&ctx->lock);
	ctx->enabled = false;
	/* panel power is gone: forget everything cached about it */
	ctx->unlocked = false;
	ctx->r33 = -1;
	ctx->applied = W737_BL_MAX + 1;
	ctx->full_sent = false;
	mutex_unlock(&ctx->lock);
	cancel_delayed_work_sync(&ctx->finalize);
	cancel_delayed_work_sync(&ctx->work);
}

static void w737_native_bl_enable(struct w737_aux_backlight *ctx)
{
	if (!ctx)
		return;
	mutex_lock(&ctx->lock);
	ctx->enabled = true;
	ctx->unlocked = false;
	ctx->r33 = -1;
	ctx->applied = W737_BL_MAX + 1;
	ctx->full_sent = false;
	mod_delayed_work(system_wq, &ctx->work,
			 msecs_to_jiffies(W737_BL_APPLY_DELAY));
	mutex_unlock(&ctx->lock);
}

static void w737_native_bl_cleanup(void *data)
{
	struct w737_aux_backlight *ctx = data;

	device_remove_file(&ctx->bl->dev, &dev_attr_w737_map);
	device_remove_file(&ctx->bl->dev, &dev_attr_w737_curve);
	w737_bl_ctx = NULL;
	w737_native_bl_disable(ctx);
}

static const struct backlight_ops w737_native_bl_ops = {
	.update_status = w737_native_bl_update,
};

static struct w737_aux_backlight *
w737_native_bl_register(struct device *dev, struct regmap *regmap,
			struct mutex *comms, struct device *pm_dev)
{
	struct w737_aux_backlight *ctx;
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = W737_BL_MAX,
		.brightness = W737_BL_MAX,
	};
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	ctx->regmap = regmap;
	ctx->comms = comms;
	ctx->pm_dev = pm_dev;
	ctx->r33 = -1;
	ctx->applied = W737_BL_MAX + 1;
	mutex_init(&ctx->lock);
	INIT_DELAYED_WORK(&ctx->work, w737_native_bl_work);
	INIT_DELAYED_WORK(&ctx->finalize, w737_native_bl_finalize);
	ctx->bl = devm_backlight_device_register(dev, "w737_bl", dev, ctx,
						 &w737_native_bl_ops, &props);
	if (IS_ERR(ctx->bl))
		return ERR_CAST(ctx->bl);
	for (ret = 0; ret < 101; ret++)
		w737_bl_map_pts[ret] = ret * 10;	/* identity */
	w737_bl_ctx = ctx;
	device_create_file(&ctx->bl->dev, &dev_attr_w737_curve);
	device_create_file(&ctx->bl->dev, &dev_attr_w737_map);
	ret = devm_add_action_or_reset(dev, w737_native_bl_cleanup, ctx);
	if (ret)
		return ERR_PTR(ret);
	return ctx;
}
