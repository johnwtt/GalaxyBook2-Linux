// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Galaxy Book2 battery charger
 *
 * The Galaxy Book2 has no embedded controller. Under Windows a driver
 * (EmuEC) runs the battery charge policy and programs the Renesas ISL9238
 * buck-boost charger directly. This driver replaces it: it reads the smart
 * battery through its power supply and applies the same policy, with the
 * same thresholds, currents and voltages, once per second.
 *
 * Deliberate differences from the Windows driver, all towards safety:
 *  - the ISL9238 SMBus watchdog stays enabled and is refreshed every 10 s,
 *    so charging stops if this driver ever stops running (Windows disables
 *    it). Charging therefore pauses ~88 s into a system suspend;
 *  - a failed temperature read never clears a temperature fault;
 *  - the per cell over-voltage JEITA variants are not implemented, Linux
 *    can't read cell voltages (Windows' own copy of them is stale);
 *  - learn mode, the charge limit and an odd write of the Control1 value to
 *    Control2 at 3 % charge are not carried over.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/property.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#define ISL9238_CHARGE_CURRENT		0x14
#define ISL9238_MAX_SYS_VOLTAGE		0x15
#define ISL9238_CONTROL0		0x39
#define ISL9238_ADAPTER_CURRENT2	0x3b
#define ISL9238_CONTROL1		0x3c
#define ISL9238_CONTROL2		0x3d
#define ISL9238_MIN_SYS_VOLTAGE		0x3e
#define ISL9238_ADAPTER_CURRENT1	0x3f
#define ISL9238_AC_PROCHOT		0x47
#define ISL9238_DC_PROCHOT		0x48
#define ISL9238_OTG_VOLTAGE		0x49
#define ISL9238_OTG_CURRENT		0x4a
#define ISL9238_INPUT_VOLTAGE		0x4b
#define ISL9238_CONTROL3		0x4c
#define ISL9238_INFO2			0x4d
#define ISL9238_MANUFACTURER_ID		0xfe

#define ISL9238_MANUFACTURER_INTERSIL	0x0049
#define ISL9238_CONTROL1_DEFAULT	0x0008	/* PSYS on, keeps 0x15/0x3e on plug-in */
#define ISL9238_CONTROL1_OTG		BIT(11)
#define ISL9238_INFO2_ACOK		BIT(14)
#define ISL9238_CURRENT_MASK		GENMASK(12, 2)

/* Charge parameters of all supported Samsung packs, identical in Windows */
#define GB2_VOLTAGE_MV			8700
#define GB2_PRECHARGE_MA		256
#define GB2_PRECHARGE_DONE_MV		6200
#define GB2_OVERVOLTAGE_MV		9000
#define GB2_DERATE_MV_PER_PCT		8
#define GB2_MAX_CHARGE_MA		3000
#define GB2_MIN_SYS_MV			6144

#define GB2_SWELL_MV			8300
#define GB2_SWELL_HOT_MA		2203
#define GB2_SWELL_COLD_MA		1468
#define GB2_SWELL_TAPER_MV		8200

#define GB2_RECHARGE_PCT		96

#define GB2_INPUT_MAX_MA		2000
#define GB2_INPUT_MAX_MW		25000

/* Temperatures in 0.1 °C */
#define GB2_TEMP_MIN			0
#define GB2_TEMP_MAX			500
#define GB2_TEMP_RECOVER_MIN		50
#define GB2_TEMP_RECOVER_MAX		450
#define GB2_TEMP_COLD			50
#define GB2_TEMP_COOL			150
#define GB2_TEMP_COOL_EXIT		200
#define GB2_TEMP_COLD_EXIT		100
#define GB2_TEMP_HOT			410
#define GB2_TEMP_HOT_EXIT		390
#define GB2_TEMP_SWELL_RESUME_MIN	100
#define GB2_TEMP_SWELL_RESUME_MAX	389

/* Timers, in ticks of one second */
#define GB2_TICK			HZ
#define GB2_PRECHARGE_TICKS		180
#define GB2_PRECHARGE_EXT_TICKS		7200
#define GB2_MAIN_TICKS			64800
#define GB2_REFRESH_TICKS		10

