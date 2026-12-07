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
#include <linux/notifier.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/reboot.h>

#define DRIVER_NAME "victus_battery_limiter"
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

static bool hold_when_off = true;
module_param(hold_when_off, bool, 0644);
MODULE_PARM_DESC(hold_when_off, "Write HOLD mode before suspend and poweroff to slow charging (default: on)");

/* ACPI method paths for HP Victus */
#define ACPI_SBCO_METHOD "\\_SB.WMID.SBCO"
#define ACPI_GBCO_METHOD "\\_SB.WMID.GBCO"

/* SBCO mode values (second argument) */
#define MODE_AUTO 0x0
#define MODE_HOLD 0x3
#define MODE_INHIBIT 0x5

/* GBCO return values (first byte of returned buffer) */
#define REPORTED_AUTO 0
#define REPORTED_CHARGING 1
#define REPORTED_DISCHARGING 2
#define REPORTED_HOLD 3
#define REPORTED_INHIBIT 4
#define REPORTED_INHIBIT_VARIANT 5
#define REPORTED_NO_BATTERY 0xFF

/*
 * State machine matching hp-charge-limit-rs logic:
 * - STARTING: Initial state, sets mode based on current capacity
 * - CHARGING: Battery charging (mode=auto), waiting to reach stop threshold
 * - LIMITING: Charge stopped (mode=inhibit), waiting to reach start threshold
 */
enum limiter_state {
	STATE_STARTING,
	STATE_CHARGING,
	STATE_LIMITING,
};

struct hp_victus_data {
	struct delayed_work monitor_work;
	struct notifier_block power_supply_notifier;
	struct notifier_block pm_notifier;
	bool pm_registered;
	bool suspending; /* Between suspend-prepare and post-suspend: don't touch the mode */
	struct notifier_block reboot_notifier;
	bool reboot_registered;
	int last_on_ac; /* -1 unknown, 0 offline, 1 online */
	enum limiter_state state;
	struct power_supply *battery_psy;
	struct mutex lock;
	bool notifier_registered;
	bool failing; /* Last write failed, suppress repeated error events */
	bool capacity_error_reported;
	bool ac_error_reported;
	bool ac_offline_reported;
};

static struct hp_victus_data *driver_data;

/*
 * Read current charge mode from firmware via GBCO
 * Returns: mode byte (0=auto, 1=charging, 4=inhibit, etc.) or negative error
 */
static int hp_victus_read_mode(void)
{
	acpi_handle handle;
	acpi_status status;
	struct acpi_buffer output = { ACPI_ALLOCATE_BUFFER, NULL };
	union acpi_object *out_obj;
	int mode = -EIO;

	status = acpi_get_handle(NULL, ACPI_GBCO_METHOD, &handle);
	if (ACPI_FAILURE(status)) {
		pr_err("%s: Failed to get ACPI handle for %s\n",
		       DRIVER_NAME, ACPI_GBCO_METHOD);
		return -ENODEV;
	}

	status = acpi_evaluate_object(handle, NULL, NULL, &output);
	if (ACPI_FAILURE(status)) {
		pr_err("%s: ACPI call %s failed: %d\n",
		       DRIVER_NAME, ACPI_GBCO_METHOD, status);
		return -EIO;
	}

	out_obj = output.pointer;
	
	/* Expected reply: [status, size, {mode, 0xff, 0, 0}] */
	if (out_obj && out_obj->type == ACPI_TYPE_PACKAGE &&
	    out_obj->package.count == 3) {
		union acpi_object *status_elem = &out_obj->package.elements[0];
		union acpi_object *size_elem = &out_obj->package.elements[1];
		union acpi_object *data_elem = &out_obj->package.elements[2];

		if (status_elem->type == ACPI_TYPE_INTEGER &&
		    status_elem->integer.value == 0 &&
		    size_elem->type == ACPI_TYPE_INTEGER &&
		    size_elem->integer.value == 4 &&
		    data_elem->type == ACPI_TYPE_BUFFER &&
		    data_elem->buffer.length == 4 &&
		    data_elem->buffer.pointer) {
			mode = data_elem->buffer.pointer[0];
		} else if (status_elem->type == ACPI_TYPE_INTEGER &&
			   status_elem->integer.value != 0) {
			pr_warn("%s: GBCO returned error status: 0x%llx\n",
				DRIVER_NAME, status_elem->integer.value);
		}
	}

	if (mode < 0)
		pr_err("%s: GBCO returned an unexpected reply\n", DRIVER_NAME);

	kfree(output.pointer);
	return mode;
}

