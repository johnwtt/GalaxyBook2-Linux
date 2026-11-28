// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Galaxy Book2 (SM-W737) — внутренняя AMOLED-панель, bonded dual-DSI.
 *
 * Прошивка инициализирует панель при холодном старте и оставляет её
 * работающей, поэтому драйвер только объявляет фиксированный режим и не
 * трогает матрицу: ни reset, ни DCS-команд, ни питания.
 *
 * Параметры режима и формата линка восстановлены из состояния DSI/PHY/PLL
 * прошивки: 2160x1440@60, RGB888, 4 линии на линк, non-burst sync-event.
 *
 * Как и у truly,nt35597-2K-display, панель описывается как устройство с
 * двумя входными портами: драйвер сам регистрирует второй DSI-девайс на
 * слейв-хосте и прикрепляет оба — только так второй контроллер становится
 * компонентом DRM-мастера.
 */
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/of.h>
#include <linux/of_graph.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <linux/backlight.h>
#include <video/mipi_display.h>

struct w737_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi[2];
	struct backlight_device *bl;
	struct i2c_adapter *bridge;	/* SN65DSI86 I2C bus, for AUX */
	struct mutex bl_lock;		/* enabled, and the AUX sequence */
	bool enabled;			/* video running: brightness may be sent */
	struct delayed_work bl_apply;	/* the stored level, after enable */
};

/* After enable: let the mode set settle before touching the panel */
#define W737_BL_APPLY_DELAY		msecs_to_jiffies(1000)

static struct mipi_dsi_device *w737_slave;

