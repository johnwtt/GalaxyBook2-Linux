// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S2MM005 USB Type-C and Power Delivery controller
 *
 * The chip runs Type-C detection, the PD policy engine and the DisplayPort
 * alternate mode discovery in its own firmware. The host reads the resulting
 * state over I2C, mirrors it into the Type-C class, the USB role switch and
 * the orientation/mode switches, and selects the DP pin assignment. The
 * register interface follows Samsung's GPL s2mm005 driver.
 */

#include <linux/auxiliary_bus.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/string_choices.h>
#include <linux/unaligned.h>
#include <linux/usb/pd.h>
#include <linux/usb/role.h>
#include <linux/usb/typec.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>
#include <linux/workqueue.h>

#include <drm/bridge/aux-bridge.h>

#define S2MM005_REG_HW_VERSION		0x0000
#define S2MM005_REG_CMD			0x0010
#define S2MM005_REG_FUNC_STATE		0x0020
#define S2MM005_REG_STATUS		0x0030	/* 48 bytes up to 0x5f */
#define S2MM005_REG_TX_SINK_CAPS	0x0220
#define S2MM005_REG_TX_REQUEST		0x0240
#define S2MM005_REG_RX_SRC_CAPS		0x0260
#define S2MM005_REG_RX_MODES		0x0560
#define S2MM005_REG_RX_ATTENTION	0x05c0
#define S2MM005_REG_RX_DP_STATUS	0x0600

#define S2MM005_STATUS_LEN		48
#define S2MM005_MSG_LEN			32

/* Without an interrupt line the latched status is polled */
#define S2MM005_POLL_INTERVAL		msecs_to_jiffies(500)

/* Offsets of 32-bit words within the status block at 0x30 */
#define S2MM005_STATUS_MSG_IRQ		(0x40 - S2MM005_REG_STATUS)
#define S2MM005_STATUS_VDM_IRQ		(0x44 - S2MM005_REG_STATUS)

#define FUNC_PD_STATE			GENMASK(7, 0)
#define FUNC_CC1_STATE			GENMASK(10, 8)
#define FUNC_CC2_STATE			GENMASK(14, 12)
#define FUNC_IS_SOURCE			BIT(25)
#define FUNC_IS_DFP			BIT(26)
#define FUNC_RP_LEVEL			GENMASK(28, 27)
#define FUNC_RESET			BIT(31)

#define PD_STATE_DETACHED		0
#define PD_STATE_SRC_READY		6
#define PD_STATE_SNK_READY		21
#define PD_STATE_PRS_SRC_OFF		52

#define RP_LEVEL_DEFAULT		1
#define RP_LEVEL_1_5A			2
#define RP_LEVEL_3_0A			3

#define MSG_IRQ_DR_SWAP			BIT(9)
#define MSG_IRQ_PR_SWAP			BIT(10)
#define MSG_IRQ_SRC_CAPS		BIT(17)

#define VDM_IRQ_DISCOVER_MODES		BIT(3)
#define VDM_IRQ_EXIT_MODE		BIT(5)
#define VDM_IRQ_ATTENTION		BIT(6)
#define VDM_IRQ_DP_STATUS		BIT(16)

/* DisplayPort Capabilities VDO, as reported in Discover Modes */
#define DP_CAPS_PORT			GENMASK(1, 0)
#define DP_CAPS_UFP_D			1
#define DP_CAPS_DFP_D			2
#define DP_CAPS_RECEPTACLE		BIT(6)
#define DP_CAPS_DFP_D_PINS		GENMASK(15, 8)
#define DP_CAPS_UFP_D_PINS		GENMASK(23, 16)

/* DisplayPort Status VDO */
#define DP_STAT_CONNECTED		GENMASK(1, 0)
#define DP_STAT_MULTI_FUNCTION		BIT(4)
#define DP_STAT_EXIT_REQ		BIT(6)
#define DP_STAT_HPD			BIT(7)
#define DP_STAT_IRQ_HPD			BIT(8)

