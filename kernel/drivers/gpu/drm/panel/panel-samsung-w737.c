// SPDX-License-Identifier: GPL-2.0-only
/*
 * Internal display of the Samsung Galaxy Book2 (SM-W737)
 *
 * The 2160x1440 eDP panel sits behind a TI SN65DSI86 bridge that is fed by
 * both DSI hosts in bonded mode, each carrying one half of every line. The
 * firmware configures the bridge, trains the eDP link and powers the panel,
 * and nothing documents how to redo that, so this driver leaves all of it
 * alone: it only declares the mode the firmware set up and attaches both
 * DSI links, so the DSI hosts keep streaming the same video.
 *
 * Based on the panel driver of a working Debian 6.12 port for this device.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct w737_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi[2];
};

/* Verified native dual-DSI timing; DRM mode sets the DSI PLL on each modeset. */
static const struct drm_display_mode w737_mode = {
	.clock = 206570,
	.hdisplay = 2160,
	.hsync_start = 2160 + 48,
	.hsync_end = 2160 + 48 + 32,
	.htotal = 2160 + 48 + 32 + 80,
	.vdisplay = 1440,
	.vsync_start = 1440 + 3,
	.vsync_end = 1440 + 3 + 6,
	.vtotal = 1440 + 3 + 6 + 35,
	.width_mm = 254,
	.height_mm = 169,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int w737_get_modes(struct drm_panel *panel,
			  struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &w737_mode);
}

static const struct drm_panel_funcs w737_panel_funcs = {
	.get_modes = w737_get_modes,
};

static int w737_probe(struct mipi_dsi_device *dsi)
{
	const struct mipi_dsi_device_info info = {
		.type = "w737",
		.channel = 0,
	};
	struct device *dev = &dsi->dev;
	struct mipi_dsi_host *dsi1_host;
	struct device_node *dsi1;
	struct w737_panel *ctx;
	int i, ret;

	ctx = devm_drm_panel_alloc(dev, struct w737_panel, panel,
				   &w737_panel_funcs, DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	/* The second input port leads to the DSI1 host */
	dsi1 = of_graph_get_remote_node(dev->of_node, 1, -1);
	if (!dsi1)
		return dev_err_probe(dev, -ENODEV, "cannot get secondary DSI node\n");

	dsi1_host = of_find_mipi_dsi_host_by_node(dsi1);
	of_node_put(dsi1);
	if (!dsi1_host)
		return dev_err_probe(dev, -EPROBE_DEFER, "cannot get secondary DSI host\n");

	ctx->dsi[0] = dsi;
	ctx->dsi[1] = devm_mipi_dsi_device_register_full(dev, dsi1_host, &info);
	if (IS_ERR(ctx->dsi[1]))
		return dev_err_probe(dev, PTR_ERR(ctx->dsi[1]),
				     "cannot get secondary DSI device\n");

	mipi_dsi_set_drvdata(dsi, ctx);
	drm_panel_add(&ctx->panel);

	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++) {
		ctx->dsi[i]->lanes = 4;
		ctx->dsi[i]->format = MIPI_DSI_FMT_RGB888;
		ctx->dsi[i]->mode_flags = MIPI_DSI_MODE_VIDEO;

		ret = devm_mipi_dsi_attach(dev, ctx->dsi[i]);
		if (ret < 0) {
			drm_panel_remove(&ctx->panel);
			return dev_err_probe(dev, ret, "cannot attach to DSI%d host\n", i);
		}
	}

	return 0;
}

static void w737_remove(struct mipi_dsi_device *dsi)
{
	struct w737_panel *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id w737_of_match[] = {
	{ .compatible = "samsung,w737-panel" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, w737_of_match);

static struct mipi_dsi_driver w737_driver = {
	.probe = w737_probe,
	.remove = w737_remove,
	.driver = {
		.name = "panel-samsung-w737",
		.of_match_table = w737_of_match,
	},
};
module_mipi_dsi_driver(w737_driver);

MODULE_DESCRIPTION("Samsung Galaxy Book2 (SM-W737) firmware-initialized display");
MODULE_LICENSE("GPL");
