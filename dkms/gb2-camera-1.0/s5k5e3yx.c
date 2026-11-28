// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S5K5E3YX 5MP CMOS image sensor driver
 *
 * Register tables and power/timing parameters extracted from
 * com.qti.sensormodule.hnt_s5k5e3yx.bin (Samsung Galaxy Book2 SM-W737).
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#define S5K5E3YX_REG_CHIP_ID		0x0000
#define S5K5E3YX_CHIP_ID		0x5e30

#define S5K5E3YX_REG_MODE_SELECT	0x0100
#define S5K5E3YX_MODE_SW_STANDBY	0x00
#define S5K5E3YX_MODE_STREAMING		0x01

#define S5K5E3YX_REG_GROUP_HOLD		0x0104

#define S5K5E3YX_REG_EXPOSURE		0x0202
#define S5K5E3YX_EXPOSURE_MIN		1
#define S5K5E3YX_EXPOSURE_MARGIN	8
#define S5K5E3YX_EXPOSURE_DEFAULT	0x0200

#define S5K5E3YX_REG_ANALOG_GAIN	0x0204
#define S5K5E3YX_ANA_GAIN_MIN		0x0020 /* 1.0x */
#define S5K5E3YX_ANA_GAIN_MAX		0x0200 /* 16.0x */
#define S5K5E3YX_ANA_GAIN_STEP		1
#define S5K5E3YX_ANA_GAIN_DEFAULT	0x0020

#define S5K5E3YX_REG_FRAME_LENGTH	0x0340
#define S5K5E3YX_VTS_MAX		0xe220

#define S5K5E3YX_REG_LINE_LENGTH	0x0342

#define S5K5E3YX_REG_TEST_PATTERN	0x0601

#define S5K5E3YX_MCLK_FREQ		24000000
#define S5K5E3YX_PIXEL_RATE		179200000ULL
/* Matches 0x0820..0x0821 = 0x0380 (896 Mbps/lane DDR -> 448 MHz) over 2 lanes. */
#define S5K5E3YX_LINK_FREQ		448000000ULL
#define S5K5E3YX_DATA_LANES		2

#define S5K5E3YX_NATIVE_WIDTH		2576
#define S5K5E3YX_NATIVE_HEIGHT		1936
#define S5K5E3YX_PIXEL_ARRAY_LEFT	0
#define S5K5E3YX_PIXEL_ARRAY_TOP	2
#define S5K5E3YX_PIXEL_ARRAY_WIDTH	2576
#define S5K5E3YX_PIXEL_ARRAY_HEIGHT	1932

struct s5k_reg {
	u16 addr;
	u8 val;
};

static const struct regmap_config s5k5e3yx_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.reg_format_endian = REGMAP_ENDIAN_BIG,
};

struct s5k5e3yx_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts_def;
	const struct s5k_reg *regs;
	unsigned int num_regs;
};