static const u8 s2mm005_cmd_irq_clear[] = { 0x01 };
static const u8 s2mm005_cmd_alt_mode_start[] = { 0x03, 0x31 };
static const u8 s2mm005_cmd_start_negotiation[] = { 0x03, 0x42 };
static const u8 s2mm005_cmd_clear_discover_mode[] = { 0x03, 0x32 };

/* Pin assignment preference, as used by Samsung's driver */
static const u8 s2mm005_dp_pins_multi_function[] = {
	DP_PIN_ASSIGN_D, DP_PIN_ASSIGN_B, DP_PIN_ASSIGN_F,
	DP_PIN_ASSIGN_C, DP_PIN_ASSIGN_E, DP_PIN_ASSIGN_A,
};

static const u8 s2mm005_dp_pins_display_only[] = {
	DP_PIN_ASSIGN_C, DP_PIN_ASSIGN_E, DP_PIN_ASSIGN_A,
	DP_PIN_ASSIGN_D, DP_PIN_ASSIGN_B, DP_PIN_ASSIGN_F,
};

struct s2mm005 {
	struct device *dev;
	struct i2c_client *client;
	/* Serializes chip access and the cached state below */
	struct mutex lock;

	struct typec_port *port;
	struct typec_partner *partner;
	struct usb_role_switch *role_sw;
	struct typec_switch *orientation_sw;
	struct typec_mux *mode_sw;
	struct auxiliary_device *hpd_bridge;
	struct regulator *vbus;
	struct power_supply *psy;
	struct delayed_work poll_work;

	struct typec_altmode dp_alt;
	bool vbus_on;

	u32 func_state;
	u32 contract_mv;
	u32 contract_ma;

	u8 dp_pins;		/* pin assignments offered by the partner */
	int dp_pin;		/* selected DP_PIN_ASSIGN_*, or -1 */
};

static int s2mm005_read(struct s2mm005 *s2mm, u16 reg, void *buf, size_t len)
{
	u8 addr[2] = { reg >> 8, reg & 0xff };
	struct i2c_msg msgs[] = {
		{ .addr = s2mm->client->addr, .len = sizeof(addr), .buf = addr },
		{
			.addr = s2mm->client->addr, .flags = I2C_M_RD,
			.len = len, .buf = buf,
		},
	};
	int ret, try;

	/* The chip may NAK the first transfers while in low power mode */
	for (try = 0; try < 3; try++) {
		ret = i2c_transfer(s2mm->client->adapter, msgs, ARRAY_SIZE(msgs));
		if (ret == ARRAY_SIZE(msgs))
			return 0;
	}

	return ret < 0 ? ret : -EIO;
}

static int s2mm005_read_u32(struct s2mm005 *s2mm, u16 reg, u32 *val)
{
	u8 buf[4];
	int ret;

	ret = s2mm005_read(s2mm, reg, buf, sizeof(buf));
	if (ret)
		return ret;

	*val = get_unaligned_le32(buf);

	return 0;
}

static int s2mm005_cmd(struct s2mm005 *s2mm, const u8 *cmd, size_t len)
{
	u8 buf[2 + 8] = { S2MM005_REG_CMD >> 8, S2MM005_REG_CMD & 0xff };
	u8 dummy;
	int i, ret;

	if (WARN_ON(len > sizeof(buf) - 2))
		return -EINVAL;

	/* Wake the chip up before commanding it */
	for (i = 0; i < 5; i++)
		s2mm005_read(s2mm, S2MM005_REG_HW_VERSION + 8, &dummy, 1);
	udelay(10);

	memcpy(buf + 2, cmd, len);
	ret = i2c_master_send(s2mm->client, buf, len + 2);
	if (ret < 0)
		return ret;

	return ret == len + 2 ? 0 : -EIO;
}

/*
 * TODO-ORIENTATION: decoding of the CC plug state fields is filled in from
 * the Galaxy Book2 Windows driver, see s2mm005_orientation().
 */
