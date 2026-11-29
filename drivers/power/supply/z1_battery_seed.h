/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef Z1_BATTERY_SEED_H
#define Z1_BATTERY_SEED_H

#include "z1_battery_ui.h"

#define Z1_BOOT_OCV_CHARGER_OFFSET_MV 200

/* ADC8 is a 15-bit PCHR wakeup latch, not a live terminal sample.
 * Apply the stock charger offset once. Never compare SOC against a loaded
 * BATSNS to reject this latch: hundreds of mV of boot sag are possible.
 */
static inline int z1_battery_boot_ocv_mv(int raw_mv, bool supplied)
{
	int mv = raw_mv - (supplied ? Z1_BOOT_OCV_CHARGER_OFFSET_MV : 0);

	if (raw_mv < 2500 || raw_mv > 4450 || mv < 3000 || mv > 4350)
		return -1;
	return mv;
}

static inline bool z1_battery_rtc_valid(int soc)
{
	/* Zero is also the RTC power-loss/cleared value. Preserve stock ABI. */
	return soc >= 1 && soc <= 100;
}

/*
 * LK 0 means NORMAL, 8/9 mean KPOC, not warm/cold reset causes. All can
 * follow charging or a reset with a stale ADC8 latch. Retain continuity on
 * these paths without interpreting charging boost or boot sag as replacement.
 * On other/unknown paths only reject RTC using two agreeing voltage readings
 * with no external supply. A single terminal sample is never sufficient.
 * A replacement during NORMAL boot cannot be identified reliably with these
 * signals; do not pretend boot-mode is a battery-removal indicator.
 */
static inline int z1_battery_seed_soc(int voltage_soc, int rtc_soc,
				      int batsns_mv, bool supplied,
				      int ocv_mv, int boot_mode)
{
	int delta = voltage_soc - rtc_soc;
	int voltage_delta = batsns_mv - ocv_mv;

	if (!z1_battery_rtc_valid(rtc_soc))
		return voltage_soc;
	if (boot_mode == 0 || boot_mode == 8 || boot_mode == 9)
		return rtc_soc;
	if (!supplied && ocv_mv >= 3000 && ocv_mv <= 4350 &&
	    voltage_delta >= -100 && voltage_delta <= 100 &&
	    (delta > 40 || delta < -40))
		return voltage_soc;
	return rtc_soc;
}

/* Save the smoothed, already published estimate; never sample ADC on reboot. */
static inline int z1_battery_persist_soc(int ui_soc, bool reliable)
{
	if (!reliable || ui_soc < 0 || ui_soc > 100)
		return -1;
	return ui_soc ? ui_soc : 1;
}

#endif
