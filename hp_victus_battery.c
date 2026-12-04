// SPDX-License-Identifier: GPL-2.0
/*
 * HP Victus Battery Charge Limiter Driver
 * 
 * Automatically limits battery charging to 85% via ACPI calls.
 * Specifically designed for HP Victus by HP Gaming Laptop 15-fa1xxx.
 *
 * Author: Mazen
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/acpi.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>
#include <linux/slab.h>
#include <linux/delay.h>

#define DRIVER_NAME "hp_victus_battery"
#define DRIVER_VERSION "0.1.0"

/* Default thresholds - can be overridden via module parameters */
static int charge_stop_threshold = 85;
static int charge_start_threshold = 80;
static int poll_interval_sec = 10;

module_param(charge_stop_threshold, int, 0644);
MODULE_PARM_DESC(charge_stop_threshold, "Battery percentage to stop charging (default: 85)");

module_param(charge_start_threshold, int, 0644);
MODULE_PARM_DESC(charge_start_threshold, "Battery percentage to resume charging (default: 80)");

module_param(poll_interval_sec, int, 0644);
MODULE_PARM_DESC(poll_interval_sec, "Polling interval in seconds (default: 10)");

/* ACPI method paths for HP Victus */
#define ACPI_SBCO_METHOD "\\_SB.WMID.SBCO"
#define ACPI_GBCO_METHOD "\\_SB.WMID.GBCO"

/* SBCO mode values (second argument) */
#define MODE_AUTO 0x0
#define MODE_INHIBIT 0x5

/* GBCO return values */
#define REPORTED_AUTO 0
#define REPORTED_CHARGING 1
#define REPORTED_INHIBIT 4

enum charge_state {
	STATE_CHARGING,
	STATE_LIMITING,
};

struct hp_victus_data {
	struct delayed_work monitor_work;
	enum charge_state state;
	struct power_supply *battery_psy;
	struct mutex lock;
};

static struct hp_victus_data *driver_data;

/*
 * Call ACPI SBCO method to set charge mode
 * Args: arg0=0x0, arg1=mode (0x0=auto, 0x5=inhibit), arg2=0x0, arg3=0x0
 */
static int hp_victus_set_charge_mode(bool inhibit)
{
	acpi_handle handle;
	acpi_status status;
	struct acpi_object_list args;
	union acpi_object in_objs[4];
	union acpi_object *out_obj;
	struct acpi_buffer output = { ACPI_ALLOCATE_BUFFER, NULL };
	u32 mode = inhibit ? MODE_INHIBIT : MODE_AUTO;
	int ret = 0;

	status = acpi_get_handle(NULL, ACPI_SBCO_METHOD, &handle);
	if (ACPI_FAILURE(status)) {
		pr_err("%s: Failed to get ACPI handle for %s\n",
		       DRIVER_NAME, ACPI_SBCO_METHOD);
		return -ENODEV;
	}

	/* Prepare arguments: SBCO(0x0, mode, 0x0, 0x0) */
	in_objs[0].type = ACPI_TYPE_INTEGER;
	in_objs[0].integer.value = 0x0;
	in_objs[1].type = ACPI_TYPE_INTEGER;
	in_objs[1].integer.value = mode;
	in_objs[2].type = ACPI_TYPE_INTEGER;
	in_objs[2].integer.value = 0x0;
	in_objs[3].type = ACPI_TYPE_INTEGER;
	in_objs[3].integer.value = 0x0;

	args.count = 4;
	args.pointer = in_objs;

	status = acpi_evaluate_object(handle, NULL, &args, &output);
	if (ACPI_FAILURE(status)) {
		pr_err("%s: ACPI call %s failed: %d\n",
		       DRIVER_NAME, ACPI_SBCO_METHOD, status);
		return -EIO;
	}

	out_obj = output.pointer;
	if (out_obj && out_obj->type == ACPI_TYPE_PACKAGE) {
		if (out_obj->package.count >= 1) {
			union acpi_object *elem = &out_obj->package.elements[0];
			if (elem->type == ACPI_TYPE_INTEGER && elem->integer.value != 0) {
				pr_warn("%s: ACPI method returned error: 0x%llx\n",
					DRIVER_NAME, elem->integer.value);
				ret = -EIO;
			}
		}
	}

	kfree(output.pointer);

	pr_info("%s: Charge mode set to %s\n", 
	        DRIVER_NAME, inhibit ? "inhibit" : "auto");

	return ret;
}

/*
 * Read battery capacity from power supply subsystem
 */
static int hp_victus_read_capacity(struct hp_victus_data *data)
{
	union power_supply_propval val;
	int ret;

	if (!data->battery_psy)
		return -ENODEV;

	ret = power_supply_get_property(data->battery_psy,
					POWER_SUPPLY_PROP_CAPACITY, &val);
	if (ret)
		return ret;

	return val.intval;
}

/*
 * Check if AC adapter is online
 */
static bool hp_victus_on_ac(void)
{
	struct power_supply *psy;
	union power_supply_propval val;
	bool online = false;

	psy = power_supply_get_by_name("ADP1");
	if (!psy) {
		psy = power_supply_get_by_name("AC");
		if (!psy)
			return false;
	}

	if (power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val) == 0)
		online = (val.intval == 1);

	power_supply_put(psy);
	return online;
}