static enum typec_orientation s2mm005_orientation(u32 func_state)
{
	return TYPEC_ORIENTATION_NONE;
}

static void s2mm005_set_mux(struct s2mm005 *s2mm, unsigned long mode,
			    struct typec_displayport_data *dp_data)
{
	struct typec_mux_state state = {
		.alt = dp_data ? &s2mm->dp_alt : NULL,
		.mode = mode,
		.data = dp_data,
	};
	int ret;

	ret = typec_mux_set(s2mm->mode_sw, &state);
	if (ret)
		dev_err(s2mm->dev, "failed to set mode switch: %d\n", ret);
}

static void s2mm005_dp_off(struct s2mm005 *s2mm, unsigned long mode)
{
	bool was_on = s2mm->dp_pin >= 0;

	s2mm->dp_pin = -1;
	s2mm005_set_mux(s2mm, mode, NULL);

	if (was_on && s2mm->hpd_bridge)
		drm_aux_hpd_bridge_notify(&s2mm->hpd_bridge->dev,
					  connector_status_disconnected);
}

static int s2mm005_dp_pick_pin(struct s2mm005 *s2mm, bool multi_function)
{
	const u8 *pref = multi_function ? s2mm005_dp_pins_multi_function :
					  s2mm005_dp_pins_display_only;
	int i;

	for (i = 0; i < ARRAY_SIZE(s2mm005_dp_pins_display_only); i++)
		if (s2mm->dp_pins & BIT(pref[i]))
			return pref[i];

	return -ENODEV;
}

static void s2mm005_dp_status(struct s2mm005 *s2mm, u32 status)
{
	struct typec_displayport_data dp_data = {};
	u8 cmd[3] = { 0x03, 0x30 };
	int pin, ret;

	if (!FIELD_GET(DP_STAT_CONNECTED, status) || status & DP_STAT_EXIT_REQ) {
		s2mm005_dp_off(s2mm, TYPEC_STATE_USB);
		return;
	}

	if (s2mm->dp_pin < 0) {
		pin = s2mm005_dp_pick_pin(s2mm, status & DP_STAT_MULTI_FUNCTION);
		if (pin < 0) {
			dev_warn(s2mm->dev, "no usable DP pin assignment in %#x\n",
				 s2mm->dp_pins);
			return;
		}

		/* The firmware sends DP Configure with this pin assignment */
		cmd[2] = BIT(pin);
		ret = s2mm005_cmd(s2mm, cmd, sizeof(cmd));
		if (ret) {
			dev_err(s2mm->dev, "failed to select DP pin: %d\n", ret);
			return;
		}

		s2mm->dp_pin = pin;
	}

	dp_data.status = DP_STATUS_ENABLED;
	if (status & DP_STAT_HPD)
		dp_data.status |= DP_STATUS_HPD_STATE;
	if (status & DP_STAT_IRQ_HPD)
		dp_data.status |= DP_STATUS_IRQ_HPD;
	dp_data.conf = DP_CONF_SET_PIN_ASSIGN(BIT(s2mm->dp_pin));

	s2mm005_set_mux(s2mm, TYPEC_DP_STATE_A + s2mm->dp_pin, &dp_data);

	if (s2mm->hpd_bridge)
		drm_aux_hpd_bridge_notify(&s2mm->hpd_bridge->dev,
					  status & DP_STAT_HPD ?
					  connector_status_connected :
					  connector_status_disconnected);
}