static const char * const gb2_battery_models[] = {
	"4402D51", "4404D61", "4352D40", "4352D52",
};

/* Register defaults written when an adapter is plugged in */
static const struct {
	u8 reg;
	u16 val;
} gb2_init_regs[] = {
	/* Windows also sets bit 7 here, which disables the watchdog */
	{ ISL9238_CONTROL0,		0x0018 },
	{ ISL9238_CONTROL1,		ISL9238_CONTROL1_DEFAULT },
	{ ISL9238_CONTROL2,		0x2b80 },
	{ ISL9238_CONTROL3,		0x0800 },	/* 87.5 s watchdog */
	{ ISL9238_AC_PROCHOT,		0x09c4 },
	{ ISL9238_DC_PROCHOT,		0x1800 },
	{ ISL9238_OTG_VOLTAGE,		0x0000 },
	{ ISL9238_OTG_CURRENT,		0x0000 },
	{ ISL9238_INPUT_VOLTAGE,	0x0d00 },
};

enum gb2_state {
	GB2_IDLE,
	GB2_PRECHARGE,
	GB2_MAIN,
	GB2_FULL,
	GB2_TEMP_FAULT,
	GB2_SWELL_STOP,
	GB2_DONE,		/* stopped until AC or battery removal */
};

enum gb2_swell {
	GB2_SWELL_NONE,
	GB2_SWELL_HOT,		/* 2203 mA, 8300 mV */
	GB2_SWELL_COLD,		/* 1468 mA, 8300 mV */
	GB2_SWELL_COOL,		/* 1468 mA, normal voltage */
};

struct gb2_battery {
	int voltage_mv;
	int current_ma;		/* magnitude */
	int temp;		/* 0.1 °C */
	int capacity;		/* % */
	int design_mah;
	int full_mah;
	bool full;
};

struct gb2_charger {
	struct device *dev;
	struct i2c_client *client;
	struct power_supply *psy;
	struct power_supply *battery;
	struct fwnode_handle *inputs[2];
	unsigned int num_inputs;
	struct delayed_work work;
	/* Protects the state below */
	struct mutex lock;

	bool online;
	bool initialised;
	enum gb2_state state;
	enum gb2_swell swell;
	int health;
	int last_temp;
	unsigned int timer;
	bool timer_extended;
	bool overvoltage_seen;
	unsigned int refresh;

	/* Values currently programmed for normal charging */
	int charge_ma;
	int charge_mv;
	int input_ma;
};

static int gb2_read(struct gb2_charger *chg, u8 reg)
{
	return i2c_smbus_read_word_data(chg->client, reg);
}

static int gb2_write(struct gb2_charger *chg, u8 reg, u16 val)
{
	int ret;

	ret = i2c_smbus_write_word_data(chg->client, reg, val);
	if (ret)
		dev_err(chg->dev, "failed to write %#x to %#04x: %d\n", val, reg, ret);

	return ret;
}

static void gb2_program(struct gb2_charger *chg, int ma, int mv)
{
	gb2_write(chg, ISL9238_CHARGE_CURRENT, ma);
	gb2_write(chg, ISL9238_MAX_SYS_VOLTAGE, mv);
}

static void gb2_stop(struct gb2_charger *chg)
{
	gb2_write(chg, ISL9238_CONTROL1, ISL9238_CONTROL1_DEFAULT);
	gb2_write(chg, ISL9238_CHARGE_CURRENT, 0);
	chg->charge_ma = 0;
	chg->swell = GB2_SWELL_NONE;
}

/* Current and voltage for the active JEITA band */
static void gb2_swell_values(struct gb2_charger *chg, int *ma, int *mv)
{
	switch (chg->swell) {
	case GB2_SWELL_HOT:
		*ma = GB2_SWELL_HOT_MA;
		*mv = GB2_SWELL_MV;
		break;
	case GB2_SWELL_COLD:
		*ma = GB2_SWELL_COLD_MA;
		*mv = GB2_SWELL_MV;
		break;
	case GB2_SWELL_COOL:
		*ma = GB2_SWELL_COLD_MA;
		*mv = chg->charge_mv;
		break;
	default:
		*ma = chg->charge_ma;
		*mv = chg->charge_mv;
		break;
	}
}

