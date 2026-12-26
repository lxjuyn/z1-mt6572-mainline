/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef Z1_BATTERY_UI_H
#define Z1_BATTERY_UI_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

#define Z1_UI_LOW_MV		3450
#define Z1_UI_ZERO_MV		3400
#define Z1_UI_DOWN_HOLD_SWEEPS	6
#define Z1_UI_LOW_CONFIRM_SWEEPS	4 /* 4 observations span >=30s at 10s */

struct z1_battery_ui {
	int capacity;
	unsigned int down_sweeps;
	unsigned int supplied_sweeps;
	int supplied_target;
	bool initialized;
	unsigned int low_sweeps, zero_sweeps, recovery_sweeps;
	bool low_confirmed, zero_confirmed, recovery_limited;
};

/* A failed sweep breaks confirmation, but cannot establish recovery. */
static inline void z1_battery_ui_sample_failed(struct z1_battery_ui *ui)
{
	ui->supplied_sweeps = 0;
	ui->low_sweeps = ui->zero_sweeps = ui->recovery_sweeps = 0;
}

/* Call once per successful battery sweep with the terminal voltage. */
static inline int z1_battery_ui_update(struct z1_battery_ui *ui, int raw_soc,
				       int vbat_mv, bool supplied)
{

	if (!ui->initialized) {
		ui->capacity = raw_soc;
		ui->initialized = true;
	}

	/* A plugged-in device may still be discharging. Only release a
	 * stale high UI after five minutes at the same lower OAM target.
	 * A changing estimate, failed sweep or cable transition restarts
	 * the wait. Keep the existing independent low-voltage path.
	 */
	if (!supplied || vbat_mv <= Z1_UI_LOW_MV || ui->low_confirmed ||
	    ui->recovery_limited || raw_soc >= ui->capacity ||
	    raw_soc != ui->supplied_target) {
		ui->supplied_sweeps = 0;
		ui->supplied_target = raw_soc;
	}

	/*
	 * A high/stale OCV or retained estimate must not hide sustained low
	 * terminal voltage for minutes. Confirm consecutive fresh observations rather
	 * than waiting for a five-minute moving average. Keep the 0/1 boundary explicit:
	 * low is 1%, critically low is 0%, irrespective of the initial seed.
	 */
	if (vbat_mv <= Z1_UI_LOW_MV) {
		ui->recovery_sweeps = 0;
		if (ui->low_sweeps < Z1_UI_LOW_CONFIRM_SWEEPS)
			ui->low_sweeps++;
		if (ui->low_sweeps == Z1_UI_LOW_CONFIRM_SWEEPS)
			ui->low_confirmed = ui->recovery_limited = true;
	} else {
		ui->low_sweeps = 0;
		if (ui->recovery_sweeps < Z1_UI_LOW_CONFIRM_SWEEPS)
			ui->recovery_sweeps++;
		if (ui->recovery_sweeps == Z1_UI_LOW_CONFIRM_SWEEPS)
			ui->low_confirmed = ui->zero_confirmed = false;
	}
	if (vbat_mv <= Z1_UI_ZERO_MV) {
		if (ui->zero_sweeps < Z1_UI_LOW_CONFIRM_SWEEPS)
			ui->zero_sweeps++;
		if (ui->zero_sweeps == Z1_UI_LOW_CONFIRM_SWEEPS)
			ui->zero_confirmed = true;
	} else {
		ui->zero_sweeps = 0;
	}
	if (ui->low_confirmed) {
		int ceiling = ui->zero_confirmed ? 0 : 1;

		if (ui->capacity > ceiling)
			ui->capacity = ceiling;
		ui->down_sweeps = 0;
		return ui->capacity;
	}

	/* A recovered terminal voltage must not restore an uncorrected high
	 * OAM seed in one jump. Release the low indication gradually, using
	 * the same hold interval as ordinary downward smoothing.
	 */
	if (ui->recovery_limited && ui->capacity < raw_soc) {
		if (++ui->down_sweeps >= Z1_UI_DOWN_HOLD_SWEEPS) {
			ui->capacity++;
			ui->down_sweeps = 0;
		}
		return ui->capacity;
	}
	if (ui->recovery_limited && ui->capacity == raw_soc) {
		ui->recovery_limited = false;
		return ui->capacity;
	}
	ui->recovery_limited = false;

	/*
	 * Monotonic SOC lock against charger/load interference:
	 * - While supplied, ignore short-lived decreases.
	 * - While discharging (!supplied), never jump displayed UI % upward.
	 */
	if (ui->capacity > raw_soc && ui->capacity > 1) {
		if (supplied) {
			if (vbat_mv > Z1_UI_LOW_MV && ++ui->supplied_sweeps >= 31) {
				ui->capacity--;
				ui->supplied_sweeps = 0;
			}
			ui->down_sweeps = 0;
		} else if (ui->down_sweeps == Z1_UI_DOWN_HOLD_SWEEPS) {
			ui->capacity--;
			ui->down_sweeps = 0;
		} else {
			ui->down_sweeps++;
		}
	} else if (raw_soc > ui->capacity) {
		if (supplied) {
			ui->capacity = raw_soc > 0 ? raw_soc : 1;
		}
		ui->down_sweeps = 0;
	} else {
		ui->down_sweeps = 0;
	}

	return ui->capacity;
}

#endif
