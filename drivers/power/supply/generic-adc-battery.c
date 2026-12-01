// SPDX-License-Identifier: GPL-2.0
/*
 * Generic battery driver using IIO
 * Copyright (C) 2012, Anish Kumar <yesanishhere@gmail.com>
 * Copyright (c) 2023, Sebastian Reichel <sre@kernel.org>
 */
#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/gpio/consumer.h>
#include <linux/err.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/reboot.h>
#include <linux/slab.h>
#include <linux/iio/consumer.h>
#include <linux/iio/types.h>
#include <linux/ktime.h>
#include <linux/limits.h>
#include <linux/of.h>
#include <linux/devm-helpers.h>

#include "z1_battery_profile.h"
#include "z1_battery_seed.h"
#include "z1_battery_ui.h"

#define JITTER_DEFAULT 10 /* hope 10ms is enough */
#define Z1_OAM_START_SAMPLES	5
#define Z1_OAM_RUN_SAMPLES	15
#define Z1_OAM_ERROR_REPORT_SECONDS	60

enum gab_chan_type {
	GAB_VOLTAGE = 0,
	GAB_CURRENT,
	GAB_POWER,
	GAB_TEMP,
	GAB_MAX_CHAN_TYPE
};

/*
 * gab_chan_name suggests the standard channel names for commonly used
 * channel types.
 */
static const char *const gab_chan_name[] = {
	[GAB_VOLTAGE]	= "voltage",
	[GAB_CURRENT]	= "current",
	[GAB_POWER]	= "power",
	[GAB_TEMP]	= "temperature",
};

struct gab {
	struct power_supply *psy;
	struct power_supply_desc psy_desc;
	struct iio_channel *channel[GAB_MAX_CHAN_TYPE];
	struct delayed_work bat_work;
	int status;
	struct gpio_desc *charge_finished;
	/* Z1 extension: voltage(uV) -> capacity(%) lookup from DT */
	u32 *cap_volt;		/* voltage descending */
	u32 *cap_pct;		/* capacity ascending */
	int cap_n;
	int last_capacity;	/* -1 unknown */
	bool has_capacity;
	bool use_oam;
	struct iio_channel *boot_ocv;
	struct nvmem_cell *rtc_fg;
	int rtc_soc;
	int boot_mode;
	bool seed_reliable;
	unsigned int good_samples;
	bool stopping;
	bool work_ready;
	struct notifier_block reboot_nb;
	struct delayed_work oam_work;
	struct z1_oam_state oam;
	struct z1_battery_ui ui;
	u64 oam_sample_s;
	/* Diagnostic state owned only by oam_work; not a new capacity policy. */
	u64 oam_last_success_s;
	u64 oam_last_error_report_s;
	u32 oam_failed_sweeps;
	int oam_last_error;
	bool oam_has_sample;
};

static struct gab *to_generic_bat(struct power_supply *psy)
{
	return power_supply_get_drvdata(psy);
}

static void gab_ext_power_changed(struct power_supply *psy)
{
	struct gab *adc_bat = to_generic_bat(psy);

	if (READ_ONCE(adc_bat->work_ready) && !READ_ONCE(adc_bat->stopping))
		schedule_delayed_work(&adc_bat->bat_work, 0);
}

static const enum power_supply_property gab_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
};

/*
 * This properties are set based on the received platform data and this
 * should correspond one-to-one with enum chan_type.
 */
static const enum power_supply_property gab_dyn_props[] = {
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_TEMP,
};

static bool gab_charge_finished(struct gab *adc_bat)
{
	if (!adc_bat->charge_finished)
		return false;
	return gpiod_get_value(adc_bat->charge_finished);
}

static int gab_read_channel(struct gab *adc_bat, enum gab_chan_type channel,
		int *result)
{
	int ret;

	ret = iio_read_channel_processed(adc_bat->channel[channel], result);
	if (ret < 0)
		dev_err(&adc_bat->psy->dev, "read channel error: %d\n", ret);
	else
		*result *= 1000;

	return ret;
}

/*
 * Z1 extension: capacity from a DT-supplied voltage->percent table.
 * Table given as pairs in DT:
 *   voltage-capacity-table = <v0 p0 v1 p1 ...>;  // v in uV, descending
 * Linear interpolation between points; clamped outside the range.
 */