static void gb2_apply(struct gb2_charger *chg)
{
	int ma, mv;

	gb2_swell_values(chg, &ma, &mv);
	gb2_program(chg, ma, mv);
}

static void gb2_start_precharge(struct gb2_charger *chg)
{
	gb2_write(chg, ISL9238_CONTROL1, ISL9238_CONTROL1_DEFAULT);
	chg->swell = GB2_SWELL_NONE;
	chg->charge_ma = GB2_PRECHARGE_MA;
	chg->charge_mv = GB2_VOLTAGE_MV;
	gb2_program(chg, chg->charge_ma, chg->charge_mv);
	gb2_write(chg, ISL9238_MIN_SYS_VOLTAGE, GB2_MIN_SYS_MV);

	chg->state = GB2_PRECHARGE;
	chg->timer = GB2_PRECHARGE_TICKS;
	chg->timer_extended = false;
}

/* Derate by pack health, i.e. full charge capacity relative to design */
static void gb2_start_main(struct gb2_charger *chg, const struct gb2_battery *bat)
{
	int dc = bat->design_mah, fcc = bat->full_mah;
	int h, ma, mv;

	h = dc >= 100 ? fcc / (dc / 100) : 0;
	if (h > 87) {
		mv = GB2_VOLTAGE_MV;
		ma = 18 * dc / 25;
	} else if (h > 75) {
		mv = GB2_VOLTAGE_MV - (100 - h) * GB2_DERATE_MV_PER_PCT;
		ma = 18 * fcc / 25;
	} else if (h > 10) {
		mv = GB2_VOLTAGE_MV - 200;
		ma = 18 * fcc / 25;
	} else {
		mv = GB2_VOLTAGE_MV - 200;
		ma = 18 * (dc / 10) / 25;
	}

	chg->health = h;
	chg->charge_ma = min(ma, GB2_MAX_CHARGE_MA);
	chg->charge_mv = mv;
	chg->swell = GB2_SWELL_NONE;

	gb2_write(chg, ISL9238_CONTROL1, ISL9238_CONTROL1_DEFAULT);
	gb2_program(chg, chg->charge_ma, chg->charge_mv);
	gb2_write(chg, ISL9238_MIN_SYS_VOLTAGE, GB2_MIN_SYS_MV);

	chg->state = GB2_MAIN;
	chg->timer = GB2_MAIN_TICKS;
	chg->overvoltage_seen = false;
}

static void gb2_error(struct gb2_charger *chg, const char *reason)
{
	dev_warn(chg->dev, "charging stopped: %s\n", reason);
	gb2_stop(chg);
	chg->state = GB2_DONE;
}

static bool gb2_temp_ok(int temp)
{
	return temp >= GB2_TEMP_MIN && temp <= GB2_TEMP_MAX;
}

static bool gb2_temp_recovered(int temp)
{
	return temp >= GB2_TEMP_RECOVER_MIN && temp <= GB2_TEMP_RECOVER_MAX;
}

static void gb2_temp_fault(struct gb2_charger *chg)
{
	gb2_stop(chg);
	chg->state = GB2_TEMP_FAULT;
}

/* Stops charging on the pack's FULLY_CHARGED bit; true when stopped */
static bool gb2_check_full(struct gb2_charger *chg, const struct gb2_battery *bat)
{
	if (!bat->full)
		return false;

	gb2_stop(chg);
	chg->state = GB2_FULL;

	return true;
}

/* Returns 1 if supported, 0 if not, or a negative error if unknown yet */
static int gb2_battery_supported(struct gb2_charger *chg)
{
	union power_supply_propval val;
	int i, ret;

	ret = power_supply_get_property(chg->battery, POWER_SUPPLY_PROP_MODEL_NAME, &val);
	if (ret)
		return ret;

	/* Packs that report no name get the same parameters in Windows */
	if (!val.strval[0])
		return 1;

	for (i = 0; i < ARRAY_SIZE(gb2_battery_models); i++)
		if (!strncmp(val.strval, gb2_battery_models[i],
			     strlen(gb2_battery_models[i])))
			return 1;

	return 0;
}