/* Verified native dual-DSI timing; the DRM mode drives the DSI PLL per modeset. */
static const struct drm_display_mode w737_mode = {
	.clock		= 206570,
	.hdisplay	= 2160,
	.hsync_start	= 2208,
	.hsync_end	= 2240,
	.htotal		= 2320,
	.vdisplay	= 1440,
	.vsync_start	= 1443,
	.vsync_end	= 1449,
	.vtotal		= 1484,
	.width_mm	= 254,
	.height_mm	= 169,
	.type		= DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int w737_get_modes(struct drm_panel *panel,
			  struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &w737_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	return 1;
}

/* --- brightness: Samsung's Windows sequence over the bridge's DP AUX --- */

#include "panel-w737-tables.h"

#define W737_BRIDGE_ADDR		0x2c
#define SN_AUX_WDATA(x)			(0x64 + (x))
#define SN_AUX_ADDR_19_16		0x74
#define SN_AUX_LENGTH			0x77
#define SN_AUX_CMD			0x78
#define SN_AUX_CMD_SEND			BIT(0)
#define SN_AUX_RDATA(x)			(0x79 + (x))
#define SN_AUX_CMD_STATUS		0xf4
#define SN_AUX_STATUS_ERRORS		(BIT(3) | BIT(5) | BIT(6))
#define DP_AUX_NATIVE_WRITE_CMD		0x8
#define DP_AUX_NATIVE_READ_CMD		0x9

#define W737_DPCD_UNLOCK		0x490
#define W737_DPCD_CTRL			0x491
#define W737_DPCD_DATA			0x492
#define W737_DPCD_READ			0x493

static int w737_br_write(struct w737_panel *ctx, u8 reg, u8 val)
{
	union i2c_smbus_data d = { .byte = val };

	return i2c_smbus_xfer(ctx->bridge, W737_BRIDGE_ADDR, 0, I2C_SMBUS_WRITE,
			      reg, I2C_SMBUS_BYTE_DATA, &d);
}

static int w737_br_read(struct w737_panel *ctx, u8 reg)
{
	union i2c_smbus_data d;
	int ret;

	ret = i2c_smbus_xfer(ctx->bridge, W737_BRIDGE_ADDR, 0, I2C_SMBUS_READ,
			     reg, I2C_SMBUS_BYTE_DATA, &d);
	return ret < 0 ? ret : d.byte;
}

/* One DP AUX native transaction of up to 16 bytes through the bridge */
static int w737_aux(struct w737_panel *ctx, u8 cmd, u32 addr, const u8 *buf,
		    unsigned int len)
{
	u8 hdr[4] = { (addr >> 16) & 0x0f, addr >> 8, addr, len };
	int i, ret, val;

	for (i = 0; cmd == DP_AUX_NATIVE_WRITE_CMD && i < len; i++) {
		ret = w737_br_write(ctx, SN_AUX_WDATA(i), buf[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(hdr); i++) {
		ret = w737_br_write(ctx, SN_AUX_ADDR_19_16 + i, hdr[i]);
		if (ret)
			return ret;
	}
	ret = w737_br_write(ctx, SN_AUX_CMD_STATUS, SN_AUX_STATUS_ERRORS);
	if (!ret)
		ret = w737_br_write(ctx, SN_AUX_CMD, cmd << 4 | SN_AUX_CMD_SEND);
	if (ret)
		return ret;

	for (i = 0; i < 50; i++) {
		val = w737_br_read(ctx, SN_AUX_CMD);
		if (val < 0)
			return val;
		if (!(val & SN_AUX_CMD_SEND))
			break;
		usleep_range(1000, 1500);
	}
	if (i == 50)
		return -ETIMEDOUT;

	val = w737_br_read(ctx, SN_AUX_CMD_STATUS);
	if (val < 0)
		return val;
	return (val & SN_AUX_STATUS_ERRORS) ? -EIO : 0;
}

static int w737_aux_write(struct w737_panel *ctx, u32 addr, const u8 *buf,
			  unsigned int len)
{
	return w737_aux(ctx, DP_AUX_NATIVE_WRITE_CMD, addr, buf, len);
}

static int w737_aux_read1(struct w737_panel *ctx, u32 addr)
{
	int ret = w737_aux(ctx, DP_AUX_NATIVE_READ_CMD, addr, NULL, 1);

	return ret ? ret : w737_br_read(ctx, SN_AUX_RDATA(0));
}

#define W737_AUXW(ctx, addr, ...) ({					\
	static const u8 __b[] = { __VA_ARGS__ };			\
	w737_aux_write(ctx, addr, __b, sizeof(__b));			\
})

/* "PARAAUX-REG" byte by byte into 0x490; it reads back non-zero once open */
static int w737_bl_unlock(struct w737_panel *ctx)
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
static int w737_bl_read_r33(struct w737_panel *ctx)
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
static int w737_bl_set_level(struct w737_panel *ctx, unsigned int level)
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

static void w737_put_bridge(void *adapter)
{
	i2c_put_adapter(adapter);
}

static int w737_bl_apply(struct w737_panel *ctx)
{
	unsigned int level = clamp(backlight_get_brightness(ctx->bl), 1, 100);
	int ret;

	ret = w737_bl_set_level(ctx, level);
	if (ret)
		dev_err(&ctx->bl->dev, "setting brightness %u failed: %d\n",
			level, ret);
	return ret;
}

static int w737_bl_update_status(struct backlight_device *bl)
{
	struct w737_panel *ctx = bl_get_data(bl);
	int ret = 0;

	/* While disabled the level is only stored; enable applies it */
	mutex_lock(&ctx->bl_lock);
	if (ctx->enabled && !delayed_work_pending(&ctx->bl_apply))
		ret = w737_bl_apply(ctx);
	mutex_unlock(&ctx->bl_lock);
	return ret;
}

static void w737_bl_apply_work(struct work_struct *work)
{
	struct w737_panel *ctx = container_of(to_delayed_work(work),
					      struct w737_panel, bl_apply);

	mutex_lock(&ctx->bl_lock);
	if (ctx->enabled)
		w737_bl_apply(ctx);
	mutex_unlock(&ctx->bl_lock);
}

static int w737_enable(struct drm_panel *panel)
{
	struct w737_panel *ctx = container_of(panel, struct w737_panel, panel);

	if (!ctx->bl)
		return 0;
	mutex_lock(&ctx->bl_lock);
	ctx->enabled = true;
	mod_delayed_work(system_wq, &ctx->bl_apply, W737_BL_APPLY_DELAY);
	mutex_unlock(&ctx->bl_lock);
	return 0;
}

static int w737_disable(struct drm_panel *panel)
{
	struct w737_panel *ctx = container_of(panel, struct w737_panel, panel);

	if (!ctx->bl)
		return 0;
	mutex_lock(&ctx->bl_lock);
	ctx->enabled = false;
	mutex_unlock(&ctx->bl_lock);
	cancel_delayed_work_sync(&ctx->bl_apply);
	return 0;
}

static ssize_t dcs_store(struct device *dev,
			      struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct mipi_dsi_device *dsi = w737_slave ? w737_slave : to_mipi_dsi_device(dev);
	unsigned int cmd, val = 0, val2 = 0;
	int n, ret;

	n = sscanf(buf, "%x %x %x", &cmd, &val, &val2);
	if (n < 1)
		return -EINVAL;

	if (n >= 3) {
		u8 v[2] = { val, val2 };

		ret = mipi_dsi_dcs_write(dsi, cmd, v, 2);
	} else if (n == 2) {
		u8 v = val;

		ret = mipi_dsi_dcs_write(dsi, cmd, &v, 1);
	} else {
		ret = mipi_dsi_dcs_write(dsi, cmd, NULL, 0);
	}
	if (ret < 0)
		return ret;

	return count;
}
static DEVICE_ATTR_WO(dcs);


/* --- vendor-style access to the SN65DSI86 CSRs over DSI generic writes --- */

static int w737_bridge_wr(struct mipi_dsi_device *dsi, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };

	return mipi_dsi_generic_write(dsi, buf, sizeof(buf));
}