static const struct s5k_reg s5k5e3yx_init_regs[] = {
	{ 0x3000, 0x04 },
	{ 0x3002, 0x03 },
	{ 0x3003, 0x04 },
	{ 0x3004, 0x05 },
	{ 0x3005, 0x00 },
	{ 0x3006, 0x10 },
	{ 0x3007, 0x0a },
	{ 0x3008, 0x55 },
	{ 0x3039, 0x00 },
	{ 0x303a, 0x00 },
	{ 0x303b, 0x00 },
	{ 0x3009, 0x05 },
	{ 0x300a, 0x55 },
	{ 0x300b, 0x38 },
	{ 0x300c, 0x10 },
	{ 0x3012, 0x14 },
	{ 0x3013, 0x00 },
	{ 0x3014, 0x22 },
	{ 0x300e, 0x79 },
	{ 0x3010, 0x68 },
	{ 0x3019, 0x03 },
	{ 0x301a, 0x00 },
	{ 0x301b, 0x06 },
	{ 0x301c, 0x00 },
	{ 0x301d, 0x22 },
	{ 0x301e, 0x00 },
	{ 0x301f, 0x10 },
	{ 0x3020, 0x00 },
	{ 0x3021, 0x00 },
	{ 0x3022, 0x0a },
	{ 0x3023, 0x1e },
	{ 0x3024, 0x00 },
	{ 0x3025, 0x00 },
	{ 0x3026, 0x00 },
	{ 0x3027, 0x00 },
	{ 0x3028, 0x1a },
	{ 0x3015, 0x00 },
	{ 0x3016, 0x84 },
	{ 0x3017, 0x00 },
	{ 0x3018, 0xa0 },
	{ 0x302b, 0x10 },
	{ 0x302c, 0x0a },
	{ 0x302d, 0x06 },
	{ 0x302e, 0x05 },
	{ 0x302f, 0x0e },
	{ 0x3030, 0x2f },
	{ 0x3031, 0x08 },
	{ 0x3032, 0x05 },
	{ 0x3033, 0x09 },
	{ 0x3034, 0x05 },
	{ 0x3035, 0x00 },
	{ 0x3036, 0x00 },
	{ 0x3037, 0x00 },
	{ 0x3038, 0x00 },
	{ 0x3088, 0x06 },
	{ 0x308a, 0x08 },
	{ 0x308c, 0x05 },
	{ 0x308e, 0x07 },
	{ 0x3090, 0x06 },
	{ 0x3092, 0x08 },
	{ 0x3094, 0x05 },
	{ 0x3096, 0x21 },
	{ 0x3055, 0x9e },
	{ 0x3099, 0x06 },
	{ 0x3070, 0x10 },
	{ 0x3085, 0x31 },
	{ 0x3086, 0x01 },
	{ 0x3064, 0x00 },
	{ 0x3062, 0x08 },
	{ 0x3061, 0x15 },
	{ 0x307b, 0x20 },
	{ 0x3068, 0x01 },
	{ 0x3074, 0x00 },
	{ 0x307d, 0x05 },
	{ 0x3045, 0x01 },
	{ 0x3046, 0x05 },
	{ 0x3047, 0x78 },
	{ 0x307f, 0xb1 },
	{ 0x3098, 0x01 },
	{ 0x305c, 0xf6 },
	{ 0x3063, 0x2f },
	{ 0x3400, 0x01 },
	{ 0x3235, 0x49 },
	{ 0x3233, 0x00 },
	{ 0x3234, 0x00 },
	{ 0x3300, 0x0c },
	{ 0x3203, 0x45 },
	{ 0x3205, 0x4d },
	{ 0x320b, 0x40 },
	{ 0x320c, 0x06 },
	{ 0x320d, 0xc0 },
	{ 0x3244, 0x00 },
	{ 0x3245, 0x00 },
	{ 0x3246, 0x01 },
	{ 0x3247, 0x00 },
	{ 0x3268, 0x88 },
	{ 0x3269, 0x01 },
};

static const struct s5k_reg s5k5e3yx_2576x1932_regs[] = {
	{ 0x0305, 0x06 },
	{ 0x0306, 0x00 },
	{ 0x0307, 0xe0 },
	{ 0x3c1f, 0x00 },
	{ 0x0820, 0x03 },
	{ 0x0821, 0x80 },
	{ 0x3c1c, 0x58 },
	{ 0x0114, 0x01 },
	{ 0x0340, 0x07 },
	{ 0x0341, 0xdf },
	{ 0x0342, 0x0b },
	{ 0x0343, 0x86 },
	{ 0x0344, 0x00 },
	{ 0x0345, 0x00 },
	{ 0x0346, 0x00 },
	{ 0x0347, 0x02 },
	{ 0x0348, 0x0a },
	{ 0x0349, 0x0f },
	{ 0x034a, 0x07 },
	{ 0x034b, 0x8d },
	{ 0x034c, 0x0a },
	{ 0x034d, 0x10 },
	{ 0x034e, 0x07 },
	{ 0x034f, 0x8c },
	{ 0x0900, 0x00 },
	{ 0x0901, 0x00 },
	{ 0x0383, 0x01 },
	{ 0x0387, 0x01 },
	{ 0x0204, 0x00 },
	{ 0x0205, 0x20 },
	{ 0x0202, 0x02 },
	{ 0x0203, 0x00 },
	{ 0x0200, 0x04 },
	{ 0x0201, 0x98 },
	{ 0x3941, 0x04 },
	{ 0x3942, 0xb5 },
	{ 0x3924, 0x2f },
	{ 0x3925, 0x10 },
	{ 0x3c31, 0x54 },
	{ 0x3c32, 0x60 },
	{ 0x3c08, 0x5d },
	{ 0x3c09, 0xc0 },
	{ 0x3320, 0x02 },
};