static int gb2_chemistry_supported(struct gb2_charger *chg)
{
	union power_supply_propval val;
	int ret;

	ret = power_supply_get_property(chg->battery, POWER_SUPPLY_PROP_TECHNOLOGY, &val);
	if (ret)
		return ret;

	return val.intval == POWER_SUPPLY_TECHNOLOGY_LION ||
	       val.intval == POWER_SUPPLY_TECHNOLOGY_LIPO;
}

static void gb2_precharge_step(struct gb2_charger *chg, const struct gb2_battery *bat)
{
	int ret;

	/* A failed read only postpones the decision to the next tick */
	ret = gb2_battery_supported(chg);
	if (ret <= 0) {
		if (!ret)
			gb2_error(chg, "unsupported battery");
		return;
	}

	ret = gb2_chemistry_supported(chg);
	if (ret <= 0) {
		if (!ret)
			gb2_error(chg, "unsupported battery chemistry");
		return;
	}

	if (gb2_check_full(chg, bat))
		return;

	if (!gb2_temp_ok(bat->temp)) {
		gb2_temp_fault(chg);
		return;
	}

	if (bat->voltage_mv >= GB2_PRECHARGE_DONE_MV) {
		gb2_start_main(chg, bat);
		return;
	}

	/* Allow a deeply discharged pack about two hours to recover */
	if (!chg->timer_extended) {
		chg->timer_extended = true;
		chg->timer = GB2_PRECHARGE_EXT_TICKS;
	}
}

/* JEITA bands while in main charge, with Windows' hysteresis */
static void gb2_update_swell(struct gb2_charger *chg, int temp)
{
	enum gb2_swell swell = chg->swell;

	switch (swell) {
	case GB2_SWELL_HOT:
		if (temp <= GB2_TEMP_HOT_EXIT)
			swell = GB2_SWELL_NONE;
		break;
	case GB2_SWELL_COLD:
		if (temp > GB2_TEMP_COOL)
			swell = GB2_SWELL_NONE;
		else if (temp >= GB2_TEMP_COLD_EXIT)
			swell = GB2_SWELL_COOL;
		break;
	case GB2_SWELL_COOL:
		if (temp >= GB2_TEMP_COOL_EXIT)
			swell = GB2_SWELL_NONE;
		else if (temp <= GB2_TEMP_COLD)
			swell = GB2_SWELL_COLD;
		break;
	default:
		if (temp >= GB2_TEMP_HOT)
			swell = GB2_SWELL_HOT;
		else if (temp <= GB2_TEMP_COLD)
			swell = GB2_SWELL_COLD;
		else if (temp <= GB2_TEMP_COOL)
			swell = GB2_SWELL_COOL;
		break;
	}

	if (swell != chg->swell) {
		chg->swell = swell;
		gb2_apply(chg);
	}
}

static void gb2_main_step(struct gb2_charger *chg, const struct gb2_battery *bat)
{
	if (gb2_check_full(chg, bat))
		return;

	if (!gb2_temp_ok(bat->temp)) {
		gb2_temp_fault(chg);
		return;
	}

	/* In the hot and cold bands stop once the current has tapered off */
	if ((chg->swell == GB2_SWELL_HOT || chg->swell == GB2_SWELL_COLD) &&
	    bat->voltage_mv > GB2_SWELL_TAPER_MV &&
	    bat->current_ma < bat->design_mah * 5 / 100) {
		gb2_stop(chg);
		chg->state = GB2_SWELL_STOP;
		return;
	}

	if (bat->voltage_mv > GB2_OVERVOLTAGE_MV) {
		if (chg->overvoltage_seen) {
			gb2_error(chg, "battery over-voltage");
			return;
		}
		chg->overvoltage_seen = true;
	} else {
		chg->overvoltage_seen = false;
	}

	gb2_update_swell(chg, bat->temp);
}