/*
 * Set charge mode via SBCO, with read-before-write verification
 * Args: arg0=0x0, arg1=mode (0x0=auto, 0x5=inhibit), arg2=0x0, arg3=0x0
 * Returns: 0 on success, negative error code on failure
 */
static int hp_victus_set_charge_mode(u32 mode)
{
	acpi_handle handle;
	acpi_status status;
	struct acpi_object_list args;
	union acpi_object in_objs[4];
	union acpi_object *out_obj;
	struct acpi_buffer output = { ACPI_ALLOCATE_BUFFER, NULL };
	int current_mode;
	int ret = -EPROTO;

	/* Read-before-write: verify GBCO works before attempting SBCO */
	current_mode = hp_victus_read_mode();
	if (current_mode < 0) {
		pr_err("%s: Read verification failed before write\n", DRIVER_NAME);
		return current_mode;
	}
	if (current_mode == REPORTED_NO_BATTERY) {
		pr_warn_ratelimited("%s: Firmware reports no battery; "
				    "refusing charge-mode change\n", DRIVER_NAME);
		return -ENODEV;
	}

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
	
	/* Expected reply: [status, size] or [status, size, {buffer}] */
	if (out_obj && out_obj->type == ACPI_TYPE_PACKAGE &&
	    out_obj->package.count == 3) {
		union acpi_object *status_elem = &out_obj->package.elements[0];
		union acpi_object *size_elem = &out_obj->package.elements[1];
		union acpi_object *data_elem = &out_obj->package.elements[2];

		if (status_elem->type == ACPI_TYPE_INTEGER &&
		    size_elem->type == ACPI_TYPE_INTEGER &&
		    data_elem->type == ACPI_TYPE_BUFFER &&
		    data_elem->buffer.length == 4 &&
		    data_elem->buffer.pointer) {
			u32 fw_status = (u32)data_elem->buffer.pointer[0] |
					((u32)data_elem->buffer.pointer[1] << 8) |
					((u32)data_elem->buffer.pointer[2] << 16) |
					((u32)data_elem->buffer.pointer[3] << 24);

			if (status_elem->integer.value == 0 &&
			    size_elem->integer.value == 0 &&
			    fw_status == 0)
				ret = 0;
			else {
				ret = -EIO;
				pr_err("%s: SBCO returned firmware error "
				       "(status=%lld, size=%lld, data=0x%x)\n",
				       DRIVER_NAME,
				       status_elem->integer.value,
				       size_elem->integer.value,
				       fw_status);
			}
		}
	}

	if (ret == -EPROTO)
		pr_err("%s: SBCO returned an unexpected reply\n", DRIVER_NAME);

	kfree(output.pointer);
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

	if (val.intval < 0 || val.intval > 100)
		return -ERANGE;

	return val.intval;
}

static int hp_victus_on_ac(bool *on_ac)
{
	struct power_supply *ac_psy;
	union power_supply_propval val;
	int ret;

	ac_psy = power_supply_get_by_name("ADP1");
	if (!ac_psy)
		return -ENODEV;

	ret = power_supply_get_property(ac_psy, POWER_SUPPLY_PROP_ONLINE, &val);
	power_supply_put(ac_psy);
	if (ret)
		return ret;

	*on_ac = val.intval != 0;
	return 0;
}