static void s2mm005_dp_modes(struct s2mm005 *s2mm)
{
	u8 msg[S2MM005_MSG_LEN];
	bool receptacle;
	u32 caps;
	int ret;

	ret = s2mm005_read(s2mm, S2MM005_REG_RX_MODES, msg, sizeof(msg));
	if (ret)
		return;

	/* word0 PD header, word1 VDM header, word2 DisplayPort Capabilities */
	caps = get_unaligned_le32(msg + 8);
	receptacle = caps & DP_CAPS_RECEPTACLE;

	switch (FIELD_GET(DP_CAPS_PORT, caps)) {
	case DP_CAPS_UFP_D:
		s2mm->dp_pins = receptacle ? FIELD_GET(DP_CAPS_UFP_D_PINS, caps) :
					     FIELD_GET(DP_CAPS_DFP_D_PINS, caps);
		break;
	case DP_CAPS_DFP_D:
		s2mm->dp_pins = receptacle ? FIELD_GET(DP_CAPS_DFP_D_PINS, caps) :
					     FIELD_GET(DP_CAPS_UFP_D_PINS, caps);
		break;
	default:
		s2mm->dp_pins = receptacle ? FIELD_GET(DP_CAPS_UFP_D_PINS, caps) :
					     FIELD_GET(DP_CAPS_DFP_D_PINS, caps);
		break;
	}

	s2mm005_cmd(s2mm, s2mm005_cmd_clear_discover_mode,
		    sizeof(s2mm005_cmd_clear_discover_mode));
}

static void s2mm005_handle_vdm(struct s2mm005 *s2mm, u32 vdm_irq)
{
	u8 msg[S2MM005_MSG_LEN];

	if (!s2mm->mode_sw)
		return;

	if (vdm_irq & VDM_IRQ_DISCOVER_MODES)
		s2mm005_dp_modes(s2mm);

	if (vdm_irq & VDM_IRQ_DP_STATUS &&
	    !s2mm005_read(s2mm, S2MM005_REG_RX_DP_STATUS, msg, sizeof(msg)))
		s2mm005_dp_status(s2mm, get_unaligned_le32(msg + 8));

	if (vdm_irq & VDM_IRQ_ATTENTION &&
	    !s2mm005_read(s2mm, S2MM005_REG_RX_ATTENTION, msg, sizeof(msg)))
		s2mm005_dp_status(s2mm, get_unaligned_le32(msg + 8));

	if (vdm_irq & VDM_IRQ_EXIT_MODE)
		s2mm005_dp_off(s2mm, TYPEC_STATE_USB);
}

/* Record the explicit contract: the selected source PDO and requested current */
static void s2mm005_read_contract(struct s2mm005 *s2mm)
{
	u8 caps[S2MM005_MSG_LEN], req[S2MM005_MSG_LEN];
	unsigned int pos, num;
	u32 rdo, pdo;

	if (s2mm005_read(s2mm, S2MM005_REG_RX_SRC_CAPS, caps, sizeof(caps)) ||
	    s2mm005_read(s2mm, S2MM005_REG_TX_REQUEST, req, sizeof(req)))
		return;

	num = pd_header_cnt(get_unaligned_le16(caps));
	rdo = get_unaligned_le32(req + 4);
	pos = rdo_index(rdo);
	if (!pos || pos > num || pos > PDO_MAX_OBJECTS)
		return;

	pdo = get_unaligned_le32(caps + 4 * pos);
	if (pdo_type(pdo) != PDO_TYPE_FIXED)
		return;

	s2mm->contract_mv = pdo_fixed_voltage(pdo);
	s2mm->contract_ma = rdo_op_current(rdo);
}

/*
 * The host switches VBUS through an external load switch, and tells the
 * firmware which power path is in use: 03 91 <provider> <consumer> 00 <mask>.
 */
static void s2mm005_set_power_path(struct s2mm005 *s2mm, bool provider)
{
	u8 cmd[] = { 0x03, 0x91, provider, 0x00, 0x00, provider };

	if (s2mm005_cmd(s2mm, cmd, sizeof(cmd)))
		dev_warn(s2mm->dev, "failed to set power path\n");
}