/*
 * Main monitoring logic - check battery and control charging
 */
static void hp_victus_monitor_work(struct work_struct *work)
{
	struct hp_victus_data *data = container_of(work, struct hp_victus_data,
						   monitor_work.work);
	int capacity;
	bool on_ac;

	capacity = hp_victus_read_capacity(data);
	if (capacity < 0) {
		pr_debug("%s: Failed to read capacity: %d\n", DRIVER_NAME, capacity);
		goto reschedule;
	}

	on_ac = hp_victus_on_ac();
	if (!on_ac) {
		/* Not on AC, don't manage charging */
		goto reschedule;
	}

	mutex_lock(&data->lock);

	switch (data->state) {
	case STATE_CHARGING:
		if (capacity >= charge_stop_threshold) {
			pr_info("%s: Battery at %d%%, stopping charge\n",
			        DRIVER_NAME, capacity);
			if (hp_victus_set_charge_mode(true) == 0)
				data->state = STATE_LIMITING;
		}
		break;

	case STATE_LIMITING:
		if (capacity <= charge_start_threshold) {
			pr_info("%s: Battery at %d%%, resuming charge\n",
			        DRIVER_NAME, capacity);
			if (hp_victus_set_charge_mode(false) == 0)
				data->state = STATE_CHARGING;
		}
		break;
	}

	mutex_unlock(&data->lock);

reschedule:
	schedule_delayed_work(&data->monitor_work,
			      msecs_to_jiffies(poll_interval_sec * 1000));
}

static int __init hp_victus_battery_init(void)
{
	acpi_handle handle;
	acpi_status status;
	int ret;

	pr_info("%s: HP Victus Battery Limiter Driver v%s loading\n",
	        DRIVER_NAME, DRIVER_VERSION);

	/* Validate parameters */
	if (charge_stop_threshold < 1 || charge_stop_threshold > 100) {
		pr_err("%s: Invalid stop threshold: %d (must be 1-100)\n",
		       DRIVER_NAME, charge_stop_threshold);
		return -EINVAL;
	}
	if (charge_start_threshold < 1 || charge_start_threshold > 100) {
		pr_err("%s: Invalid start threshold: %d (must be 1-100)\n",
		       DRIVER_NAME, charge_start_threshold);
		return -EINVAL;
	}
	if (charge_start_threshold >= charge_stop_threshold) {
		pr_err("%s: Start threshold (%d) must be < stop threshold (%d)\n",
		       DRIVER_NAME, charge_start_threshold, charge_stop_threshold);
		return -EINVAL;
	}
	if (poll_interval_sec < 1 || poll_interval_sec > 300) {
		pr_err("%s: Invalid poll interval: %d (must be 1-300 seconds)\n",
		       DRIVER_NAME, poll_interval_sec);
		return -EINVAL;
	}

	/* Check if ACPI method exists */
	status = acpi_get_handle(NULL, ACPI_SBCO_METHOD, &handle);
	if (ACPI_FAILURE(status)) {
		pr_err("%s: ACPI method %s not found. Is this an HP Victus?\n",
		       DRIVER_NAME, ACPI_SBCO_METHOD);
		return -ENODEV;
	}

	driver_data = kzalloc(sizeof(*driver_data), GFP_KERNEL);
	if (!driver_data)
		return -ENOMEM;

	mutex_init(&driver_data->lock);
	driver_data->state = STATE_CHARGING;

	/* Get battery power supply */
	driver_data->battery_psy = power_supply_get_by_name("BAT0");
	if (!driver_data->battery_psy) {
		pr_err("%s: Failed to get battery power supply\n", DRIVER_NAME);
		ret = -ENODEV;
		goto err_free;
	}

	/* Initialize and start monitoring work */
	INIT_DELAYED_WORK(&driver_data->monitor_work, hp_victus_monitor_work);
	schedule_delayed_work(&driver_data->monitor_work, 
	                      msecs_to_jiffies(5000)); /* Start after 5s */

	pr_info("%s: Started (stop: %d%%, start: %d%%, poll: %ds)\n",
	        DRIVER_NAME, charge_stop_threshold, charge_start_threshold, poll_interval_sec);

	return 0;

err_free:
	kfree(driver_data);
	driver_data = NULL;
	return ret;
}

static void __exit hp_victus_battery_exit(void)
{
	pr_info("%s: HP Victus Battery Limiter Driver unloading\n", DRIVER_NAME);

	if (driver_data) {
		cancel_delayed_work_sync(&driver_data->monitor_work);
		
		/* Restore auto charging on unload */
		hp_victus_set_charge_mode(false);

		if (driver_data->battery_psy)
			power_supply_put(driver_data->battery_psy);

		mutex_destroy(&driver_data->lock);
		kfree(driver_data);
		driver_data = NULL;
	}
}

module_init(hp_victus_battery_init);
module_exit(hp_victus_battery_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Mazen");
MODULE_DESCRIPTION("HP Victus Battery Charge Limiter (auto-stop at 85%)");
MODULE_VERSION(DRIVER_VERSION);
MODULE_ALIAS("platform:victus-battery-limiter");