static int gab_capacity_lookup(struct gab *adc_bat, int voltage_uv, int *pct)
{
	int i;

	if (!adc_bat->cap_n)
		return -ENODATA;
	/* below the lowest (most discharged) entry */
	if (voltage_uv <= adc_bat->cap_volt[adc_bat->cap_n - 1]) {
		*pct = adc_bat->cap_pct[adc_bat->cap_n - 1];
		return 0;
	}
	if (voltage_uv >= adc_bat->cap_volt[0]) {
		*pct = adc_bat->cap_pct[0];
		return 0;
	}
	for (i = 0; i < adc_bat->cap_n - 1; i++) {
		int v_hi = adc_bat->cap_volt[i];
		int v_lo = adc_bat->cap_volt[i + 1];

		if (voltage_uv <= v_hi && voltage_uv >= v_lo) {
			int p_hi = adc_bat->cap_pct[i];
			int p_lo = adc_bat->cap_pct[i + 1];

			if (v_hi == v_lo)
				*pct = p_hi;
			else
				*pct = p_lo + (voltage_uv - v_lo) * (p_hi - p_lo)
					/ (v_hi - v_lo);
			return 0;
		}
	}
	*pct = 50;
	return 0;
}

static int gab_z1_sample_vbat(struct gab *adc_bat, int count, int *mv)
{
	int sum = 0;
	int i, ret, sample;

	for (i = 0; i < count; i++) {
		ret = iio_read_channel_processed(adc_bat->channel[GAB_VOLTAGE],
						 &sample);
		if (ret < 0)
			return ret;
		if (sample < 2500 || sample > 4450)
			return -ERANGE;
		sum += sample;
	}

	*mv = sum / count;
	return 0;
}

static int gab_z1_read_rtc_soc(struct gab *adc_bat)
{
	u8 *data;
	size_t length;
	int soc;

	if (!adc_bat->rtc_fg)
		return -ENODATA;

	data = nvmem_cell_read(adc_bat->rtc_fg, &length);
	if (IS_ERR(data))
		return PTR_ERR(data);
	soc = length == 1 && z1_battery_rtc_valid(*data) ? *data : -EINVAL;
	kfree(data);
	return soc;
}

static void gab_z1_save_rtc_soc(struct gab *adc_bat, int capacity, bool force)
{
	int retained = z1_battery_persist_soc(capacity, adc_bat->seed_reliable ||
					   adc_bat->good_samples >= 3);
	u8 soc;
	int ret;

	if (!adc_bat->rtc_fg || retained < 0)
		return;
	soc = retained;
	if (!force && soc == adc_bat->rtc_soc)
		return;

	ret = nvmem_cell_write(adc_bat->rtc_fg, &soc, sizeof(soc));
	if (ret != sizeof(soc)) {
		dev_warn_ratelimited(&adc_bat->psy->dev,
				     "Z1 RTC battery state write failed: %d\n", ret);
		return;
	}
	adc_bat->rtc_soc = soc;
}

static int gab_z1_oam_start(struct gab *adc_bat, int *vbat_mv, int *online)
{
	const struct z1_oam_profile *profile = &z1_oam_stock_profile;
	const char *source = "boot-ocv";
	int batsns_mv, boot_mv = 0, initial_mv, ocv_mv, ocv_soc, seed_soc;
	int rtc_soc;
	int supplied, ret;

	ret = gab_z1_sample_vbat(adc_bat, Z1_OAM_START_SAMPLES, &batsns_mv);
	if (ret)
		return ret;

	supplied = power_supply_am_i_supplied(adc_bat->psy);
	if (supplied < 0)
		return supplied;

	ret = iio_read_channel_processed(adc_bat->boot_ocv, &boot_mv);
	ocv_mv = ret < 0 ? -1 : z1_battery_boot_ocv_mv(boot_mv, supplied > 0);
	if (ocv_mv < 0) {
		/* Invalid/stale hardware data must not block RTC recovery. */
		initial_mv = batsns_mv;
		source = "batsns";
	} else {
		initial_mv = ocv_mv;
		source = supplied ? "boot-ocv-corrected" : "boot-ocv";
	}

	ocv_soc = 100 - z1_oam_by_voltage(profile, initial_mv, false);
	rtc_soc = gab_z1_read_rtc_soc(adc_bat);
	if (rtc_soc < 0 && rtc_soc != -ENODATA)
		dev_warn_ratelimited(&adc_bat->psy->dev,
				     "Z1 RTC battery state unavailable: %d\n", rtc_soc);
	adc_bat->rtc_soc = rtc_soc;
	seed_soc = z1_battery_seed_soc(ocv_soc, rtc_soc, batsns_mv, supplied > 0,
				    ocv_mv, adc_bat->boot_mode);
	adc_bat->seed_reliable = ocv_mv >= 0 ||
		(z1_battery_rtc_valid(rtc_soc) && seed_soc == rtc_soc);
	if (!z1_oam_init_soc(&adc_bat->oam, profile, initial_mv, seed_soc))
		return -EINVAL;

	dev_info(&adc_bat->psy->dev,
		 "Z1 OAM seed %d%%: %s %d mV -> %d%%, BATSNS %d mV, boot-OCV %d mV, supplied %d, RTC %d, LK mode %d\n",
		 seed_soc, source, initial_mv, ocv_soc, batsns_mv, boot_mv,
		 supplied, rtc_soc, adc_bat->boot_mode);
	*vbat_mv = batsns_mv;
	*online = supplied;
	return 0;
}