static const struct s5k_reg s5k5e3yx_1288x966_regs[] = {
	{ 0x0305, 0x06 },
	{ 0x0306, 0x00 },
	{ 0x0307, 0xe0 },
	{ 0x3c1f, 0x00 },
	{ 0x0820, 0x03 },
	{ 0x0821, 0x80 },
	{ 0x3c1c, 0x58 },
	{ 0x0114, 0x01 },
	{ 0x0340, 0x07 },
	{ 0x0341, 0xdf },
	{ 0x0342, 0x0b },
	{ 0x0343, 0x86 },
	{ 0x0344, 0x00 },
	{ 0x0345, 0x00 },
	{ 0x0346, 0x00 },
	{ 0x0347, 0x02 },
	{ 0x0348, 0x0a },
	{ 0x0349, 0x0f },
	{ 0x034a, 0x07 },
	{ 0x034b, 0x8d },
	{ 0x034c, 0x05 },
	{ 0x034d, 0x08 },
	{ 0x034e, 0x03 },
	{ 0x034f, 0xc6 },
	{ 0x0900, 0x01 },
	{ 0x0901, 0x22 },
	{ 0x0383, 0x01 },
	{ 0x0387, 0x03 },
	{ 0x0204, 0x00 },
	{ 0x0205, 0x20 },
	{ 0x0202, 0x02 },
	{ 0x0203, 0x00 },
	{ 0x0200, 0x04 },
	{ 0x0201, 0x98 },
	{ 0x3941, 0x04 },
	{ 0x3942, 0xb5 },
	{ 0x3924, 0x2f },
	{ 0x3925, 0x10 },
	{ 0x3c31, 0x54 },
	{ 0x3c32, 0x60 },
	{ 0x3c08, 0x5d },
	{ 0x3c09, 0xc0 },
	{ 0x3320, 0x02 },
};

static const struct s5k5e3yx_mode supported_modes[] = {
	{
		.width = S5K5E3YX_PIXEL_ARRAY_WIDTH,
		.height = S5K5E3YX_PIXEL_ARRAY_HEIGHT,
		.hts = 2950,
		.vts_def = 2015,
		.regs = s5k5e3yx_2576x1932_regs,
		.num_regs = ARRAY_SIZE(s5k5e3yx_2576x1932_regs),
	},
	{
		.width = 1288,
		.height = 966,
		.hts = 2950,
		.vts_def = 2015,
		.regs = s5k5e3yx_1288x966_regs,
		.num_regs = ARRAY_SIZE(s5k5e3yx_1288x966_regs),
	},
};

static const s64 link_freq_menu_items[] = {
	S5K5E3YX_LINK_FREQ,
};

static const char *const s5k5e3yx_test_pattern_menu[] = {
	"Disabled",
	"Solid Color",
	"Color Bars",
	"Fade to Grey Color Bars",
	"PN9",
};

struct s5k5e3yx {
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct regmap *regmap;

	struct clk *mclk;
	struct regulator *vana;
	struct regulator *vdig;
	struct regulator *vio;
	struct gpio_desc *reset_gpio;
	struct gpio_descs *enable_gpios;

	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *analogue_gain;

	const struct s5k5e3yx_mode *cur_mode;
};

static inline struct s5k5e3yx *to_s5k5e3yx(struct v4l2_subdev *sd)
{
	return container_of(sd, struct s5k5e3yx, sd);
}

