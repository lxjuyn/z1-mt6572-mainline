/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef Z1_SOC_RECOVERY_H
#define Z1_SOC_RECOVERY_H

#include "z1_battery_profile.h"
#include "z1_battery_ui.h"

/* Accumulate actual sleep only, not awake time between short s2idle
 * sessions. Require distinct quiet windows if ADC8 has not changed.
 */
struct z1_sleep_gauge {
	unsigned int seconds, window;
	int last_latch, previous_mv;
};

static inline int z1_sleep_anchor(struct z1_sleep_gauge *g, unsigned int seconds,
				   int latch, int mv, int spread, bool online)
{
	int ref = 0, previous = g->previous_mv;

	if (online || mv < 3400 || mv > 4300) {
		*g = (struct z1_sleep_gauge){ .last_latch = latch };
		return 0;
	}
	if (!seconds)
		return 0;
	g->seconds += seconds;
	g->window += seconds;
	if (g->seconds >= 3600 && g->last_latch > 0 && latch != g->last_latch &&
	    latch >= mv && latch <= mv + 90 && latch <= 4350 && spread <= 30)
		ref = latch;
	g->last_latch = latch;
	if (!ref && g->window >= 300) {
		g->window = 0;
		g->previous_mv = spread <= 30 ? mv : 0;
		if (g->seconds >= 3600 && g->previous_mv && previous &&
		    mv >= previous - 30 && mv <= previous + 30)
			ref = (mv > previous ? mv : previous) + 40;
	}
	if (ref)
		*g = (struct z1_sleep_gauge){ .last_latch = latch };
	return ref;
}

struct z1_soc_check {
	int boot_mv, lo, hi, count;
	bool smoothing;
	unsigned int recovered;
};

/* A boot latch can be stale. Use it only to corroborate a persistent
 * discrepancy, and use the lower voltage for upward corrections. A downward
 * correction needs a close match to the boot latch to reject load sag.
 */
static inline int z1_check_offline(struct z1_soc_check *c, int mv, int ui)
{
	int ref;

	if (!c->boot_mv || mv < 3630 || mv > 4200 ||
	    mv > c->boot_mv + 60 || mv < c->boot_mv - 200) {
		c->count = 0;
		return 0;
	}
	if (!c->count || mv < c->hi - 50 || mv > c->lo + 50) {
		c->lo = c->hi = mv;
		c->count = 1;
		return 0;
	}
	if (mv < c->lo)
		c->lo = mv;
	if (mv > c->hi)
		c->hi = mv;
	if (++c->count < 4)
		return 0;
	ref = c->boot_mv < c->lo ? c->boot_mv : c->lo;
	c->count = 0;
	if (100 - z1_oam_by_voltage(&z1_oam_stock_profile, ref, false) < ui + 8) {
		if (c->lo < c->boot_mv - 60 ||
		    100 - z1_oam_by_voltage(&z1_oam_stock_profile, c->boot_mv, false) > ui - 20)
			return 0;
		ref = c->boot_mv;
	}
	c->boot_mv = 0;
	return ref;
}

/* Only a validated reseed may override the directional UI lock. A weak
 * terminal reading always wins. RTC receives the displayed step, not target.
 */
static inline int z1_step_soc(struct z1_soc_check *c, struct z1_battery_ui *ui,
			      int raw, int mv, bool online)
{
	int next, delta;

	/* Let an empty seed recover one point below 3600 mV only after
	 * four fresh sweeps. Preserve critical and zero OAM readings. */
	if (ui->initialized && !ui->capacity && online && raw > 0 &&
	    mv >= 3500 && mv < 3600 && !ui->low_confirmed &&
	    !ui->recovery_limited && !c->smoothing) {
		if (++c->recovered >= 4) {
			c->recovered = 0;
			return z1_battery_ui_update(ui, 1, mv, true);
		}
	} else {
		c->recovered = 0;
	}

	/* A sweep error or suspend may interrupt a previous ramp. */
	if (!c->smoothing) {
		if (ui->initialized && online && raw > ui->capacity)
			raw = mv < 3600 ? ui->capacity :
				(raw > ui->capacity + 2 ? ui->capacity + 2 : raw);
		return z1_battery_ui_update(ui, raw, mv, online);
	}
	if (mv < 3600 || ui->low_confirmed || ui->recovery_limited) {
		c->smoothing = false;
		if (raw > ui->capacity && mv < 3600)
			raw = ui->capacity;
		return z1_battery_ui_update(ui, raw, mv, online);
	}
	if (!online && raw > ui->capacity) {
		int bound = 100 - z1_oam_by_voltage(&z1_oam_stock_profile, mv, false);

		if (bound < raw)
			raw = bound > ui->capacity ? bound : ui->capacity;
	}
	delta = raw - ui->capacity;
	next = ui->capacity + (delta > 2 ? 2 : delta < -2 ? -2 : delta);
	c->smoothing = next != raw;
	ui->capacity = next;
	ui->down_sweeps = 0;
	return z1_battery_ui_update(ui, next, mv, online);
}

/* A cable with no confirmed charge must not advance an old upward ramp.
 * Keep physical presence separate for sleep and unplug reconciliation.
 */
static inline int z1_supply_step(struct z1_soc_check *check,
				 struct z1_battery_ui *ui, int raw, int mv,
				 bool online, bool charge_ok)
{
	if (online && !charge_ok && ui->initialized) {
		check->smoothing = false;
		check->recovered = 0;
		if (raw > ui->capacity)
			raw = ui->capacity;
	}
	return z1_step_soc(check, ui, raw, mv, online && charge_ok);
}
#endif