static void gab_z1_report_sweep(struct gab *adc_bat, int error, u64 now)
{
	s64 age = adc_bat->oam_has_sample
		? (s64)(now - adc_bat->oam_last_success_s) : -1;

	if (error) {
		if (adc_bat->oam_failed_sweeps < U32_MAX)
			adc_bat->oam_failed_sweeps++;
		if (adc_bat->oam_failed_sweeps == 1 ||
		    error != adc_bat->oam_last_error ||
		    now - adc_bat->oam_last_error_report_s >= Z1_OAM_ERROR_REPORT_SECONDS) {
			dev_warn(&adc_bat->psy->dev,
				 "Z1 OAM sweep failed: error %d, consecutive %u, last-good-age %lld s (-1=none), retained UI %d%%\n",
				 error, adc_bat->oam_failed_sweeps, (long long)age,
				 READ_ONCE(adc_bat->last_capacity));
			adc_bat->oam_last_error_report_s = now;
		}
		adc_bat->oam_last_error = error;
		return;
	}

	if (adc_bat->oam_failed_sweeps)
		dev_info(&adc_bat->psy->dev,
			 "Z1 OAM sweep recovered: failures %u, previous-good-age %lld s (-1=none), UI %d%%\n",
			 adc_bat->oam_failed_sweeps, (long long)age,
			 READ_ONCE(adc_bat->last_capacity));
	adc_bat->oam_failed_sweeps = 0;
	adc_bat->oam_last_error = 0;
	adc_bat->oam_last_success_s = now;
	adc_bat->oam_has_sample = true;
}

static void gab_z1_oam_work(struct work_struct *work)
{
	struct gab *adc_bat = container_of(to_delayed_work(work), struct gab,
					  oam_work);
	u64 now = ktime_get_boottime_seconds();
	u64 elapsed = now - adc_bat->oam_sample_s;
	bool initialized = adc_bat->oam.initialized;
	int capacity, ret, mv, supplied;

	if (READ_ONCE(adc_bat->stopping))
		return;
	adc_bat->oam_sample_s = now;
	if (initialized && elapsed > Z1_OAM_MAX_ELAPSED_S)
		z1_battery_ui_sample_failed(&adc_bat->ui);
	if (!initialized) {
		ret = gab_z1_oam_start(adc_bat, &mv, &supplied);
	} else {
		ret = gab_z1_sample_vbat(adc_bat, Z1_OAM_RUN_SAMPLES, &mv);
		if (!ret) {
			supplied = power_supply_am_i_supplied(adc_bat->psy);
			if (supplied < 0)
				ret = supplied;
		}
		if (!ret && elapsed <= Z1_OAM_MAX_ELAPSED_S)
			z1_oam_update(&adc_bat->oam, &z1_oam_stock_profile, mv, elapsed);
	}

	if (!ret && supplied < 0)
		ret = supplied;
	if (ret) {
		adc_bat->good_samples = 0;
		z1_battery_ui_sample_failed(&adc_bat->ui);
	} else {
		if (adc_bat->good_samples < 3)
			adc_bat->good_samples++;
		{
			bool was_low = adc_bat->ui.low_confirmed;
			bool was_zero = adc_bat->ui.zero_confirmed;

			capacity = z1_battery_ui_update(&adc_bat->ui,
						       100 - adc_bat->oam.d5, mv,
						       supplied > 0);
			if (was_low != adc_bat->ui.low_confirmed ||
			    was_zero != adc_bat->ui.zero_confirmed)
				dev_info(&adc_bat->psy->dev,
					 "Z1 low-voltage state: BATSNS %d mV, low %d, critical %d, UI %d%%, supplied %d\n",
					 mv, adc_bat->ui.low_confirmed,
					 adc_bat->ui.zero_confirmed, capacity, supplied);
		}
		/* Keep the retained estimate until a fresh follow-up sweep. */
		if (initialized)
			gab_z1_save_rtc_soc(adc_bat, capacity, false);
		if (capacity != READ_ONCE(adc_bat->last_capacity)) {
			WRITE_ONCE(adc_bat->last_capacity, capacity);
			power_supply_changed(adc_bat->psy);
		}
	}
	gab_z1_report_sweep(adc_bat, ret, ktime_get_boottime_seconds());

	if (!READ_ONCE(adc_bat->stopping))
		schedule_delayed_work(&adc_bat->oam_work, Z1_OAM_SWEEP_SECONDS * HZ);
}