static int s5k5e3yx_read_reg16(struct regmap *regmap, u16 reg, u16 *val)
{
	u8 buf[2];
	int ret;

	ret = regmap_bulk_read(regmap, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = ((u16)buf[0] << 8) | buf[1];
	return 0;
}

static int s5k5e3yx_write_reg8(struct regmap *regmap, u16 reg, u8 val)
{
	return regmap_write(regmap, reg, val);
}

static int s5k5e3yx_write_reg16(struct regmap *regmap, u16 reg, u16 val)
{
	u8 buf[2] = { val >> 8, val & 0xff };

	return regmap_bulk_write(regmap, reg, buf, sizeof(buf));
}

static int s5k5e3yx_write_regs(struct regmap *regmap,
			       const struct s5k_reg *regs, unsigned int num_regs)
{
	unsigned int i;
	int ret;

	for (i = 0; i < num_regs; i++) {
		ret = regmap_write(regmap, regs[i].addr, regs[i].val);
		if (ret)
			return ret;
	}

	return 0;
}

static int s5k5e3yx_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k5e3yx *sensor = to_s5k5e3yx(sd);
	int i, ret;

	gpiod_set_value_cansleep(sensor->reset_gpio, 1);

	/* Board rail-enable GPIOs (ACPI PEP GPIO129, GPIO127), if present. */
	if (sensor->enable_gpios) {
		for (i = 0; i < sensor->enable_gpios->ndescs; i++)
			gpiod_set_value_cansleep(sensor->enable_gpios->desc[i], 1);
	}

	ret = regulator_enable(sensor->vana);
	if (ret)
		goto err_en_gpios;
	usleep_range(1000, 1500);

	ret = regulator_enable(sensor->vdig);
	if (ret)
		goto err_vana;
	usleep_range(1000, 1500);

	ret = regulator_enable(sensor->vio);
	if (ret)
		goto err_vdig;
	usleep_range(1000, 1500);

	ret = clk_prepare_enable(sensor->mclk);
	if (ret)
		goto err_vio;
	usleep_range(1000, 1500);

	gpiod_set_value_cansleep(sensor->reset_gpio, 0);
	usleep_range(5000, 6000);

	return 0;

err_vio:
	regulator_disable(sensor->vio);
err_vdig:
	regulator_disable(sensor->vdig);
err_vana:
	regulator_disable(sensor->vana);
err_en_gpios:
	if (sensor->enable_gpios) {
		for (i = sensor->enable_gpios->ndescs - 1; i >= 0; i--)
			gpiod_set_value_cansleep(sensor->enable_gpios->desc[i], 0);
	}
	return ret;
}

static int s5k5e3yx_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct s5k5e3yx *sensor = to_s5k5e3yx(sd);
	int i;

	clk_disable_unprepare(sensor->mclk);
	usleep_range(1000, 1500);

	gpiod_set_value_cansleep(sensor->reset_gpio, 1);
	usleep_range(1000, 1500);

	regulator_disable(sensor->vio);
	usleep_range(1000, 1500);

	regulator_disable(sensor->vdig);
	usleep_range(1000, 1500);

	regulator_disable(sensor->vana);
	usleep_range(1000, 1500);

	if (sensor->enable_gpios) {
		for (i = sensor->enable_gpios->ndescs - 1; i >= 0; i--)
			gpiod_set_value_cansleep(sensor->enable_gpios->desc[i], 0);
	}

	usleep_range(10000, 12000);

	return 0;
}