/* Log firmware mode, AC state, capacity and energy for sleep/AC diagnostics */
static void hp_victus_log_state(struct hp_victus_data *data, const char *when)
{
	union power_supply_propval val;
	bool on_ac = false;
	int ac_ret = hp_victus_on_ac(&on_ac);
	int mode = hp_victus_read_mode();
	int capacity = hp_victus_read_capacity(data);
	int energy = -1;

	if (data->battery_psy &&
	    !power_supply_get_property(data->battery_psy,
				       POWER_SUPPLY_PROP_ENERGY_NOW, &val))
		energy = val.intval;

	pr_info("%s: %s: gbco_mode=%d ac=%d cap=%d%% energy_now=%d\n",
		DRIVER_NAME, when, mode, ac_ret ? -1 : on_ac, capacity, energy);
}

/*
 * Write HOLD before the machine sleeps or powers off. Caller holds data->lock.
 * Skipped at or below the start threshold so a low battery can still charge.
 */
static void hp_victus_hold_for_off(struct hp_victus_data *data, const char *label)
{
	int capacity;
	int ret;

	if (!hold_when_off)
		return;

	capacity = hp_victus_read_capacity(data);
	if (capacity < 0 || capacity <= charge_start_threshold) {
		pr_info("%s: %s: cap=%d%%, not writing HOLD\n",
			DRIVER_NAME, label, capacity);
		return;
	}

	ret = hp_victus_set_charge_mode(MODE_HOLD);
	pr_info("%s: %s: wrote HOLD ret=%d\n", DRIVER_NAME, label, ret);
}

static int hp_victus_reboot_event(struct notifier_block *notifier,
				  unsigned long action, void *unused)
{
	struct hp_victus_data *limiter =
		container_of(notifier, struct hp_victus_data, reboot_notifier);

	if (action != SYS_POWER_OFF && action != SYS_HALT)
		return NOTIFY_DONE;

	mutex_lock(&limiter->lock);
	limiter->suspending = true; /* stop the monitor from overwriting HOLD */
	hp_victus_hold_for_off(limiter, "poweroff");
	mutex_unlock(&limiter->lock);
	return NOTIFY_DONE;
}

static int hp_victus_pm_event(struct notifier_block *notifier,
			      unsigned long event, void *unused)
{
	struct hp_victus_data *limiter =
		container_of(notifier, struct hp_victus_data, pm_notifier);

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
		hp_victus_log_state(limiter, "suspend-prepare");
		mutex_lock(&limiter->lock);
		limiter->suspending = true;
		hp_victus_hold_for_off(limiter, "suspend-prepare");
		mutex_unlock(&limiter->lock);
		if (hold_when_off)
			hp_victus_log_state(limiter, "suspend-hold-readback");
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
		/* Log what the firmware did during sleep before we touch it */
		hp_victus_log_state(limiter, "post-suspend");
		mutex_lock(&limiter->lock);
		limiter->suspending = false;
		limiter->state = STATE_STARTING;
		mutex_unlock(&limiter->lock);
		mod_delayed_work(system_wq, &limiter->monitor_work, 0);
		break;
	}
	return NOTIFY_DONE;
}

static int hp_victus_power_supply_event(struct notifier_block *notifier,
				       unsigned long event, void *data)
{
	struct hp_victus_data *limiter =
		container_of(notifier, struct hp_victus_data,
			     power_supply_notifier);
	struct power_supply *psy = data;

	if (event != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc ||
	    !psy->desc->name || strcmp(psy->desc->name, "ADP1"))
		return NOTIFY_DONE;

	pr_debug("%s: ADP1 changed; queueing immediate check\n", DRIVER_NAME);
	mod_delayed_work(system_wq, &limiter->monitor_work, 0);
	return NOTIFY_OK;
}

/*
 * Attempt to set mode; tracks failing state to suppress repeated error events
 */