static void gab_z1_flush(struct gab *adc_bat)
{
	WRITE_ONCE(adc_bat->stopping, true);
	cancel_delayed_work_sync(&adc_bat->oam_work);
	cancel_delayed_work_sync(&adc_bat->bat_work);
	gab_z1_save_rtc_soc(adc_bat, READ_ONCE(adc_bat->last_capacity), true);
}

static int gab_z1_reboot(struct notifier_block *nb, unsigned long event, void *data)
{
	struct gab *adc_bat = container_of(nb, struct gab, reboot_nb);

	gab_z1_flush(adc_bat);
	return NOTIFY_DONE;
}

static void gab_z1_unregister_reboot(void *data)
{
	struct gab *adc_bat = data;

	unregister_reboot_notifier(&adc_bat->reboot_nb);
}

static void gab_shutdown(struct platform_device *pdev)
{
	struct gab *adc_bat = platform_get_drvdata(pdev);

	if (adc_bat->use_oam)
		gab_z1_flush(adc_bat);
	cancel_delayed_work_sync(&adc_bat->bat_work);
}

static int gab_get_property(struct power_supply *psy,
		enum power_supply_property psp, union power_supply_propval *val)
{
	struct gab *adc_bat = to_generic_bat(psy);
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = adc_bat->status;
		return 0;
	case POWER_SUPPLY_PROP_PRESENT:
		/* Battery is always present: the pack is soldered, and the
		 * health HAL (BatteryMonitor) treats a missing present file
		 * as batteryPresent=false. */
		val->intval = 1;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		return gab_read_channel(adc_bat, GAB_VOLTAGE, &val->intval);
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		return gab_read_channel(adc_bat, GAB_CURRENT, &val->intval);
	case POWER_SUPPLY_PROP_POWER_NOW:
		return gab_read_channel(adc_bat, GAB_POWER, &val->intval);
	case POWER_SUPPLY_PROP_TEMP:
		/*
		 * TBC placeholder.  The BAT_TEMP AUXADC channel reports the
		 * raw NTC divider voltage (board-measured 1337 mV); routed
		 * through gab_read_channel it would surface as 1337000 --
		 * microvolts, not the 0.1 degC the power_supply ABI demands,
		 * and it made the Z1 charger's temperature gate reject
		 * charging forever.  No calibrated NTC table exists for this
		 * pack yet (vendor tables belong to other projects), so
		 * report a sane fixed 25.0 degC until the pack is calibrated
		 * on hardware (PLAN_20261102.md P3: two-point measurement).
		 */
		val->intval = 250;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY: {
		int voltage_uv, pct;

		if (adc_bat->use_oam) {
			pct = READ_ONCE(adc_bat->last_capacity);
			if (pct < 0)
				return -ENODATA;
			val->intval = pct;
			return 0;
		}

		if (!adc_bat->has_capacity)
			return -ENODATA;
		ret = gab_read_channel(adc_bat, GAB_VOLTAGE, &voltage_uv);
		if (ret < 0)
			return ret;
		ret = gab_capacity_lookup(adc_bat, voltage_uv, &pct);
		if (ret < 0)
			return ret;
		/* STATUS_FULL only when the table says so (top of range) */
		val->intval = pct;
		return 0;
	}
	default:
		return -EINVAL;
	}
}