static int s5k5e3yx_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s5k5e3yx *sensor =
		container_of(ctrl->handler, struct s5k5e3yx, ctrl_handler);
	struct i2c_client *client = v4l2_get_subdevdata(&sensor->sd);
	const struct s5k5e3yx_mode *mode = sensor->cur_mode;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		u32 max_exp = mode->height + ctrl->val - S5K5E3YX_EXPOSURE_MARGIN;

		__v4l2_ctrl_modify_range(sensor->exposure,
					 S5K5E3YX_EXPOSURE_MIN, max_exp, 1,
					 min_t(u32, sensor->exposure->val, max_exp));
	}

	if (!pm_runtime_get_if_in_use(&client->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_ANALOGUE_GAIN:
		ret = s5k5e3yx_write_reg16(sensor->regmap,
					   S5K5E3YX_REG_ANALOG_GAIN, ctrl->val);
		break;
	case V4L2_CID_EXPOSURE:
		ret = s5k5e3yx_write_reg16(sensor->regmap,
					   S5K5E3YX_REG_EXPOSURE, ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = s5k5e3yx_write_reg16(sensor->regmap,
					   S5K5E3YX_REG_FRAME_LENGTH,
					   mode->height + ctrl->val);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = s5k5e3yx_write_reg8(sensor->regmap,
					  S5K5E3YX_REG_TEST_PATTERN, ctrl->val);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	pm_runtime_put(&client->dev);
	return ret;
}

static const struct v4l2_ctrl_ops s5k5e3yx_ctrl_ops = {
	.s_ctrl = s5k5e3yx_set_ctrl,
};

static int s5k5e3yx_init_controls(struct s5k5e3yx *sensor)
{
	struct i2c_client *client = v4l2_get_subdevdata(&sensor->sd);
	const struct s5k5e3yx_mode *mode = sensor->cur_mode;
	struct v4l2_ctrl_handler *hdl = &sensor->ctrl_handler;
	struct v4l2_fwnode_device_properties props;
	u32 vblank_def = mode->vts_def - mode->height;
	u32 hblank = mode->hts - mode->width;
	int ret;

	v4l2_ctrl_handler_init(hdl, 8);

	sensor->link_freq = v4l2_ctrl_new_int_menu(hdl, &s5k5e3yx_ctrl_ops,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(link_freq_menu_items) - 1,
						   0, link_freq_menu_items);
	if (sensor->link_freq)
		sensor->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->pixel_rate = v4l2_ctrl_new_std(hdl, &s5k5e3yx_ctrl_ops,
					       V4L2_CID_PIXEL_RATE,
					       S5K5E3YX_PIXEL_RATE,
					       S5K5E3YX_PIXEL_RATE, 1,
					       S5K5E3YX_PIXEL_RATE);

	sensor->hblank = v4l2_ctrl_new_std(hdl, &s5k5e3yx_ctrl_ops,
					   V4L2_CID_HBLANK,
					   hblank, hblank, 1, hblank);
	if (sensor->hblank)
		sensor->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->vblank = v4l2_ctrl_new_std(hdl, &s5k5e3yx_ctrl_ops,
					   V4L2_CID_VBLANK,
					   vblank_def,
					   S5K5E3YX_VTS_MAX - mode->height,
					   1, vblank_def);

	sensor->exposure = v4l2_ctrl_new_std(hdl, &s5k5e3yx_ctrl_ops,
					     V4L2_CID_EXPOSURE,
					     S5K5E3YX_EXPOSURE_MIN,
					     mode->vts_def - S5K5E3YX_EXPOSURE_MARGIN,
					     1, S5K5E3YX_EXPOSURE_DEFAULT);

	sensor->analogue_gain = v4l2_ctrl_new_std(hdl, &s5k5e3yx_ctrl_ops,
						  V4L2_CID_ANALOGUE_GAIN,
						  S5K5E3YX_ANA_GAIN_MIN,
						  S5K5E3YX_ANA_GAIN_MAX,
						  S5K5E3YX_ANA_GAIN_STEP,
						  S5K5E3YX_ANA_GAIN_DEFAULT);

	v4l2_ctrl_new_std_menu_items(hdl, &s5k5e3yx_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(s5k5e3yx_test_pattern_menu) - 1,
				     0, 0, s5k5e3yx_test_pattern_menu);

	if (hdl->error) {
		ret = hdl->error;
		goto err_free;
	}

	ret = v4l2_fwnode_device_parse(&client->dev, &props);
	if (ret)
		goto err_free;

	ret = v4l2_ctrl_new_fwnode_properties(hdl, &s5k5e3yx_ctrl_ops, &props);
	if (ret)
		goto err_free;

	sensor->sd.ctrl_handler = hdl;
	return 0;

err_free:
	v4l2_ctrl_handler_free(hdl);
	return ret;
}

static int s5k5e3yx_identify(struct s5k5e3yx *sensor)
{
	struct i2c_client *client = v4l2_get_subdevdata(&sensor->sd);
	u16 val;
	int ret;

	ret = s5k5e3yx_read_reg16(sensor->regmap, S5K5E3YX_REG_CHIP_ID, &val);
	if (ret) {
		dev_err(&client->dev, "failed to read chip ID: %d\n", ret);
		return ret;
	}

	if (val != S5K5E3YX_CHIP_ID) {
		dev_err(&client->dev, "chip ID mismatch: got 0x%04x, expected 0x%04x\n",
			val, S5K5E3YX_CHIP_ID);
		return -ENODEV;
	}

	return 0;
}

static int s5k5e3yx_start_streaming(struct s5k5e3yx *sensor)
{
	const struct s5k5e3yx_mode *mode = sensor->cur_mode;
	int ret;

	ret = s5k5e3yx_write_regs(sensor->regmap, s5k5e3yx_init_regs,
				  ARRAY_SIZE(s5k5e3yx_init_regs));
	if (ret)
		return ret;

	ret = s5k5e3yx_write_regs(sensor->regmap, mode->regs,
				  mode->num_regs);
	if (ret)
		return ret;

	ret = __v4l2_ctrl_handler_setup(&sensor->ctrl_handler);
	if (ret)
		return ret;

	return s5k5e3yx_write_reg8(sensor->regmap, S5K5E3YX_REG_MODE_SELECT,
				   S5K5E3YX_MODE_STREAMING);
}

static int s5k5e3yx_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct s5k5e3yx *sensor = to_s5k5e3yx(sd);
	struct i2c_client *client = v4l2_get_subdevdata(sd);
	int ret = 0;

	if (enable) {
		ret = pm_runtime_resume_and_get(&client->dev);
		if (ret < 0)
			return ret;

		ret = s5k5e3yx_start_streaming(sensor);
		if (ret) {
			pm_runtime_mark_last_busy(&client->dev);
			pm_runtime_put_autosuspend(&client->dev);
		}
	} else {
		ret = s5k5e3yx_write_reg8(sensor->regmap,
					  S5K5E3YX_REG_MODE_SELECT,
					  S5K5E3YX_MODE_SW_STANDBY);
		usleep_range(5000, 6000);
		pm_runtime_mark_last_busy(&client->dev);
		pm_runtime_put_autosuspend(&client->dev);
	}

	return ret;
}

static int s5k5e3yx_enum_mbus_code(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *sd_state,
				   struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index > 0)
		return -EINVAL;

	/* Bayer order inferred for Samsung S5K5E3; unverified on panel/ISP. */
	code->code = MEDIA_BUS_FMT_SGRBG10_1X10;
	return 0;
}

