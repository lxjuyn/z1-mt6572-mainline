/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef Z1_BATTERY_UI_H
#define Z1_BATTERY_UI_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

#define Z1_UI_VBAT_SAMPLES	30
#define Z1_UI_LOW_MV		3450
#define Z1_UI_ZERO_MV		3400
#define Z1_UI_DOWN_HOLD_SWEEPS	6
#define Z1_UI_LOW_CONFIRM_SWEEPS	3

struct z1_battery_ui {
	int samples[Z1_UI_VBAT_SAMPLES];
	unsigned int index;
	int sum;
	int capacity;
	unsigned int down_sweeps;
	unsigned int sample_count;
};

/* Call once per successful battery sweep with the terminal voltage. */
static inline int z1_battery_ui_update(struct z1_battery_ui *ui, int raw_soc,
				       int vbat_mv, bool supplied)
{
	int average_mv;

	if (!ui->sample_count)
		ui->capacity = raw_soc;

	/* Average actual observations, not thirty copies of a boot transient. */
	if (ui->sample_count < Z1_UI_VBAT_SAMPLES)
		ui->sample_count++;
	else
		ui->sum -= ui->samples[ui->index];
	ui->sum += vbat_mv;
	ui->samples[ui->index] = vbat_mv;
	if (++ui->index == Z1_UI_VBAT_SAMPLES)
		ui->index = 0;
	average_mv = ui->sum / ui->sample_count;

	/* Confirm sustained low voltage without a five-minute startup blind spot. */
	if (ui->sample_count >= Z1_UI_LOW_CONFIRM_SWEEPS &&
	    average_mv <= Z1_UI_LOW_MV) {
		if (ui->capacity > 1 ||
		    (ui->capacity == 1 && average_mv <= Z1_UI_ZERO_MV))
			ui->capacity--;
		return ui->capacity;
	}

	/* Cable presence alone does not establish charge termination. */
	(void)supplied;

	if (ui->capacity > raw_soc && ui->capacity > 1) {
		if (ui->down_sweeps == Z1_UI_DOWN_HOLD_SWEEPS) {
			ui->capacity--;
			ui->down_sweeps = 0;
		} else {
			ui->down_sweeps++;
		}
	} else {
		ui->capacity = raw_soc > 0 ? raw_soc : 1;
		ui->down_sweeps = 0;
	}

	return ui->capacity;
}

#endif