static void gab_work(struct work_struct *work)
{
	struct gab *adc_bat;
	struct delayed_work *delayed_work;
	int status;
	int ret;

	delayed_work = to_delayed_work(work);
	adc_bat = container_of(delayed_work, struct gab, bat_work);
	if (READ_ONCE(adc_bat->stopping))
		return;
	status = adc_bat->status;

	ret = power_supply_am_i_supplied(adc_bat->psy);
	if (ret < 0) {
		adc_bat->status = POWER_SUPPLY_STATUS_UNKNOWN;
	} else if (!ret) {
		adc_bat->status = POWER_SUPPLY_STATUS_DISCHARGING;
	} else if (adc_bat->use_oam) {
		struct power_supply *usb = power_supply_get_by_name("usb");
		union power_supply_propval value;

		adc_bat->status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		if (usb) {
			if (!power_supply_get_property(usb, POWER_SUPPLY_PROP_STATUS, &value))
				adc_bat->status = value.intval;
			power_supply_put(usb);
		}
	} else {
		adc_bat->status = gab_charge_finished(adc_bat) ?
			POWER_SUPPLY_STATUS_NOT_CHARGING : POWER_SUPPLY_STATUS_CHARGING;
	}

	if (status != adc_bat->status)
		power_supply_changed(adc_bat->psy);
}

static irqreturn_t gab_charged(int irq, void *dev_id)
{
	struct gab *adc_bat = dev_id;

	if (!READ_ONCE(adc_bat->stopping))
		schedule_delayed_work(&adc_bat->bat_work,
				      msecs_to_jiffies(JITTER_DEFAULT));

	return IRQ_HANDLED;
}

static int gab_init_charged_irq(struct platform_device *pdev, struct gab *adc_bat)
{
	int irq, ret;

	adc_bat->charge_finished = devm_gpiod_get_optional(&pdev->dev, "charged", GPIOD_IN);
	if (IS_ERR(adc_bat->charge_finished))
		return dev_err_probe(&pdev->dev, PTR_ERR(adc_bat->charge_finished),
				     "Failed to get charged GPIO\n");
	if (!adc_bat->charge_finished)
		return 0;

	irq = gpiod_to_irq(adc_bat->charge_finished);
	if (irq < 0)
		return dev_err_probe(&pdev->dev, irq, "Failed to get charged IRQ\n");
	ret = devm_request_any_context_irq(&pdev->dev, irq, gab_charged,
			IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING,
			"battery charged", adc_bat);
	if (ret < 0)
		return dev_err_probe(&pdev->dev, ret, "Failed to register irq\n");
	return 0;
}