static void s2mm005_set_vbus(struct s2mm005 *s2mm, bool on)
{
	int ret;

	if (!s2mm->vbus || on == s2mm->vbus_on)
		return;

	if (on)
		s2mm005_set_power_path(s2mm, true);

	ret = on ? regulator_enable(s2mm->vbus) : regulator_disable(s2mm->vbus);
	if (ret) {
		dev_err(s2mm->dev, "failed to switch VBUS %s: %d\n",
			str_on_off(on), ret);
		return;
	}

	if (!on)
		s2mm005_set_power_path(s2mm, false);

	s2mm->vbus_on = on;
	dev_dbg(s2mm->dev, "VBUS %s\n", str_on_off(on));
}

static void s2mm005_attach(struct s2mm005 *s2mm, u32 func)
{
	struct typec_partner_desc desc = {};
	bool source = func & FUNC_IS_SOURCE;
	bool dfp = func & FUNC_IS_DFP;
	u32 pd_state = FIELD_GET(FUNC_PD_STATE, func);
	enum typec_pwr_opmode opmode;

	if (!s2mm->partner) {
		s2mm->partner = typec_register_partner(s2mm->port, &desc);
		if (IS_ERR(s2mm->partner)) {
			dev_err(s2mm->dev, "failed to register partner: %pe\n",
				s2mm->partner);
			s2mm->partner = NULL;
		}
		typec_set_orientation(s2mm->port, s2mm005_orientation(func));
		typec_switch_set(s2mm->orientation_sw, s2mm005_orientation(func));
		if (s2mm->mode_sw)
			s2mm005_set_mux(s2mm, TYPEC_STATE_USB, NULL);
	}

	typec_set_pwr_role(s2mm->port, source ? TYPEC_SOURCE : TYPEC_SINK);
	typec_set_data_role(s2mm->port, dfp ? TYPEC_HOST : TYPEC_DEVICE);
	usb_role_switch_set_role(s2mm->role_sw, dfp ? USB_ROLE_HOST : USB_ROLE_DEVICE);
	s2mm005_set_vbus(s2mm, source && pd_state != PD_STATE_PRS_SRC_OFF);

	if (pd_state == PD_STATE_SRC_READY || pd_state == PD_STATE_SNK_READY) {
		opmode = TYPEC_PWR_MODE_PD;
	} else {
		switch (FIELD_GET(FUNC_RP_LEVEL, func)) {
		case RP_LEVEL_3_0A:
			opmode = TYPEC_PWR_MODE_3_0A;
			break;
		case RP_LEVEL_1_5A:
			opmode = TYPEC_PWR_MODE_1_5A;
			break;
		default:
			opmode = TYPEC_PWR_MODE_USB;
			break;
		}
	}
	typec_set_pwr_opmode(s2mm->port, opmode);
}

static void s2mm005_detach(struct s2mm005 *s2mm)
{
	if (s2mm->mode_sw)
		s2mm005_dp_off(s2mm, TYPEC_STATE_SAFE);
	s2mm->dp_pins = 0;

	s2mm005_set_vbus(s2mm, false);
	usb_role_switch_set_role(s2mm->role_sw, USB_ROLE_NONE);
	typec_switch_set(s2mm->orientation_sw, TYPEC_ORIENTATION_NONE);
	typec_set_orientation(s2mm->port, TYPEC_ORIENTATION_NONE);
	typec_set_pwr_opmode(s2mm->port, TYPEC_PWR_MODE_USB);
	typec_set_pwr_role(s2mm->port, TYPEC_SINK);
	typec_set_data_role(s2mm->port, TYPEC_DEVICE);

	typec_unregister_partner(s2mm->partner);
	s2mm->partner = NULL;
	s2mm->contract_mv = 0;
	s2mm->contract_ma = 0;
}

static void s2mm005_start_alt_mode(struct s2mm005 *s2mm)
{
	if (!s2mm->mode_sw)
		return;

	/* Let the firmware run DP discovery as DFP, then negotiate power */
	if (s2mm005_cmd(s2mm, s2mm005_cmd_alt_mode_start,
			sizeof(s2mm005_cmd_alt_mode_start)) ||
	    s2mm005_cmd(s2mm, s2mm005_cmd_start_negotiation,
			sizeof(s2mm005_cmd_start_negotiation)))
		dev_warn(s2mm->dev, "failed to start alternate mode\n");
}