static int s5k5e3yx_enum_frame_size(struct v4l2_subdev *sd,
				    struct v4l2_subdev_state *sd_state,
				    struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(supported_modes))
		return -EINVAL;

	if (fse->code != MEDIA_BUS_FMT_SGRBG10_1X10)
		return -EINVAL;

	fse->min_width = supported_modes[fse->index].width;
	fse->max_width = supported_modes[fse->index].width;
	fse->min_height = supported_modes[fse->index].height;
	fse->max_height = supported_modes[fse->index].height;
	return 0;
}

static void s5k5e3yx_update_pad_format(const struct s5k5e3yx_mode *mode,
				       struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->code = MEDIA_BUS_FMT_SGRBG10_1X10;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_601;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int s5k5e3yx_set_fmt(struct v4l2_subdev *sd,
			    struct v4l2_subdev_state *sd_state,
			    struct v4l2_subdev_format *fmt)
{
	struct s5k5e3yx *sensor = to_s5k5e3yx(sd);
	const struct s5k5e3yx_mode *mode;
	struct v4l2_mbus_framefmt *framefmt;

	mode = v4l2_find_nearest_size(supported_modes,
				      ARRAY_SIZE(supported_modes),
				      width, height,
				      fmt->format.width, fmt->format.height);

	s5k5e3yx_update_pad_format(mode, &fmt->format);
	framefmt = v4l2_subdev_state_get_format(sd_state, fmt->pad);
	*framefmt = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE && sensor->cur_mode != mode) {
		/*
		 * The blanking and exposure limits belong to the mode. Without
		 * this the full mode's vblank is kept, and the half-size mode
		 * runs with a 966-line frame (twice the frame rate, half the
		 * exposure range) while reporting the full mode's timing.
		 * state_lock is the control handler lock, so it is held here.
		 */
		u32 hblank = mode->hts - mode->width;
		u32 vblank_def = mode->vts_def - mode->height;
		int ret;

		sensor->cur_mode = mode;
		ret = __v4l2_ctrl_modify_range(sensor->hblank, hblank, hblank,
					       1, hblank);
		if (!ret)
			ret = __v4l2_ctrl_modify_range(sensor->vblank, vblank_def,
						       S5K5E3YX_VTS_MAX - mode->height,
						       1, vblank_def);
		if (!ret)	/* also re-ranges the exposure */
			ret = __v4l2_ctrl_s_ctrl(sensor->vblank, vblank_def);
		if (ret)
			return ret;
	}

	return 0;
}