static int hp_victus_attempt_set_mode(struct hp_victus_data *data, u32 mode, 
                                      const char *label, int capacity)
{
	int ret = hp_victus_set_charge_mode(mode);
	
	if (ret == 0) {
		data->failing = false;
		pr_info("%s: %s: cap=%d%% -> mode=%s\n", 
		        DRIVER_NAME, label, capacity,
		        mode == MODE_INHIBIT ? "inhibit" : "auto");
		return 0;
	} else {
		if (!data->failing) {
			pr_err("%s: %s: cap=%d%% -> mode=%s FAILED: %d\n",
			       DRIVER_NAME, label, capacity,
			       mode == MODE_INHIBIT ? "inhibit" : "auto", ret);
		}
		data->failing = true;
		return ret;
	}
}

/*
 * Re-assert mode on every tick (repairs mode changed externally)
 */
static void hp_victus_reassert(struct hp_victus_data *data, u32 mode)
{
	int ret = hp_victus_set_charge_mode(mode);
	if (ret != 0 && !data->failing) {
		pr_err("%s: Failed to reassert mode=%s: %d\n",
		       DRIVER_NAME, mode == MODE_INHIBIT ? "inhibit" : "auto", ret);
		data->failing = true;
	}
}

/*
 * Enter state: set mode unconditionally based on capacity
 * Used at startup and when transitioning states
 */
static void hp_victus_enter_state(struct hp_victus_data *data, int capacity)
{
	u32 mode;
	const char *label;
	enum limiter_state new_state;

	if (capacity <= charge_start_threshold) {
		mode = MODE_AUTO;
		new_state = STATE_CHARGING;
		label = (data->state == STATE_STARTING) ? "start" : "resume";
	} else {
		mode = MODE_INHIBIT;
		new_state = STATE_LIMITING;
		label = "start";
	}

	if (hp_victus_attempt_set_mode(data, mode, label, capacity) == 0) {
		data->state = new_state;
	}
	/* If write fails, stay in current state and retry next tick */
}

/*
 * Main monitoring logic - state machine with mode re-assertion
 * Matches hp-charge-limit-rs limiter.rs logic
 */