static void s2mm005_update(struct s2mm005 *s2mm)
{
	u8 status[S2MM005_STATUS_LEN];
	u32 func, msg_irq, vdm_irq;
	int ret;

	ret = s2mm005_read_u32(s2mm, S2MM005_REG_FUNC_STATE, &func);
	if (ret) {
		dev_err(s2mm->dev, "failed to read state: %d\n", ret);
		return;
	}

	ret = s2mm005_read(s2mm, S2MM005_REG_STATUS, status, sizeof(status));
	s2mm005_cmd(s2mm, s2mm005_cmd_irq_clear, sizeof(s2mm005_cmd_irq_clear));
	if (ret) {
		dev_err(s2mm->dev, "failed to read status: %d\n", ret);
		return;
	}

	msg_irq = get_unaligned_le32(status + S2MM005_STATUS_MSG_IRQ);
	vdm_irq = get_unaligned_le32(status + S2MM005_STATUS_VDM_IRQ);
	/* Polling would repeat an unchanged state every interval */
	if (func != s2mm->func_state || msg_irq || vdm_irq)
		dev_dbg(s2mm->dev, "state %#010x msg %#010x vdm %#010x\n",
			func, msg_irq, vdm_irq);

	/* The chip rebooted and forgot that it may enter alternate modes */
	if (func & FUNC_RESET)
		s2mm005_start_alt_mode(s2mm);

	if (FIELD_GET(FUNC_PD_STATE, func) == PD_STATE_DETACHED) {
		if (s2mm->partner)
			s2mm005_detach(s2mm);
	} else {
		if (msg_irq & MSG_IRQ_SRC_CAPS)
			s2mm005_read_contract(s2mm);
		s2mm005_attach(s2mm, func);
		s2mm005_handle_vdm(s2mm, vdm_irq);
	}

	if (func != s2mm->func_state || msg_irq & (MSG_IRQ_SRC_CAPS |
						   MSG_IRQ_DR_SWAP |
						   MSG_IRQ_PR_SWAP))
		power_supply_changed(s2mm->psy);
	s2mm->func_state = func;
}

static irqreturn_t s2mm005_irq(int irq, void *data)
{
	struct s2mm005 *s2mm = data;

	mutex_lock(&s2mm->lock);
	s2mm005_update(s2mm);
	mutex_unlock(&s2mm->lock);

	return IRQ_HANDLED;
}

static void s2mm005_poll(struct work_struct *work)
{
	struct s2mm005 *s2mm = container_of(work, struct s2mm005, poll_work.work);

	s2mm005_irq(0, s2mm);
	schedule_delayed_work(&s2mm->poll_work, S2MM005_POLL_INTERVAL);
}

static void s2mm005_stop_polling(void *data)
{
	struct s2mm005 *s2mm = data;

	cancel_delayed_work_sync(&s2mm->poll_work);
}

static enum power_supply_property s2mm005_psy_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static int s2mm005_psy_get_property(struct power_supply *psy,
				    enum power_supply_property psp,
				    union power_supply_propval *val)
{
	struct s2mm005 *s2mm = power_supply_get_drvdata(psy);
	u32 func;
	bool sink;

	mutex_lock(&s2mm->lock);
	func = s2mm->func_state;
	sink = FIELD_GET(FUNC_PD_STATE, func) != PD_STATE_DETACHED &&
	       !(func & FUNC_IS_SOURCE);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = sink;
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		if (sink && s2mm->contract_ma)
			val->intval = POWER_SUPPLY_USB_TYPE_PD;
		else if (sink)
			val->intval = POWER_SUPPLY_USB_TYPE_C;
		else
			val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = sink ? (s2mm->contract_mv ?: 5000) * 1000 : 0;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		if (!sink)
			val->intval = 0;
		else if (s2mm->contract_ma)
			val->intval = s2mm->contract_ma * 1000;
		else if (FIELD_GET(FUNC_RP_LEVEL, func) == RP_LEVEL_3_0A)
			val->intval = 3000000;
		else if (FIELD_GET(FUNC_RP_LEVEL, func) == RP_LEVEL_1_5A)
			val->intval = 1500000;
		else
			val->intval = 500000;
		break;
	default:
		mutex_unlock(&s2mm->lock);
		return -EINVAL;
	}
	mutex_unlock(&s2mm->lock);

	return 0;
}