static int gab_probe(struct platform_device *pdev)
{
	struct gab *adc_bat;
	struct power_supply_desc *psy_desc;
	struct power_supply_config psy_cfg = {};
	enum power_supply_property *properties;
	int ret = 0;
	int chan;
	int index = ARRAY_SIZE(gab_props);
	bool any = false;

	adc_bat = devm_kzalloc(&pdev->dev, sizeof(*adc_bat), GFP_KERNEL);
	if (!adc_bat)
		return -ENOMEM;

	psy_cfg.fwnode = dev_fwnode(&pdev->dev);
	psy_cfg.drv_data = adc_bat;
	psy_desc = &adc_bat->psy_desc;
	psy_desc->name = dev_name(&pdev->dev);

	/* bootup default values for the battery */
	adc_bat->status = POWER_SUPPLY_STATUS_DISCHARGING;
	psy_desc->type = POWER_SUPPLY_TYPE_BATTERY;
	psy_desc->get_property = gab_get_property;
	psy_desc->external_power_changed = gab_ext_power_changed;

	/*
	 * copying the static properties and allocating extra memory for holding
	 * the extra configurable properties received from platform data.
	 */
	properties = devm_kcalloc(&pdev->dev,
				  ARRAY_SIZE(gab_props) +
				  ARRAY_SIZE(gab_chan_name) + 1,
				  sizeof(*properties),
				  GFP_KERNEL);
	if (!properties)
		return -ENOMEM;

	memcpy(properties, gab_props, sizeof(gab_props));

	/*
	 * getting channel from iio and copying the battery properties
	 * based on the channel supported by consumer device.
	 */
	for (chan = 0; chan < ARRAY_SIZE(gab_chan_name); chan++) {
		adc_bat->channel[chan] = devm_iio_channel_get(&pdev->dev, gab_chan_name[chan]);
		if (IS_ERR(adc_bat->channel[chan])) {
			ret = PTR_ERR(adc_bat->channel[chan]);
			if (ret != -ENODEV)
				return dev_err_probe(&pdev->dev, ret, "Failed to get ADC channel %s\n", gab_chan_name[chan]);
			adc_bat->channel[chan] = NULL;
		} else if (adc_bat->channel[chan]) {
			/* copying properties for supported channels only */
			int index2;

			for (index2 = 0; index2 < index; index2++) {
				if (properties[index2] == gab_dyn_props[chan])
					break;	/* already known */
			}
			if (index2 == index)	/* really new */
				properties[index++] = gab_dyn_props[chan];
			any = true;
		}
	}

	/* none of the channels are supported so let's bail out */
	if (!any)
		return dev_err_probe(&pdev->dev, -ENODEV, "Failed to get any ADC channel\n");

	adc_bat->use_oam = of_device_is_compatible(pdev->dev.of_node,
						  "jbo,z1-adc-battery");
	if (adc_bat->use_oam) {
		struct device_node *chosen;
		u32 mode;

		if (!adc_bat->channel[GAB_VOLTAGE])
			return dev_err_probe(&pdev->dev, -ENODEV,
					     "Z1 OAM requires a voltage channel\n");
		adc_bat->boot_ocv = devm_iio_channel_get(&pdev->dev, "boot-ocv");
		if (IS_ERR(adc_bat->boot_ocv))
			return dev_err_probe(&pdev->dev, PTR_ERR(adc_bat->boot_ocv),
					     "Failed to get Z1 boot-OCV channel\n");
		if (of_property_match_string(pdev->dev.of_node, "nvmem-cell-names",
					     "rtc-fg") >= 0) {
			adc_bat->rtc_fg = devm_nvmem_cell_get(&pdev->dev, "rtc-fg");
			if (IS_ERR(adc_bat->rtc_fg))
				return dev_err_probe(&pdev->dev, PTR_ERR(adc_bat->rtc_fg),
						     "Failed to get Z1 RTC battery cell\n");
		}
		chosen = of_find_node_by_path("/chosen");

		adc_bat->boot_mode = -1;
		if (!of_property_read_u32(chosen, "mediatek,boot-mode", &mode))
			adc_bat->boot_mode = mode;
		of_node_put(chosen);
		adc_bat->last_capacity = -1;
		properties[index++] = POWER_SUPPLY_PROP_CAPACITY;
	} else {
		/*
		 * Z1 extension: optional voltage-capacity-table from DT.
		 * Pairs of (microvolts, percent), voltage descending, e.g.
		 *   voltage-capacity-table = <4200000 100 4000000 80 ... 3300000 0>;
		 */
		struct device_node *np = pdev->dev.of_node;
		int n = of_property_count_u32_elems(np, "voltage-capacity-table");

		if (n > 0 && !(n & 1) && n / 2 <= 32) {
			int pairs = n / 2;
			u32 *buf = devm_kcalloc(&pdev->dev, n, sizeof(*buf), GFP_KERNEL);
			u32 *vv, *pp;
			int i, descending = 1;

			if (!buf)
				return -ENOMEM;
			if (of_property_read_u32_array(np, "voltage-capacity-table", buf, n)) {
				devm_kfree(&pdev->dev, buf);
			} else {
				vv = devm_kcalloc(&pdev->dev, pairs, sizeof(*vv), GFP_KERNEL);
				pp = devm_kcalloc(&pdev->dev, pairs, sizeof(*pp), GFP_KERNEL);
				if (!vv || !pp)
					return -ENOMEM;
				for (i = 0; i < pairs; i++) {
					vv[i] = buf[2 * i];
					pp[i] = buf[2 * i + 1];
				}
				for (i = 1; i < pairs; i++) {
					if (vv[i] >= vv[i - 1])
						descending = 0;
				}
				if (descending && pp[0] <= 100 && pp[pairs - 1] <= 100) {
					adc_bat->cap_volt = vv;
					adc_bat->cap_pct = pp;
					adc_bat->cap_n = pairs;
					adc_bat->has_capacity = true;
					properties[index++] = POWER_SUPPLY_PROP_CAPACITY;
				} else {
					dev_warn(&pdev->dev, "voltage-capacity-table malformed, ignoring\n");
				}
			}
		}
	}

	/*
	 * Total number of properties is equal to static properties
	 * plus the dynamic properties.Some properties may not be set
	 * as come channels may be not be supported by the device.So
	 * we need to take care of that.
	 */
	psy_desc->properties = properties;
	psy_desc->num_properties = index;

	adc_bat->psy = devm_power_supply_register(&pdev->dev, psy_desc, &psy_cfg);
	if (IS_ERR(adc_bat->psy))
		return dev_err_probe(&pdev->dev, PTR_ERR(adc_bat->psy), "Failed to register power-supply device\n");

	ret = devm_delayed_work_autocancel(&pdev->dev, &adc_bat->bat_work, gab_work);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "Failed to register delayed work\n");

	if (adc_bat->use_oam) {
		ret = devm_delayed_work_autocancel(&pdev->dev, &adc_bat->oam_work,
						 gab_z1_oam_work);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "Failed to register Z1 OAM delayed work\n");
	}

	ret = gab_init_charged_irq(pdev, adc_bat);
	if (ret)
		return ret;

	if (adc_bat->use_oam) {
		adc_bat->reboot_nb.notifier_call = gab_z1_reboot;
		ret = register_reboot_notifier(&adc_bat->reboot_nb);
		if (ret)
			return ret;
		ret = devm_add_action_or_reset(&pdev->dev, gab_z1_unregister_reboot, adc_bat);
		if (ret)
			return ret;
	}

	platform_set_drvdata(pdev, adc_bat);
	WRITE_ONCE(adc_bat->work_ready, true);

	/* Schedule timer to check current status */
	schedule_delayed_work(&adc_bat->bat_work,
			msecs_to_jiffies(0));
	if (adc_bat->use_oam)
		schedule_delayed_work(&adc_bat->oam_work, 0);
	return 0;
}