static ssize_t bridge_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct mipi_dsi_device *dsi = w737_slave ? w737_slave : to_mipi_dsi_device(dev);
	unsigned int reg, val;

	if (sscanf(buf, "%x %x", &reg, &val) != 2)
		return -EINVAL;

	if (w737_bridge_wr(dsi, reg, val) < 0)
		return -EIO;

	return count;
}
static DEVICE_ATTR_WO(bridge);

static ssize_t auxw_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct mipi_dsi_device *dsi = w737_slave ? w737_slave : to_mipi_dsi_device(dev);
	unsigned int addr, len, i;
	u8 data[16];
	const char *p = buf;

	{
		int off = 0;

		if (sscanf(p, "%x %x%n", &addr, &len, &off) < 2)
			return -EINVAL;
		if (len > sizeof(data) || len == 0)
			return -EINVAL;

		p += off;
		for (i = 0; i < len; i++) {
			unsigned int v;
			int used = 0;

			if (sscanf(p, "%x%n", &v, &used) != 1)
				return -EINVAL;
			data[i] = v;
			p += used;
		}
	}

	for (i = 0; i < len; i++)
		w737_bridge_wr(dsi, 0x64 + i, data[i]);

	w737_bridge_wr(dsi, 0x74, (addr >> 16) & 0x0f);
	w737_bridge_wr(dsi, 0x75, (addr >> 8) & 0xff);
	w737_bridge_wr(dsi, 0x76, addr & 0xff);
	w737_bridge_wr(dsi, 0x77, len);
	w737_bridge_wr(dsi, 0xf4, 0x68);
	w737_bridge_wr(dsi, 0x78, 0x81);   /* native WRITE + SEND (0x8<<4|1) */

	return count;
}
static DEVICE_ATTR_WO(auxw);

static u8 g_rd[8];
static int g_rd_len;

static ssize_t bridger_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mipi_dsi_device *dsi = w737_slave ? w737_slave : to_mipi_dsi_device(dev);
	unsigned int reg, len = 1;
	u8 addr[2];
	ssize_t ret;

	if (sscanf(buf, "%x %x", &reg, &len) < 1)
		return -EINVAL;
	if (len > sizeof(g_rd))
		return -EINVAL;

	addr[0] = reg & 0xff;
	addr[1] = (reg >> 8) & 0xff;
	ret = mipi_dsi_generic_read(dsi, addr, 2, g_rd, len);
	if (ret < 0)
		return ret;

	g_rd_len = len;
	return count;
}

static ssize_t bridger_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	int i, n = 0;

	for (i = 0; i < g_rd_len; i++)
		n += sprintf(buf + n, "%02x ", g_rd[i]);
	n += sprintf(buf + n, "\n");
	return n;
}
static DEVICE_ATTR_RW(bridger);

static const struct backlight_ops w737_bl_ops = {
	.update_status = w737_bl_update_status,
};

static const struct drm_panel_funcs w737_panel_funcs = {
	.enable = w737_enable,
	.disable = w737_disable,
	.get_modes = w737_get_modes,
};