static int s5k5e3yx_get_selection(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_selection *sel)
{
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		sel->r = *v4l2_subdev_state_get_crop(sd_state, sel->pad);
		return 0;
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = S5K5E3YX_NATIVE_WIDTH;
		sel->r.height = S5K5E3YX_NATIVE_HEIGHT;
		return 0;
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r.left = S5K5E3YX_PIXEL_ARRAY_LEFT;
		sel->r.top = S5K5E3YX_PIXEL_ARRAY_TOP;
		sel->r.width = S5K5E3YX_PIXEL_ARRAY_WIDTH;
		sel->r.height = S5K5E3YX_PIXEL_ARRAY_HEIGHT;
		return 0;
	default:
		return -EINVAL;
	}
}

static int s5k5e3yx_init_state(struct v4l2_subdev *sd,
			       struct v4l2_subdev_state *sd_state)
{
	struct v4l2_mbus_framefmt *fmt;
	struct v4l2_rect *crop;

	fmt = v4l2_subdev_state_get_format(sd_state, 0);
	s5k5e3yx_update_pad_format(&supported_modes[0], fmt);

	crop = v4l2_subdev_state_get_crop(sd_state, 0);
	crop->left = S5K5E3YX_PIXEL_ARRAY_LEFT;
	crop->top = S5K5E3YX_PIXEL_ARRAY_TOP;
	crop->width = S5K5E3YX_PIXEL_ARRAY_WIDTH;
	crop->height = S5K5E3YX_PIXEL_ARRAY_HEIGHT;

	return 0;
}

static const struct v4l2_subdev_video_ops s5k5e3yx_video_ops = {
	.s_stream = s5k5e3yx_s_stream,
};

static const struct v4l2_subdev_pad_ops s5k5e3yx_pad_ops = {
	.enum_mbus_code = s5k5e3yx_enum_mbus_code,
	.enum_frame_size = s5k5e3yx_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = s5k5e3yx_set_fmt,
	.get_selection = s5k5e3yx_get_selection,
};

static const struct v4l2_subdev_ops s5k5e3yx_subdev_ops = {
	.video = &s5k5e3yx_video_ops,
	.pad = &s5k5e3yx_pad_ops,
};

static const struct v4l2_subdev_internal_ops s5k5e3yx_internal_ops = {
	.init_state = s5k5e3yx_init_state,
};

static int s5k5e3yx_check_hwcfg(struct device *dev)
{
	struct fwnode_handle *ep;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	int ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!ep)
		return dev_err_probe(dev, -EINVAL, "missing endpoint node\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return dev_err_probe(dev, ret, "failed to parse endpoint\n");

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != S5K5E3YX_DATA_LANES) {
		dev_err(dev, "expected %u data lanes, got %u\n",
			S5K5E3YX_DATA_LANES,
			bus_cfg.bus.mipi_csi2.num_data_lanes);
		ret = -EINVAL;
		goto out_free;
	}

	if (!bus_cfg.nr_of_link_frequencies ||
	    bus_cfg.link_frequencies[0] != S5K5E3YX_LINK_FREQ) {
		dev_err(dev, "expected link-frequencies %llu Hz\n",
			S5K5E3YX_LINK_FREQ);
		ret = -EINVAL;
	}

