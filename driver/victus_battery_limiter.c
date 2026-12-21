// SPDX-License-Identifier: GPL-2.0
/*
 * HP Victus Battery Charge Limiter Driver (WMI Interface)
 *
 * Limits battery charging using HP's WMI command 0x2B (GBCO/SBCO) via
 * wmi_evaluate_method. Reacts immediately to AC plug/unplug events and
 * polls capacity as a fallback.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/acpi.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/notifier.h>

#define DRIVER_NAME "victus_battery_limiter"

#ifndef DRIVER_VERSION
#define DRIVER_VERSION "0.1.0"
#endif

/* Module Parameters */
static int charge_stop_threshold = 80;
static int charge_start_threshold = 75;
static int poll_interval_sec = 30;

module_param(charge_stop_threshold, int, 0644);
MODULE_PARM_DESC(charge_stop_threshold, "Battery percentage to stop charging (1-100)");
module_param(charge_start_threshold, int, 0644);
MODULE_PARM_DESC(charge_start_threshold, "Battery percentage to resume charging (1-100)");
module_param(poll_interval_sec, int, 0644);
MODULE_PARM_DESC(poll_interval_sec, "Polling interval in seconds (1-300)");

/* WMI Definitions */
#define HPWMI_BIOS_GUID "5FB7F034-2C63-45E9-BE91-3D44E2C707E4"
#define HPWMI_BATTERY_CHARGE_MODE 0x2b
#define HPWMI_WRITE 0x02

#define MODE_AUTO    0x00
#define MODE_INHIBIT 0x05

struct bios_args {
	u32 signature;
	u32 command;
	u32 commandtype;
	u32 datasize;
	u8 data[];
};

enum limiter_state { STATE_STARTING, STATE_CHARGING, STATE_LIMITING };

struct hp_victus_data {
	struct delayed_work monitor_work;
	struct notifier_block psy_notifier;
	struct power_supply *battery_psy;
	struct mutex lock;
	enum limiter_state state;
	int last_on_ac; /* -1 = unknown, 0 = off, 1 = on */
};

static struct hp_victus_data *driver_data;

static inline int encode_outsize_for_pvsz(int outsize)
{
	if (outsize > 4096) return -EINVAL;
	if (outsize > 1024) return 5;
	if (outsize > 128) return 4;
	if (outsize > 4) return 3;
	if (outsize > 0) return 2;
	return 1;
}

static int hp_wmi_perform_query(int query, u32 command, void *buffer, int insize, int outsize)
{
	struct acpi_buffer input, output = { ACPI_ALLOCATE_BUFFER, NULL };
	struct bios_args *args;
	int mid, actual_insize, ret;
	size_t bios_args_size;

	mid = encode_outsize_for_pvsz(outsize);
	if (mid < 0) return mid;

	actual_insize = max(insize, 128);
	bios_args_size = struct_size(args, data, actual_insize);
	args = kzalloc(bios_args_size, GFP_KERNEL);
	if (!args) return -ENOMEM;

	input.length = bios_args_size;
	input.pointer = args;

	args->signature = 0x55434553; /* 'SCUS' */
	args->command = command;
	args->commandtype = query;
	args->datasize = insize;
	if (insize > 0 && buffer)
		memcpy(args->data, buffer, insize);

	ret = wmi_evaluate_method(HPWMI_BIOS_GUID, 0, mid, &input, &output);
	kfree(args);
	kfree(output.pointer);
	return ret;
}

static int hp_victus_set_charge_mode(u32 mode)
{
	u32 query_val = mode << 8;
	int ret;

	pr_info("%s: WMI query: setting charge mode = 0x%x\n", DRIVER_NAME, mode);
	ret = hp_wmi_perform_query(HPWMI_BATTERY_CHARGE_MODE, HPWMI_WRITE, &query_val, sizeof(query_val), 0);
	pr_info("%s: WMI query returned: %d\n", DRIVER_NAME, ret);
	return ret;
}

static int hp_victus_read_capacity(struct hp_victus_data *data)
{
	union power_supply_propval val;
	if (!data->battery_psy || power_supply_get_property(data->battery_psy, POWER_SUPPLY_PROP_CAPACITY, &val))
		return -ENODEV;
	return val.intval;
}

static bool hp_victus_is_on_ac(void)
{
	struct power_supply *ac = power_supply_get_by_name("ADP1");
	union power_supply_propval val;
	bool online = false;
	if (ac) {
		if (!power_supply_get_property(ac, POWER_SUPPLY_PROP_ONLINE, &val))
			online = val.intval != 0;
		power_supply_put(ac);
	}
	return online;
}

static void hp_victus_apply_state(struct hp_victus_data *data, int capacity)
{
	u32 mode = (capacity < charge_stop_threshold) ? MODE_AUTO : MODE_INHIBIT;
	int ret = hp_victus_set_charge_mode(mode);

	if (ret == 0) {
		data->state = (mode == MODE_AUTO) ? STATE_CHARGING : STATE_LIMITING;
		pr_info("%s: cap=%d%% -> mode=%s SUCCESS\n", DRIVER_NAME, capacity,
			(mode == MODE_AUTO) ? "auto" : "inhibit");
	} else {
		pr_err("%s: Failed to set mode=0x%x, ret=%d\n", DRIVER_NAME, mode, ret);
	}
}

