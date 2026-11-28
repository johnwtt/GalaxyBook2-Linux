/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Samsung W737 vendor brightness, from panel-w737 (the working firmware-
 * handoff stack): DP AUX native transactions driven straight through the
 * bridge's AUX registers, the "PARAAUX-REG" key written on every change,
 * and the level applied 1 s after video starts. Each AUX transaction holds
 * comms_mutex so it never interleaves with the bridge's own AUX use.
 */
#include <linux/backlight.h>
#include <linux/regmap.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>
#include "panel-w737-tables.h"

struct w737_aux_backlight {
	struct regmap *regmap;
	struct mutex *comms;		/* the bridge's comms_mutex */
	struct device *pm_dev;
	struct backlight_device *bl;
	struct mutex lock;		/* enabled, and the AUX sequence */
	struct delayed_work work;
	bool enabled;			/* video running: brightness may be sent */
};

#define W737_DPCD_UNLOCK 0x490
#define W737_DPCD_CTRL 0x491
#define W737_DPCD_DATA 0x492
#define W737_DPCD_READ 0x493
#define W737_BL_APPLY_DELAY msecs_to_jiffies(1000)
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
		usleep_range(1000, 1500);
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

#define W737_AUXW(ctx, addr, ...) ({					\
	static const u8 __b[] = { __VA_ARGS__ };			\
	w737_aux_write(ctx, addr, __b, sizeof(__b));			\
})

/* "PARAAUX-REG" byte by byte into 0x490; it reads back non-zero once open */
static int w737_bl_unlock(struct w737_aux_backlight *ctx)
{
	static const char key[] = "PARAAUX-REG";
	int i, t, ret;

	for (t = 0; t < 5; t++) {
		for (i = 0; i < sizeof(key) - 1; i++) {
			ret = w737_aux_write(ctx, W737_DPCD_UNLOCK, (const u8 *)&key[i], 1);
			if (ret)
				return ret;
		}
		ret = w737_aux_read1(ctx, W737_DPCD_UNLOCK);
		if (ret != 0)
			return ret < 0 ? ret : 0;
		msleep(50);
	}
	return -EACCES;
}

/* Panel register read: bank 0x04, offset 0x26 (the "R33" value) */
static int w737_bl_read_r33(struct w737_aux_backlight *ctx)
{
	int ret;

	ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x02, 0x7f, 0x01);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x07, 0xff, 0x04);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_DATA, 0x03, 0x04);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_DATA, 0x06, 0x26);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_DATA, 0x0a);
	return ret ? ret : w737_aux_read1(ctx, W737_DPCD_READ);
}

/*
 * SAMOPanelARM.sys FUN_140005a28 for level 1..100: Blocks A, C, D, E. Block B
 * (33 gamma bytes the Windows driver computes from the panel's MTP) is not
 * sent, so Block C re-latches the gamma the firmware loaded. Level 0 would
 * mean DPCD 0x600 <- 02 (panel off) in Windows and is never used here.
 */
static int w737_bl_set_level(struct w737_aux_backlight *ctx, unsigned int level)
{
	unsigned int idx = w737_bl_idx[level];
	const u8 *e = &w737_bl_e[level * 9];
	u8 a[][3] = {
		{ 0x0f, 0xff, 0x00 }, { 0x9d, w737_bl_9d9b[level * 2] },
		{ 0x9b, w737_bl_9d9b[level * 2 + 1] }, { 0x0f, 0xff, 0x02 },
		{ 0x30, w737_bl_30[idx] }, { 0x33, 0 },
		{ 0x0e, 0x80, level < 100 ? 0x90 : 0x80 },
		{ 0x02, 0x7f, 0x01 }, { 0x07, 0xff, 0x04 },
	};
	static const u32 a_addr[] = {
		W737_DPCD_CTRL, W737_DPCD_DATA, W737_DPCD_DATA, W737_DPCD_CTRL,
		W737_DPCD_DATA, W737_DPCD_DATA, W737_DPCD_CTRL, W737_DPCD_CTRL,
		W737_DPCD_CTRL,
	};
	u8 buf[3];
	int i, ret, r33;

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
			return ret;
	}

	/* Block C: commit */
	usleep_range(1000, 1500);
	ret = W737_AUXW(ctx, W737_DPCD_DATA, 0x32, 0x01);

	/* Block D */
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x02, 0xeb, 0x91);
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_CTRL, 0x09, 0xf0, 0xef);
	if (!ret) {
		buf[0] = 0xf9;
		buf[1] = w737_bl_f9[idx];
		ret = w737_aux_write(ctx, W737_DPCD_DATA, buf, 2);
	}
	if (!ret)
		ret = W737_AUXW(ctx, W737_DPCD_DATA, 0xf8, 0x19);

	/* Block E */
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
	return ret;
}

static int w737_bl_apply(struct w737_aux_backlight *ctx)
{
	unsigned int level = clamp(backlight_get_brightness(ctx->bl), 1, 100);
	int ret;

	pm_runtime_get_sync(ctx->pm_dev);
	ret = w737_bl_set_level(ctx, level);
	pm_runtime_put_autosuspend(ctx->pm_dev);
	if (ret)
		dev_err(&ctx->bl->dev, "setting brightness %u failed: %d\n",
			level, ret);
	return ret;
}

static int w737_native_bl_update(struct backlight_device *bl)
{
	struct w737_aux_backlight *ctx = bl_get_data(bl);
	int ret = 0;

	/* While disabled the level is only stored; enable applies it */
	mutex_lock(&ctx->lock);
	if (ctx->enabled && !delayed_work_pending(&ctx->work))
		ret = w737_bl_apply(ctx);
	mutex_unlock(&ctx->lock);
	return ret;
}

static void w737_native_bl_work(struct work_struct *work)
{
	struct w737_aux_backlight *ctx =
		container_of(to_delayed_work(work), struct w737_aux_backlight, work);

	mutex_lock(&ctx->lock);
	if (ctx->enabled)
		w737_bl_apply(ctx);
	mutex_unlock(&ctx->lock);
}

static void w737_native_bl_disable(struct w737_aux_backlight *ctx)
{
	if (!ctx)
		return;
	mutex_lock(&ctx->lock);
	ctx->enabled = false;
	mutex_unlock(&ctx->lock);
	cancel_delayed_work_sync(&ctx->work);
}

static void w737_native_bl_enable(struct w737_aux_backlight *ctx)
{
	if (!ctx)
		return;
	mutex_lock(&ctx->lock);
	ctx->enabled = true;
	mod_delayed_work(system_wq, &ctx->work, W737_BL_APPLY_DELAY);
	mutex_unlock(&ctx->lock);
}

static void w737_native_bl_cleanup(void *data)
{
	w737_native_bl_disable(data);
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
		.max_brightness = 100,
		.brightness = 100,
	};
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return ERR_PTR(-ENOMEM);
	ctx->regmap = regmap;
	ctx->comms = comms;
	ctx->pm_dev = pm_dev;
	mutex_init(&ctx->lock);
	INIT_DELAYED_WORK(&ctx->work, w737_native_bl_work);
	ctx->bl = devm_backlight_device_register(dev, "w737_bl", dev, ctx,
						&w737_native_bl_ops, &props);
	if (IS_ERR(ctx->bl))
		return ERR_CAST(ctx->bl);
	ret = devm_add_action_or_reset(dev, w737_native_bl_cleanup, ctx);
	if (ret)
		return ERR_PTR(ret);
	return ctx;
}