static int gb2_read_battery(struct gb2_charger *chg, struct gb2_battery *bat)
{
	static const enum power_supply_property props[] = {
		POWER_SUPPLY_PROP_PRESENT,
		POWER_SUPPLY_PROP_VOLTAGE_NOW,
		POWER_SUPPLY_PROP_CURRENT_NOW,
		POWER_SUPPLY_PROP_TEMP,
		POWER_SUPPLY_PROP_CAPACITY,
		POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
		POWER_SUPPLY_PROP_CHARGE_FULL,
		POWER_SUPPLY_PROP_STATUS,
	};
	union power_supply_propval val[ARRAY_SIZE(props)];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(props); i++) {
		ret = power_supply_get_property(chg->battery, props[i], &val[i]);
		if (ret)
			return ret;
	}

	if (!val[0].intval)
		return -ENODEV;

	bat->voltage_mv = val[1].intval / 1000;
	bat->current_ma = abs(val[2].intval) / 1000;
	bat->temp = val[3].intval;
	bat->capacity = val[4].intval;
	bat->design_mah = val[5].intval / 1000;
	bat->full_mah = val[6].intval / 1000;
	bat->full = val[7].intval == POWER_SUPPLY_STATUS_FULL;

	return 0;
}

struct gb2_input {
	struct gb2_charger *chg;
	int usb_type;
	int mv;
	int ma;
};

/* power_supply_for_each_psy() callback: picks the first online input */
static int gb2_find_input(struct power_supply *psy, void *data)
{
	struct gb2_input *input = data;
	struct gb2_charger *chg = input->chg;
	union power_supply_propval online, usb_type, uv, ua;
	unsigned int i;

	for (i = 0; i < chg->num_inputs; i++) {
		if (dev_fwnode(psy->dev.parent) != chg->inputs[i])
			continue;

		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &online) ||
		    !online.intval ||
		    power_supply_get_property(psy, POWER_SUPPLY_PROP_USB_TYPE, &usb_type) ||
		    power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv) ||
		    power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_MAX, &ua))
			return 0;

		input->usb_type = usb_type.intval;
		input->mv = uv.intval / 1000;
		input->ma = ua.intval / 1000;
		return 1;
	}

	return 0;
}

/*
 * Input current limit for the adapter, as Windows calculates it, or 0 when
 * no USB-C port reports the adapter. Windows then knows the adapter type
 * from its MUIC and only falls back to 86 mA for unknown ones; without that
 * information, clamping would leave the system to run from the battery.
 */
static int gb2_input_limit(struct gb2_charger *chg)
{
	struct gb2_input input = { .chg = chg };
	int limit;

	if (power_supply_for_each_psy(&input, gb2_find_input) <= 0)
		return 0;

	limit = min(input.ma, GB2_INPUT_MAX_MA);
	if (input.usb_type == POWER_SUPPLY_USB_TYPE_PD && input.mv >= 1000)
		limit = min(limit, GB2_INPUT_MAX_MW * 1000 / input.mv);

	return max(limit, 0);
}

static void gb2_set_input_limit(struct gb2_charger *chg)
{
	int ma = gb2_input_limit(chg);

	/* Unknown adapter: keep the limit the charger already has */
	if (!ma || ma == chg->input_ma)
		return;

	if (!gb2_write(chg, ISL9238_ADAPTER_CURRENT1, ma) &&
	    !gb2_write(chg, ISL9238_ADAPTER_CURRENT2, ma))
		chg->input_ma = ma;
}

static int gb2_init_charger(struct gb2_charger *chg)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(gb2_init_regs); i++) {
		ret = gb2_write(chg, gb2_init_regs[i].reg, gb2_init_regs[i].val);
		if (ret)
			return ret;
	}

	chg->input_ma = 0;
	gb2_set_input_limit(chg);
	gb2_stop(chg);
	chg->state = GB2_IDLE;
	chg->initialised = true;

	return 0;
}