static void hp_victus_monitor_work(struct work_struct *work)
{
	struct hp_victus_data *data = container_of(work, struct hp_victus_data, monitor_work.work);
	int capacity = hp_victus_read_capacity(data);
	bool on_ac;
	int prev_ac;

	if (capacity < 0) {
		pr_err("%s: failed to read battery capacity\n", DRIVER_NAME);
		goto reschedule;
	}

	on_ac = hp_victus_is_on_ac();
	prev_ac = data->last_on_ac;

	if (prev_ac != (int)on_ac) {
		data->last_on_ac = on_ac;
		if (prev_ac >= 0) {
			if (on_ac)
				pr_info("%s: AC connected (cap=%d%%)\n", DRIVER_NAME, capacity);
			else
				pr_info("%s: AC disconnected\n", DRIVER_NAME);
		}
	}

	if (!on_ac)
		goto reschedule;

	mutex_lock(&data->lock);

	/* Evaluate from scratch on first run and on every AC (re)connect.
	 * On disconnect the EC handles the battery; no WMI call needed. */
	if (data->state == STATE_STARTING || (prev_ac == 0 && on_ac)) {
		hp_victus_apply_state(data, capacity);
	} else if (data->state == STATE_CHARGING && capacity >= charge_stop_threshold) {
		hp_victus_apply_state(data, capacity);
	} else if (data->state == STATE_LIMITING && capacity <= charge_start_threshold) {
		hp_victus_apply_state(data, capacity);
	}

	mutex_unlock(&data->lock);

reschedule:
	schedule_delayed_work(&data->monitor_work, msecs_to_jiffies(poll_interval_sec * 1000));
}

/* React immediately to AC plug/unplug instead of waiting for the next poll. */
static int hp_victus_psy_notifier(struct notifier_block *nb, unsigned long event, void *data)
{
	struct power_supply *psy = data;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !driver_data)
		return NOTIFY_OK;

	if (psy->desc && psy->desc->type == POWER_SUPPLY_TYPE_MAINS)
		mod_delayed_work(system_wq, &driver_data->monitor_work, 0);

	return NOTIFY_OK;
}

static int __init hp_victus_battery_init(void)
{
	int ret;

	if (charge_stop_threshold < 1 || charge_stop_threshold > 100 ||
	    charge_start_threshold < 1 || charge_start_threshold > 100 ||
	    charge_stop_threshold <= charge_start_threshold) {
		pr_err("%s: invalid thresholds (stop=%d%%, start=%d%%); require 1-100 and stop > start\n",
			DRIVER_NAME, charge_stop_threshold, charge_start_threshold);
		return -EINVAL;
	}
	if (poll_interval_sec < 1 || poll_interval_sec > 300) {
		pr_err("%s: invalid poll interval %ds (must be 1-300)\n",
			DRIVER_NAME, poll_interval_sec);
		return -EINVAL;
	}

	driver_data = kzalloc(sizeof(*driver_data), GFP_KERNEL);
	if (!driver_data) return -ENOMEM;
	mutex_init(&driver_data->lock);
	driver_data->state = STATE_STARTING;
	driver_data->last_on_ac = -1;
	driver_data->battery_psy = power_supply_get_by_name("BAT0");

	INIT_DELAYED_WORK(&driver_data->monitor_work, hp_victus_monitor_work);

	driver_data->psy_notifier.notifier_call = hp_victus_psy_notifier;
	ret = power_supply_reg_notifier(&driver_data->psy_notifier);
	if (ret) {
		pr_err("%s: failed to register power supply notifier: %d\n", DRIVER_NAME, ret);
		if (driver_data->battery_psy) power_supply_put(driver_data->battery_psy);
		kfree(driver_data);
		driver_data = NULL;
		return ret;
	}

	schedule_delayed_work(&driver_data->monitor_work, 0);

	pr_info("%s: Driver loaded (stop: %d%%, start: %d%%, poll: %ds)\n",
		DRIVER_NAME, charge_stop_threshold, charge_start_threshold, poll_interval_sec);
	return 0;
}

static void __exit hp_victus_battery_exit(void)
{
	power_supply_unreg_notifier(&driver_data->psy_notifier);
	cancel_delayed_work_sync(&driver_data->monitor_work);
	hp_victus_set_charge_mode(MODE_AUTO);
	if (driver_data->battery_psy) power_supply_put(driver_data->battery_psy);
	kfree(driver_data);
}

module_init(hp_victus_battery_init);
module_exit(hp_victus_battery_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Mazen");
MODULE_DESCRIPTION("HP Victus Battery Charge Limiter (WMI 0x2B)");
MODULE_VERSION(DRIVER_VERSION);