out_free:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	return ret;
}

static int s5k5e3yx_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s5k5e3yx *sensor;
	int ret;

	ret = s5k5e3yx_check_hwcfg(dev);
	if (ret)
		return ret;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->cur_mode = &supported_modes[0];

	sensor->regmap = devm_regmap_init_i2c(client, &s5k5e3yx_regmap_config);
	if (IS_ERR(sensor->regmap))
		return dev_err_probe(dev, PTR_ERR(sensor->regmap),
				     "failed to init regmap\n");

	sensor->mclk = devm_clk_get(dev, "mclk");
	if (IS_ERR(sensor->mclk))
		return dev_err_probe(dev, PTR_ERR(sensor->mclk),
				     "failed to get mclk\n");

	ret = clk_set_rate(sensor->mclk, S5K5E3YX_MCLK_FREQ);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set mclk rate\n");

	sensor->vana = devm_regulator_get(dev, "vana");
	if (IS_ERR(sensor->vana))
		return dev_err_probe(dev, PTR_ERR(sensor->vana),
				     "failed to get vana\n");

	sensor->vdig = devm_regulator_get(dev, "vdig");
	if (IS_ERR(sensor->vdig))
		return dev_err_probe(dev, PTR_ERR(sensor->vdig),
				     "failed to get vdig\n");

	sensor->vio = devm_regulator_get(dev, "vio");
	if (IS_ERR(sensor->vio))
		return dev_err_probe(dev, PTR_ERR(sensor->vio),
				     "failed to get vio\n");

	sensor->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->reset_gpio),
				     "failed to get reset gpio\n");

	sensor->enable_gpios = devm_gpiod_get_array_optional(dev, "enable",
							     GPIOD_OUT_LOW);
	if (IS_ERR(sensor->enable_gpios))
		return dev_err_probe(dev, PTR_ERR(sensor->enable_gpios),
				     "failed to get enable gpios\n");

	v4l2_i2c_subdev_init(&sensor->sd, client, &s5k5e3yx_subdev_ops);
	sensor->sd.internal_ops = &s5k5e3yx_internal_ops;

	ret = s5k5e3yx_power_on(dev);
	if (ret)
		return ret;

	ret = s5k5e3yx_identify(sensor);
	if (ret)
		goto err_power_off;

	ret = s5k5e3yx_init_controls(sensor);
	if (ret)
		goto err_power_off;

	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto err_ctrl_free;

	sensor->sd.state_lock = sensor->ctrl_handler.lock;
	ret = v4l2_subdev_init_finalize(&sensor->sd);
	if (ret)
		goto err_entity_cleanup;

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);

	ret = v4l2_async_register_subdev_sensor(&sensor->sd);
	if (ret)
		goto err_pm_disable;

	pm_runtime_mark_last_busy(dev);
	pm_runtime_idle(dev);
	return 0;

err_pm_disable:
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&sensor->sd);
err_entity_cleanup:
	media_entity_cleanup(&sensor->sd.entity);
err_ctrl_free:
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);
err_power_off:
	s5k5e3yx_power_off(dev);
	return ret;
}

static void s5k5e3yx_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct s5k5e3yx *sensor = to_s5k5e3yx(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);

	pm_runtime_dont_use_autosuspend(&client->dev);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		s5k5e3yx_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(s5k5e3yx_pm_ops, s5k5e3yx_power_off,
				 s5k5e3yx_power_on, NULL);

static const struct of_device_id s5k5e3yx_of_match[] = {
	{ .compatible = "samsung,s5k5e3yx" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, s5k5e3yx_of_match);

static struct i2c_driver s5k5e3yx_i2c_driver = {
	.driver = {
		.name = "s5k5e3yx",
		.of_match_table = s5k5e3yx_of_match,
		.pm = pm_ptr(&s5k5e3yx_pm_ops),
	},
	.probe = s5k5e3yx_probe,
	.remove = s5k5e3yx_remove,
};
module_i2c_driver(s5k5e3yx_i2c_driver);

MODULE_DESCRIPTION("Samsung S5K5E3YX 5MP camera sensor driver");
MODULE_LICENSE("GPL");