static int w737_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct mipi_dsi_device *dsi1_dev;
	struct device_node *dsi1_node;
	struct mipi_dsi_host *dsi1_host;
	struct w737_panel *ctx;
	int i, ret;

	const struct mipi_dsi_device_info info = {
		.type = "w737",
		.channel = 0,
		.node = NULL,
	};

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	mutex_init(&ctx->bl_lock);
	INIT_DELAYED_WORK(&ctx->bl_apply, w737_bl_apply_work);

	{
		struct device_node *np;

		np = of_parse_phandle(dev->of_node, "samsung,bridge-i2c", 0);
		if (np) {
			ctx->bridge = of_get_i2c_adapter_by_node(np);
			of_node_put(np);
			if (!ctx->bridge)
				return dev_err_probe(dev, -EPROBE_DEFER,
						     "bridge I2C bus not ready\n");
			ret = devm_add_action_or_reset(dev, w737_put_bridge,
						       ctx->bridge);
			if (ret)
				return ret;
		} else {
			dev_warn(dev, "no samsung,bridge-i2c: no brightness control\n");
		}
	}

	ctx->dsi[0] = dsi;

	/* Второй вход панели (port@1) ведёт на слейв-DSI. */
	dsi1_node = of_graph_get_remote_node(dev->of_node, 1, -1);
	if (!dsi1_node)
		return dev_err_probe(dev, -ENODEV,
				     "не найден remote-узел второго DSI\n");

	dsi1_host = of_find_mipi_dsi_host_by_node(dsi1_node);
	of_node_put(dsi1_node);
	if (!dsi1_host)
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "второй DSI-хост ещё не зарегистрирован\n");

	dsi1_dev = mipi_dsi_device_register_full(dsi1_host, &info);
	if (IS_ERR(dsi1_dev))
		return dev_err_probe(dev, PTR_ERR(dsi1_dev),
				     "не удалось зарегистрировать второй DSI-девайс\n");

	ctx->dsi[1] = dsi1_dev;
	w737_slave = dsi1_dev;
	mipi_dsi_set_drvdata(dsi, ctx);

	/*
	 * Before drm_panel_add() and the DSI attach: attaching lets msm bind
	 * and enable the panel at once, and w737_enable() needs ctx->bl then,
	 * or brightness stays stored but is never sent.
	 */
	if (ctx->bridge) {
		struct backlight_properties props = {
			.type = BACKLIGHT_RAW,
			.max_brightness = 100,
			.brightness = 100,
		};

		ctx->bl = devm_backlight_device_register(dev, "w737_bl", dev,
							 ctx, &w737_bl_ops,
							 &props);
		if (IS_ERR(ctx->bl)) {
			w737_slave = NULL;
			mipi_dsi_device_unregister(dsi1_dev);
			return dev_err_probe(dev, PTR_ERR(ctx->bl),
					     "backlight register failed\n");
		}
	}

	drm_panel_init(&ctx->panel, dev, &w737_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);
	drm_panel_add(&ctx->panel);

	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++) {
		ctx->dsi[i]->lanes = 4;
		ctx->dsi[i]->format = MIPI_DSI_FMT_RGB888;
		ctx->dsi[i]->mode_flags = MIPI_DSI_MODE_VIDEO;

		ret = mipi_dsi_attach(ctx->dsi[i]);
		if (ret < 0) {
			dev_err(dev, "attach линка %d не удался: %d\n", i, ret);
			goto err_attach;
		}
	}

	device_create_file(dev, &dev_attr_dcs);

	device_create_file(dev, &dev_attr_bridge);
	device_create_file(dev, &dev_attr_bridger);
	device_create_file(dev, &dev_attr_auxw);

	return 0;

err_attach:
	while (--i >= 0)
		mipi_dsi_detach(ctx->dsi[i]);
	drm_panel_remove(&ctx->panel);
	mipi_dsi_device_unregister(dsi1_dev);
	return ret;
}

static void w737_remove(struct mipi_dsi_device *dsi)
{
	struct w737_panel *ctx = mipi_dsi_get_drvdata(dsi);

	cancel_delayed_work_sync(&ctx->bl_apply);

	if (ctx->dsi[1]) {
		mipi_dsi_detach(ctx->dsi[1]);
		mipi_dsi_device_unregister(ctx->dsi[1]);
	}
	mipi_dsi_detach(ctx->dsi[0]);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id w737_of_match[] = {
	{ .compatible = "samsung,w737-panel" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, w737_of_match);

static struct mipi_dsi_driver w737_dsi_driver = {
	.probe = w737_probe,
	.remove = w737_remove,
	.driver = {
		.name = "panel-samsung-w737",
		.of_match_table = w737_of_match,
	},
};
module_mipi_dsi_driver(w737_dsi_driver);

MODULE_DESCRIPTION("Samsung Galaxy Book2 (SM-W737) fixed-mode dual-DSI panel");
MODULE_LICENSE("GPL");