static int __maybe_unused gab_suspend(struct device *dev)
{
	struct gab *adc_bat = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&adc_bat->bat_work);
	if (adc_bat->use_oam) {
		cancel_delayed_work_sync(&adc_bat->oam_work);
		z1_battery_ui_sample_failed(&adc_bat->ui);
	}
	adc_bat->status = POWER_SUPPLY_STATUS_UNKNOWN;
	return 0;
}

static int __maybe_unused gab_resume(struct device *dev)
{
	struct gab *adc_bat = dev_get_drvdata(dev);

	if (READ_ONCE(adc_bat->stopping))
		return 0;

	/* Schedule timer to check current status */
	schedule_delayed_work(&adc_bat->bat_work,
			      msecs_to_jiffies(JITTER_DEFAULT));
	if (adc_bat->use_oam) {
		adc_bat->oam_sample_s = ktime_get_boottime_seconds();
		schedule_delayed_work(&adc_bat->oam_work, Z1_OAM_SWEEP_SECONDS * HZ);
	}

	return 0;
}

static SIMPLE_DEV_PM_OPS(gab_pm_ops, gab_suspend, gab_resume);

static const struct of_device_id gab_match[] = {
	{ .compatible = "jbo,z1-adc-battery" },
	{ .compatible = "adc-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, gab_match);

static struct platform_driver gab_driver = {
	.driver		= {
		.name	= "generic-adc-battery",
		.pm	= &gab_pm_ops,
		.of_match_table = gab_match,
	},
	.probe		= gab_probe,
	.shutdown	= gab_shutdown,
	.remove		= gab_shutdown,
};
module_platform_driver(gab_driver);

MODULE_AUTHOR("anish kumar <yesanishhere@gmail.com>");
MODULE_DESCRIPTION("generic battery driver using IIO");
MODULE_LICENSE("GPL");