static void hp_victus_monitor_work(struct work_struct *work)
{
	struct hp_victus_data *data = container_of(work, struct hp_victus_data,
						   monitor_work.work);
	int capacity;
	int ret;
	bool on_ac;

	if (READ_ONCE(data->suspending))
		goto reschedule;

	capacity = hp_victus_read_capacity(data);
	if (capacity < 0) {
		if (!data->capacity_error_reported)
			pr_err("%s: Cannot read battery capacity: %d\n",
			       DRIVER_NAME, capacity);
		data->capacity_error_reported = true;
		goto reschedule;
	}
	data->capacity_error_reported = false;

	ret = hp_victus_on_ac(&on_ac);
	if (ret) {
		if (!data->ac_error_reported)
			pr_err("%s: Cannot read ADP1 online state: %d\n",
			       DRIVER_NAME, ret);
		data->ac_error_reported = true;
		goto reschedule;
	}
	data->ac_error_reported = false;

	if (data->last_on_ac != (int)on_ac) {
		data->last_on_ac = on_ac;
		hp_victus_log_state(data, on_ac ? "ac-online" : "ac-offline");
	}

	if (!on_ac) {
		if (!data->ac_offline_reported)
			pr_info("%s: AC adapter offline; leaving firmware mode unchanged\n",
				DRIVER_NAME);
		data->ac_offline_reported = true;
		goto reschedule;
	}
	data->ac_offline_reported = false;

	mutex_lock(&data->lock);

	/* Handle state transitions with hysteresis */
	switch (data->state) {
	case STATE_STARTING:
		/* Initial setup: set mode based on current capacity */
		hp_victus_enter_state(data, capacity);
		break;

	case STATE_CHARGING:
		if (capacity >= charge_stop_threshold) {
			/* Transition to limiting */
			if (hp_victus_attempt_set_mode(data, MODE_INHIBIT, 
			                                "limit", capacity) == 0) {
				data->state = STATE_LIMITING;
			}
		} else if (capacity <= charge_start_threshold) {
			/* Re-assert auto mode while in charging zone */
			hp_victus_reassert(data, MODE_AUTO);
		}
		break;

	case STATE_LIMITING:
		if (capacity <= charge_start_threshold) {
			/* Transition to charging */
			if (hp_victus_attempt_set_mode(data, MODE_AUTO,
			                                "release", capacity) == 0) {
				data->state = STATE_CHARGING;
			}
		} else if (capacity >= charge_stop_threshold) {
			/* Re-assert inhibit mode while in limiting zone */
			hp_victus_reassert(data, MODE_INHIBIT);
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
	driver_data->state = STATE_STARTING;
	driver_data->failing = false;
	driver_data->last_on_ac = -1;

	/* Get battery power supply - try BAT0 first, then BAT1 */
	driver_data->battery_psy = power_supply_get_by_name("BAT0");
	if (!driver_data->battery_psy) {
		driver_data->battery_psy = power_supply_get_by_name("BAT1");
		if (!driver_data->battery_psy) {
			pr_err("%s: Failed to get battery power supply\n", DRIVER_NAME);
			ret = -ENODEV;
			goto err_free;
		}
	}

	/* Initialize and start monitoring work immediately */
	INIT_DELAYED_WORK(&driver_data->monitor_work, hp_victus_monitor_work);
	driver_data->power_supply_notifier.notifier_call =
		hp_victus_power_supply_event;
	ret = power_supply_reg_notifier(&driver_data->power_supply_notifier);
	if (ret) {
		pr_warn("%s: Power-supply notifier unavailable (%d); "
			"using periodic checks only\n", DRIVER_NAME, ret);
	} else {
		driver_data->notifier_registered = true;
	}

	driver_data->pm_notifier.notifier_call = hp_victus_pm_event;
	if (register_pm_notifier(&driver_data->pm_notifier))
		pr_warn("%s: PM notifier unavailable; no suspend/resume handling\n",
			DRIVER_NAME);
	else
		driver_data->pm_registered = true;

	driver_data->reboot_notifier.notifier_call = hp_victus_reboot_event;
	if (register_reboot_notifier(&driver_data->reboot_notifier))
		pr_warn("%s: Reboot notifier unavailable; no poweroff handling\n",
			DRIVER_NAME);
	else
		driver_data->reboot_registered = true;

	schedule_delayed_work(&driver_data->monitor_work, 0);

	pr_info("%s: Started (stop: %d%%, start: %d%%, poll: %ds, "
		"ADP1 event notifier: %s)\n",
		DRIVER_NAME, charge_stop_threshold, charge_start_threshold,
		poll_interval_sec,
		driver_data->notifier_registered ? "registered" : "unavailable");

	return 0;

err_free:
	kfree(driver_data);
	driver_data = NULL;
	return ret;
}

static void __exit hp_victus_battery_exit(void)
{
	int capacity;
	int ret;

	pr_info("%s: HP Victus Battery Limiter Driver unloading\n", DRIVER_NAME);

	if (driver_data) {
		if (driver_data->reboot_registered)
			unregister_reboot_notifier(&driver_data->reboot_notifier);
		if (driver_data->pm_registered)
			unregister_pm_notifier(&driver_data->pm_notifier);
		if (driver_data->notifier_registered)
			power_supply_unreg_notifier(
				&driver_data->power_supply_notifier);

		cancel_delayed_work_sync(&driver_data->monitor_work);
		
		/* Restore auto charging on unload */
		capacity = hp_victus_read_capacity(driver_data);
		if (capacity < 0) {
			pr_warn("%s: Cannot verify battery capacity on unload "
				"(%d); leaving firmware mode unchanged\n",
				DRIVER_NAME, capacity);
		} else {
			pr_info("%s: Restoring auto mode at %d%%\n",
				DRIVER_NAME, capacity);
			ret = hp_victus_set_charge_mode(MODE_AUTO);
			if (ret)
				pr_warn("%s: Failed to restore auto mode on unload: %d\n",
					DRIVER_NAME, ret);
		}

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