static void gb2_refresh(struct gb2_charger *chg)
{
	int ctrl1;

	if (++chg->refresh < GB2_REFRESH_TICKS)
		return;
	chg->refresh = 0;

	ctrl1 = gb2_read(chg, ISL9238_CONTROL1);
	if (ctrl1 >= 0 && ctrl1 & ISL9238_CONTROL1_OTG)
		gb2_write(chg, ISL9238_CONTROL1, ISL9238_CONTROL1_DEFAULT);

	/* Rewriting the current and voltage also feeds the watchdog */
	if (chg->state == GB2_PRECHARGE || chg->state == GB2_MAIN)
		gb2_apply(chg);
	else
		gb2_write(chg, ISL9238_CHARGE_CURRENT, 0);

	/* The adapter limit reverts to its pin default on a re-plug */
	if (gb2_read(chg, ISL9238_ADAPTER_CURRENT1) !=
	    (chg->input_ma & ISL9238_CURRENT_MASK)) {
		chg->input_ma = 0;
		gb2_set_input_limit(chg);
	}
}

static void gb2_tick(struct gb2_charger *chg)
{
	struct gb2_battery bat;
	int info2, ret;

	info2 = gb2_read(chg, ISL9238_INFO2);
	if (info2 < 0)
		return;

	chg->online = info2 & ISL9238_INFO2_ACOK;
	if (!chg->online) {
		if (chg->initialised)
			gb2_stop(chg);
		chg->initialised = false;
		chg->state = GB2_IDLE;
		return;
	}

	if (!chg->initialised && gb2_init_charger(chg))
		return;

	gb2_set_input_limit(chg);

	ret = gb2_read_battery(chg, &bat);
	if (ret == -ENODEV) {
		/* Battery removed */
		gb2_stop(chg);
		chg->state = GB2_IDLE;
		return;
	}
	if (ret) {
		/*
		 * No battery data: keep the last programming without
		 * refreshing it, the watchdog stops the charger if this
		 * persists.
		 */
		return;
	}

	chg->last_temp = bat.temp;
	gb2_refresh(chg);

	switch (chg->state) {
	case GB2_IDLE:
		gb2_start_precharge(chg);
		break;
	case GB2_PRECHARGE:
		if (--chg->timer == 0) {
			gb2_error(chg, "precharge timeout");
			break;
		}
		gb2_precharge_step(chg, &bat);
		break;
	case GB2_MAIN:
		if (--chg->timer == 0) {
			dev_warn(chg->dev, "charge timer expired\n");
			gb2_stop(chg);
			chg->state = GB2_DONE;
			break;
		}
		gb2_main_step(chg, &bat);
		break;
	case GB2_FULL:
		if (!gb2_temp_ok(bat.temp))
			chg->state = GB2_TEMP_FAULT;
		else if (bat.capacity <= GB2_RECHARGE_PCT)
			gb2_start_main(chg, &bat);
		break;
	case GB2_TEMP_FAULT:
		if (gb2_temp_recovered(bat.temp))
			chg->state = GB2_IDLE;
		break;
	case GB2_SWELL_STOP:
		if ((bat.temp >= GB2_TEMP_SWELL_RESUME_MIN &&
		     bat.temp <= GB2_TEMP_SWELL_RESUME_MAX) ||
		    !gb2_temp_ok(bat.temp))
			chg->state = GB2_IDLE;
		break;
	case GB2_DONE:
		break;
	}
}

static void gb2_work(struct work_struct *work)
{
	struct gb2_charger *chg = container_of(work, struct gb2_charger, work.work);
	enum gb2_state old_state;
	bool old_online;

	mutex_lock(&chg->lock);
	old_state = chg->state;
	old_online = chg->online;
	gb2_tick(chg);
	mutex_unlock(&chg->lock);

	if (chg->state != old_state || chg->online != old_online)
		power_supply_changed(chg->psy);

	schedule_delayed_work(&chg->work, GB2_TICK);
}

static void gb2_external_power_changed(struct power_supply *psy)
{
	struct gb2_charger *chg = power_supply_get_drvdata(psy);

	mod_delayed_work(system_wq, &chg->work, 0);
}

static const enum power_supply_property gb2_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
};

static int gb2_get_property(struct power_supply *psy,
			    enum power_supply_property psp,
			    union power_supply_propval *val)
{
	struct gb2_charger *chg = power_supply_get_drvdata(psy);
	bool charging;
	int ma, mv;