static void s2mm005_put_role_sw(void *data)
{
	usb_role_switch_put(data);
}

static void s2mm005_put_orientation_sw(void *data)
{
	typec_switch_put(data);
}

static void s2mm005_put_mode_sw(void *data)
{
	typec_mux_put(data);
}

static void s2mm005_unregister_port(void *data)
{
	struct s2mm005 *s2mm = data;

	typec_unregister_partner(s2mm->partner);
	typec_unregister_port(s2mm->port);
	s2mm005_set_vbus(s2mm, false);
}

static int s2mm005_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct power_supply_desc *psy_desc;
	struct typec_capability cap = {};
	struct device *dev = &client->dev;
	struct fwnode_handle *connector;
	struct s2mm005 *s2mm;
	u8 version[16];
	int ret;

	s2mm = devm_kzalloc(dev, sizeof(*s2mm), GFP_KERNEL);
	if (!s2mm)
		return -ENOMEM;

	s2mm->dev = dev;
	s2mm->client = client;
	s2mm->dp_pin = -1;
	s2mm->dp_alt.svid = USB_TYPEC_DP_SID;
	s2mm->dp_alt.mode = USB_TYPEC_DP_MODE;
	s2mm->dp_alt.active = 1;
	ret = devm_mutex_init(dev, &s2mm->lock);
	if (ret)
		return ret;

	ret = s2mm005_read(s2mm, S2MM005_REG_HW_VERSION, version, sizeof(version));
	if (ret)
		return dev_err_probe(dev, ret, "failed to read version\n");
	dev_info(dev, "hw %*phN sw %*phN\n", 8, version, 8, version + 8);

	connector = device_get_named_child_node(dev, "connector");
	if (!connector)
		return dev_err_probe(dev, -ENODEV, "missing connector node\n");

	ret = typec_get_fw_cap(&cap, connector);
	if (ret)
		goto err_put_connector;

	s2mm->role_sw = fwnode_usb_role_switch_get(connector);
	if (IS_ERR(s2mm->role_sw)) {
		ret = dev_err_probe(dev, PTR_ERR(s2mm->role_sw),
				    "failed to get role switch\n");
		goto err_put_connector;
	}
	ret = devm_add_action_or_reset(dev, s2mm005_put_role_sw, s2mm->role_sw);
	if (ret)
		goto err_put_connector;

	s2mm->orientation_sw = fwnode_typec_switch_get(connector);
	if (IS_ERR(s2mm->orientation_sw)) {
		ret = dev_err_probe(dev, PTR_ERR(s2mm->orientation_sw),
				    "failed to get orientation switch\n");
		goto err_put_connector;
	}
	ret = devm_add_action_or_reset(dev, s2mm005_put_orientation_sw,
				       s2mm->orientation_sw);
	if (ret)
		goto err_put_connector;

	/* Only ports wired to a DisplayPort capable PHY have a mode switch */
	s2mm->mode_sw = fwnode_typec_mux_get(connector);
	if (IS_ERR(s2mm->mode_sw)) {
		ret = dev_err_probe(dev, PTR_ERR(s2mm->mode_sw),
				    "failed to get mode switch\n");
		goto err_put_connector;
	}
	ret = devm_add_action_or_reset(dev, s2mm005_put_mode_sw, s2mm->mode_sw);
	if (ret)
		goto err_put_connector;

	if (s2mm->mode_sw) {
		s2mm->hpd_bridge = devm_drm_dp_hpd_bridge_alloc(dev,
							to_of_node(connector));
		if (IS_ERR(s2mm->hpd_bridge)) {
			ret = PTR_ERR(s2mm->hpd_bridge);
			goto err_put_connector;
		}
	}

	s2mm->vbus = devm_of_regulator_get_optional(dev, to_of_node(connector),
						    "vbus");
	if (IS_ERR(s2mm->vbus)) {
		ret = PTR_ERR(s2mm->vbus);
		if (ret != -ENODEV)
			goto err_put_connector;
		s2mm->vbus = NULL;
	}

	cap.fwnode = connector;
	cap.driver_data = s2mm;
	s2mm->port = typec_register_port(dev, &cap);
	fwnode_handle_put(connector);
	if (IS_ERR(s2mm->port))
		return dev_err_probe(dev, PTR_ERR(s2mm->port),
				     "failed to register port\n");

	ret = devm_add_action_or_reset(dev, s2mm005_unregister_port, s2mm);
	if (ret)
		return ret;

	psy_desc = devm_kzalloc(dev, sizeof(*psy_desc), GFP_KERNEL);
	if (!psy_desc)
		return -ENOMEM;

	psy_desc->name = devm_kasprintf(dev, GFP_KERNEL, "s2mm005-%s",
					dev_name(dev));
	if (!psy_desc->name)
		return -ENOMEM;
	psy_desc->type = POWER_SUPPLY_TYPE_USB;
	psy_desc->usb_types = BIT(POWER_SUPPLY_USB_TYPE_C) |
			      BIT(POWER_SUPPLY_USB_TYPE_PD) |
			      BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN);
	psy_desc->properties = s2mm005_psy_props;
	psy_desc->num_properties = ARRAY_SIZE(s2mm005_psy_props);
	psy_desc->get_property = s2mm005_psy_get_property;
	psy_cfg.drv_data = s2mm;
	psy_cfg.fwnode = dev_fwnode(dev);

	s2mm->psy = devm_power_supply_register(dev, psy_desc, &psy_cfg);
	if (IS_ERR(s2mm->psy))
		return dev_err_probe(dev, PTR_ERR(s2mm->psy),
				     "failed to register power supply\n");

	if (s2mm->hpd_bridge) {
		ret = devm_drm_dp_hpd_bridge_add(dev, s2mm->hpd_bridge);
		if (ret)
			return ret;
	}

	mutex_lock(&s2mm->lock);
	s2mm005_start_alt_mode(s2mm);
	/* Pick up a partner that was attached before we probed */
	s2mm005_update(s2mm);
	mutex_unlock(&s2mm->lock);

	if (client->irq <= 0) {
		INIT_DELAYED_WORK(&s2mm->poll_work, s2mm005_poll);
		ret = devm_add_action_or_reset(dev, s2mm005_stop_polling, s2mm);
		if (ret)
			return ret;
		schedule_delayed_work(&s2mm->poll_work, S2MM005_POLL_INTERVAL);
		return 0;
	}

	ret = devm_request_threaded_irq(dev, client->irq, NULL, s2mm005_irq,
					IRQF_ONESHOT, dev_name(dev), s2mm);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request irq\n");

	device_init_wakeup(dev, true);

	return 0;

err_put_connector:
	fwnode_handle_put(connector);
	return ret;
}

static const struct of_device_id s2mm005_of_match[] = {
	{ .compatible = "samsung,s2mm005" },
	{ }
};
MODULE_DEVICE_TABLE(of, s2mm005_of_match);

static struct i2c_driver s2mm005_driver = {
	.driver = {
		.name = "s2mm005",
		.of_match_table = s2mm005_of_match,
	},
	.probe = s2mm005_probe,
};
module_i2c_driver(s2mm005_driver);

MODULE_DESCRIPTION("Samsung S2MM005 USB Type-C and PD controller driver");
MODULE_LICENSE("GPL");