	mutex_lock(&chg->lock);
	charging = chg->online && (chg->state == GB2_PRECHARGE ||
				   chg->state == GB2_MAIN);
	gb2_swell_values(chg, &ma, &mv);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = chg->online;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (!chg->online)
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		else if (charging)
			val->intval = POWER_SUPPLY_STATUS_CHARGING;
		else if (chg->state == GB2_FULL)
			val->intval = POWER_SUPPLY_STATUS_FULL;
		else
			val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		if (!charging)
			val->intval = POWER_SUPPLY_CHARGE_TYPE_NONE;
		else if (chg->state == GB2_PRECHARGE)
			val->intval = POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
		else
			val->intval = POWER_SUPPLY_CHARGE_TYPE_FAST;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		if (chg->state == GB2_TEMP_FAULT)
			val->intval = chg->last_temp < GB2_TEMP_MIN ?
				      POWER_SUPPLY_HEALTH_COLD :
				      POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (chg->state == GB2_DONE)
			val->intval = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
		else
			val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		val->intval = charging ? ma * 1000 : 0;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = mv * 1000;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = chg->input_ma * 1000;
		break;
	default:
		mutex_unlock(&chg->lock);
		return -EINVAL;
	}
	mutex_unlock(&chg->lock);

	return 0;
}

static const struct power_supply_desc gb2_desc = {
	.name = "galaxybook2-charger",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = gb2_props,
	.num_properties = ARRAY_SIZE(gb2_props),
	.get_property = gb2_get_property,
	.external_power_changed = gb2_external_power_changed,
};

static void gb2_shutdown_charger(void *data)
{
	struct gb2_charger *chg = data;

	cancel_delayed_work_sync(&chg->work);
	gb2_write(chg, ISL9238_CHARGE_CURRENT, 0);
}

static void gb2_put_inputs(void *data)
{
	struct gb2_charger *chg = data;
	unsigned int i;

	for (i = 0; i < chg->num_inputs; i++)
		fwnode_handle_put(chg->inputs[i]);
}

static int gb2_probe(struct i2c_client *client)
{
	struct power_supply_config psy_cfg = {};
	struct device *dev = &client->dev;
	struct fwnode_reference_args args;
	struct gb2_charger *chg;
	int i, ret;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->dev = dev;
	chg->client = client;
	ret = devm_mutex_init(dev, &chg->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&chg->work, gb2_work);

	ret = gb2_read(chg, ISL9238_MANUFACTURER_ID);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to read manufacturer id\n");
	if (ret != ISL9238_MANUFACTURER_INTERSIL)
		return dev_err_probe(dev, -ENODEV, "unexpected manufacturer %#x\n", ret);

	chg->battery = devm_power_supply_get_by_reference(dev, "monitored-battery");
	if (IS_ERR_OR_NULL(chg->battery))
		return dev_err_probe(dev, chg->battery ? PTR_ERR(chg->battery) :
				     -EPROBE_DEFER, "failed to get battery\n");

	/* The adapter side power supplies, one per USB-C port */
	for (i = 0; i < ARRAY_SIZE(chg->inputs); i++) {
		if (fwnode_property_get_reference_args(dev_fwnode(dev),
						       "power-supplies", NULL,
						       0, i, &args))
			break;
		chg->inputs[i] = args.fwnode;
		chg->num_inputs++;
	}
	ret = devm_add_action_or_reset(dev, gb2_put_inputs, chg);
	if (ret)
		return ret;

	psy_cfg.drv_data = chg;
	psy_cfg.fwnode = dev_fwnode(dev);
	chg->psy = devm_power_supply_register(dev, &gb2_desc, &psy_cfg);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy),
				     "failed to register power supply\n");

	ret = devm_add_action_or_reset(dev, gb2_shutdown_charger, chg);
	if (ret)
		return ret;

	schedule_delayed_work(&chg->work, 0);

	return 0;
}

static const struct of_device_id gb2_of_match[] = {
	{ .compatible = "samsung,galaxybook2-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, gb2_of_match);

static struct i2c_driver gb2_driver = {
	.driver = {
		.name = "galaxybook2-charger",
		.of_match_table = gb2_of_match,
	},
	.probe = gb2_probe,
};
module_i2c_driver(gb2_driver);

MODULE_DESCRIPTION("Samsung Galaxy Book2 battery charger driver");
MODULE_LICENSE("GPL");
