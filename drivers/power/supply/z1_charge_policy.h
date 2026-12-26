#ifndef Z1_CHARGE_POLICY_H
#define Z1_CHARGE_POLICY_H

enum z1_mode {
	Z1_PROTECT,
	Z1_LONGEVITY,
	Z1_STORAGE,
	Z1_FULL,
	Z1_DUMMY,
};

struct z1_profile {
	const char *name;
	int target_mv;
	int cv_code;
	int restart_mv;
};

static const struct z1_profile z1_profiles[] = {
	[Z1_PROTECT] = { "protect", 4150, 28, 3950 },
	[Z1_LONGEVITY] = { "longevity", 4050, 24, 3900 },
	[Z1_STORAGE] = { "storage", 3850, 21, 3800 },
	[Z1_FULL] = { "full", 4175, 30, 4050 },
	[Z1_DUMMY] = { "dummy", 0, 0, 0 },
};

enum z1_decision {
	Z1_IDLE,
	Z1_CHARGE,
	Z1_RELAX,
	Z1_UNVERIFIED,
	Z1_SENSOR_ERROR,
	Z1_COLD,
	Z1_HOT,
	Z1_LOW_INPUT,
	Z1_HOLD,
	Z1_COMPLETE,
	Z1_OVERVOLTAGE,
	Z1_UNDERVOLTAGE,
	Z1_OVERCURRENT,
	Z1_TIMEOUT,
};

enum z1_esr_grade {
	Z1_ESR_UNKNOWN = 0,
	Z1_ESR_GOOD = 1,
	Z1_ESR_AGED = 2,
	Z1_ESR_CRITICAL = 3,
};

/* Stock 20 samples, discard two at each end. Collect across existing
 * watchdog polls instead of issuing a long burst of ADC conversions.
 * Only the estimator consumes this window. The safety checks stay live.
 */
struct z1_window {
	int bat[20], sense[20];
	unsigned int n, pos;
	u64 last_ms;
};

static inline int z1_trim20(const int *v, int *spread)
{
	int a[20], i, j, sum = 0;

	for (i = 0; i < 20; i++) {
		for (j = i; j && a[j - 1] > v[i]; j--)
			a[j] = a[j - 1];
		a[j] = v[i];
	}
	for (i = 2; i < 18; i++)
		sum += a[i];
	*spread = a[17] - a[2];
	return sum / 16;
}

struct z1_sample {
	int avg_mv, avg_ma;
	bool quiet, off_quiet;
	int batsns_mv;
	int isense_mv;
	int vcdt_mv;
	int baton_mv;
	int bat_temp_mv;
	int temp_decic;
	int pmic_mc;
	int cpu_mc;
	bool two_wire_fallback;
	bool valid;
};

/* Only the software pause can expire. Never clear a PMIC fault. */
#define Z1_FAULT_OC_PAUSE (1U << 4)

struct z1_oc_pause {
	bool candidate, retried;
	u64 since, last;
	int anchor_mv;
};

/* All three pairs must be valid. Only a disagreement on a positive
 * excursion can qualify. A consistent or reversed trip stays stopped.
 */
static inline bool z1_oc_disputed(const int *bat, const int *sense)
{
	int k, above = 0;

	for (k = 0; k < 3; k++) {
		if (bat[k] < 3200 || bat[k] >= 4150 ||
		    sense[k] < bat[k] || sense[k] >= 4200)
			return false;
		above += sense[k] - bat[k] > 140;
	}
	return above > 0 && above < 3;
}

/* Require continuous observations, not just elapsed suspend time.
 * Off-state agreement is a prerequisite, not proof of a false trip.
 */
static inline bool z1_oc_quiet(struct z1_oc_pause *oc,
			       const struct z1_sample *s, u64 now)
{
	if (!oc->candidate || oc->retried || !s->valid || !s->off_quiet ||
	    s->two_wire_fallback || s->batsns_mv < 3400 || s->batsns_mv >= 4050 ||
	    s->vcdt_mv < 490 || s->vcdt_mv >= 600 ||
	    s->temp_decic <= 120 || s->temp_decic >= 350 ||
	    s->pmic_mc <= 0 || s->pmic_mc >= 48000 ||
	    s->cpu_mc <= 0 || s->cpu_mc >= 55000) {
		oc->since = 0;
		return false;
	}
	if (!oc->since || now - oc->last > 1000 ||
	    s->batsns_mv - oc->anchor_mv > 20 || oc->anchor_mv - s->batsns_mv > 20) {
		oc->since = now;
		oc->anchor_mv = s->batsns_mv;
	}
	oc->last = now;
	return now - oc->since >= 30000;
}

static inline void z1_collect(struct z1_window *w, struct z1_sample *s,
			      const int *b, const int *i, bool charging, u64 now)
{
	int k, db, di, sense;

	s->quiet = false;
	s->off_quiet = false;
	s->avg_mv = s->avg_ma = 0;
	if (!charging || !s->valid || now - w->last_ms > 1500)
		w->n = w->pos = 0;
	if (!s->valid)
		return;
	for (k = 0; k < 3; k++) {
		if (b[k] < 2500 || b[k] > 4450 || i[k] < 2500 || i[k] > 4500 ||
		    i[k] - b[k] > 140 || i[k] - b[k] < -140) {
			w->n = w->pos = 0;
			return;
		}
		if (!charging) {
			if (i[k] - b[k] > 5 || b[k] - i[k] > 5 ||
			    b[k] - s->batsns_mv > 20 || s->batsns_mv - b[k] > 20)
				return;
			continue;
		}
		w->bat[w->pos] = b[k];
		w->sense[w->pos] = i[k];
		w->pos = (w->pos + 1) % 20;
		if (w->n < 20)
			w->n++;
	}
	if (!charging) {
		s->off_quiet = true;
		return;
	}
	w->last_ms = now;
	if (w->n != 20)
		return;
	s->avg_mv = z1_trim20(w->bat, &db);
	sense = z1_trim20(w->sense, &di);
	s->avg_ma = (sense - s->avg_mv) * 5;
	s->quiet = db <= 40 && di <= 40 &&
		s->avg_mv - s->batsns_mv <= 25 && s->batsns_mv - s->avg_mv <= 25;
}

struct z1_session {
	int ir_min, ir_max, ir_peak, ir_sum, ir_count, confirmed_ir;
	int filtered_on_mv, filtered_on_ma;
	bool quiet_on;
	u64 last_ms;
	u64 charge_ms;
	u64 cv_ms;
	u64 eoc_start;
	u64 restart_start;
	u64 cc_active_ms;
	u64 relax_start;
	int sum_ma;
	int samples;
	int average_ma;
	int relax_on_mv;
	int relax_on_ma;
	int dc_ir_mohm;
	int cs_code;
	unsigned int cs_low_count;
	unsigned int cs_high_count;
	enum z1_esr_grade esr_grade;
	bool in_cv;
	bool relaxing;
	bool initial_relax_done;
	bool hold;
	bool restarting;
	bool full;
	bool hot;
	bool cold;
	u8 oc_streak;
	u8 hold_streak;
};

static int z1_ntc_decic(int mv)
{
	static const int ntc[] = {
		68237, 53650, 42506, 33892, 27219, 22021, 17926, 14674,
		12081, 10000, 8315, 6948, 5834, 4917, 4161, 3535, 3014,
	};
	int parallel, ohms, index;

	if (mv <= 0 || mv >= 1800)
		return INT_MIN;
	parallel = 16900 * mv / (1800 - mv);
	if (parallel >= 27000)
		return INT_MIN;
	ohms = parallel * 27000 / (27000 - parallel);
	if (ohms > ntc[0] || ohms < ntc[16])
		return INT_MIN;
	for (index = 1; index <= 16; index++) {
		if (ohms >= ntc[index])
			return -200 + 50 * (index - 1) +
				50 * (ntc[index - 1] - ohms) /
				(ntc[index - 1] - ntc[index]);
	}
	return INT_MIN;
}

static void z1_reset_eoc(struct z1_session *session)
{
	session->samples = 0;
	session->sum_ma = 0;
	session->eoc_start = 0;
	session->restart_start = 0;
	session->restarting = false;
}

static void z1_effective_limits(const struct z1_session *session,
				const struct z1_sample *sample,
				enum z1_mode mode, int *target_mv, int *cv_code)
{
	const struct z1_profile *profile = &z1_profiles[mode];
	int mv = profile->target_mv;
	int code = profile->cv_code;

	if (mode == Z1_DUMMY) {
		*target_mv = 0;
		*cv_code = 0;
		return;
	}
	if ((session->esr_grade == Z1_ESR_CRITICAL ||
	     sample->temp_decic <= 120 || sample->temp_decic >= 350) &&
	    mv > 4050) {
		mv = 4050;
		code = 24;
	} else if ((session->esr_grade == Z1_ESR_AGED ||
		    sample->two_wire_fallback) && mv > 4100) {
		mv = 4100;
		code = 25;
	}
	*target_mv = mv;
	*cv_code = code;
}

static int z1_effective_cs_code(const struct z1_session *session)
{
	if (session->cs_code < 10 || session->cs_code > 15)
		return 12; /* 450 mA default (matches stock USB 500 mA) */
	return session->cs_code;
}

static void z1_update_dynamic_cs(struct z1_session *session,
				 const struct z1_sample *sample,
				 enum z1_mode mode, bool charging,
				 int current_ma, int target_mv)
{
	int cur = z1_effective_cs_code(session);

	if (mode == Z1_DUMMY || Z1_LONGEVITY == mode || mode == Z1_STORAGE ||
	    sample->batsns_mv < 3150 ||
	    (target_mv > 0 && sample->batsns_mv >= target_mv - 60) ||
	    sample->temp_decic <= 120 || sample->temp_decic >= 350 ||
	    sample->pmic_mc >= 48000 || sample->cpu_mc >= 55000 ||
	    sample->vcdt_mv < 490) {
		session->cs_code = 14; /* 200 mA */
		session->cs_low_count = 0;
		session->cs_high_count = 0;
		return;
	}
	if (!charging) {
		if (session->cs_code < 10 || session->cs_code > 14)
			session->cs_code = 12;
		session->cs_low_count = 0;
		session->cs_high_count = 0;
		return;
	}
	if (sample->two_wire_fallback) {
		if (current_ma > 150 && cur < 14) {
			cur++;
		} else if (current_ma < -100 && cur > 10) {
			cur = cur >= 12 ? cur - 2 : 10;
		} else if (current_ma < 0 && cur > 10) {
			cur--;
		}
		session->cs_low_count = 0;
		session->cs_high_count = 0;
		session->cs_code = cur;
		return;
	}
	if (sample->vcdt_mv < 500 && cur < 12) {
		cur = 12;
		session->cs_low_count = 0;
		session->cs_high_count = 0;
	} else if (current_ma > 620 && cur < 12) {
		cur++;
		session->cs_low_count = 0;
		session->cs_high_count = 0;
	} else if (current_ma > 500 && cur < 12) {
		session->cs_low_count = 0;
		if (++session->cs_high_count >= 3) {
			cur++;
			session->cs_high_count = 0;
		}
	} else if (current_ma < -100 && cur > 10 && sample->vcdt_mv >= 500 &&
		   !(target_mv > 0 && sample->batsns_mv >= target_mv - 200)) {
		cur = cur >= 12 ? cur - 2 : 10;
		session->cs_low_count = 0;
		session->cs_high_count = 0;
	} else if (current_ma < 0 && cur > 10 && sample->vcdt_mv >= 500 &&
		   !(target_mv > 0 && sample->batsns_mv >= target_mv - 200)) {
		cur--;
		session->cs_low_count = 0;
		session->cs_high_count = 0;
	} else if (current_ma < 350 && cur > 10 && sample->vcdt_mv >= 500 &&
		   !(target_mv > 0 && sample->batsns_mv >= target_mv - 200)) {
		session->cs_high_count = 0;
		if (++session->cs_low_count >= 3) {
			cur--;
			session->cs_low_count = 0;
		}
	} else {
		session->cs_low_count = 0;
		session->cs_high_count = 0;
	}
	session->cs_code = cur;
}

/* A single large step can restrict power immediately. It cannot authorize
 * boost or change gauge compensation. Require three independent, consistent
 * transitions for that. No extra charge interruptions are requested.
 */
static void z1_update_dc_ir(struct z1_session *s, const struct z1_sample *off,
			    int off_ma, u64 now)
{
	int dv = s->relax_on_mv - off->batsns_mv;
	int di = s->relax_on_ma - off_ma;
	int ir = dv > 0 && di >= 150 ? dv * 1000 / di : 0;

	if (ir >= 10) {
		s->dc_ir_mohm = ir;
		if (ir > 550)
			s->esr_grade = Z1_ESR_CRITICAL;
		else if (ir > 320 && s->esr_grade != Z1_ESR_CRITICAL)
			s->esr_grade = Z1_ESR_AGED;
	}
	if (!s->quiet_on || !off->off_quiet || off->two_wire_fallback ||
	    now - s->relax_start > 2000 || ir < 10 || ir > 2500)
		goto reject;
	dv = s->filtered_on_mv - off->batsns_mv;
	di = s->filtered_on_ma - off_ma;
	if (dv <= 0 || di < 150 || di > 350)
		goto reject;
	ir = dv * 1000 / di;
	if (ir < 10 || ir > 2500 || ir - s->dc_ir_mohm > 150 ||
	    s->dc_ir_mohm - ir > 150)
		goto reject;
	if ((s->confirmed_ir && (ir > s->confirmed_ir + 150 ||
				 ir < s->confirmed_ir - 150)) ||
	    (s->ir_count && (ir > s->ir_min + 150 || ir < s->ir_max - 150))) {
		s->confirmed_ir = s->ir_count = 0;
		if (s->esr_grade == Z1_ESR_GOOD)
			s->esr_grade = Z1_ESR_UNKNOWN;
	}
	if (!s->ir_count) {
		s->ir_peak = 0;
		s->ir_min = s->ir_max = ir;
		s->ir_count = s->ir_sum = 0;
	}
	if (ir < s->ir_min)
		s->ir_min = ir;
	if (ir > s->ir_max)
		s->ir_max = ir;
	if (s->dc_ir_mohm > s->ir_peak)
		s->ir_peak = s->dc_ir_mohm;
	s->ir_sum += ir;
	if (++s->ir_count < 3)
		return;
	s->confirmed_ir = s->ir_sum - s->ir_max - s->ir_min;
	if (s->ir_max > 550 || s->ir_peak > 550)
		s->esr_grade = Z1_ESR_CRITICAL;
	else if (s->ir_max > 320 || s->ir_peak > 320)
		s->esr_grade = Z1_ESR_AGED;
	else
		s->esr_grade = Z1_ESR_GOOD;
	s->ir_count = 0;
	return;
reject:
	s->ir_count = s->confirmed_ir = 0;
	if (s->esr_grade == Z1_ESR_GOOD)
		s->esr_grade = Z1_ESR_UNKNOWN;
}

static enum z1_decision z1_policy_step(struct z1_session *session,
				    const struct z1_sample *sample,
				    enum z1_mode mode, bool calibrated,
				    bool charging, u64 now)
{
	const struct z1_profile *profile = &z1_profiles[mode];
	u64 elapsed = now - session->last_ms;
	int mv = sample->batsns_mv;
	int target_mv, cv_code, current_ma;

	session->last_ms = now;
	if (charging) {
		session->charge_ms += elapsed;
		if (session->in_cv)
			session->cv_ms += elapsed;
	}
	if (elapsed >= 4000) {
		z1_reset_eoc(session);
		session->relaxing = false;
		session->cc_active_ms = 0;
		session->oc_streak = 0;
		session->hold_streak = 0;
	}
	if (mode == Z1_DUMMY)
		return Z1_IDLE;
	if (mv >= 4200)
		return Z1_OVERVOLTAGE;
	if (session->charge_ms >= 21600000 || session->cv_ms >= 10800000)
		return Z1_TIMEOUT;
	if (!calibrated)
		return Z1_UNVERIFIED;
	if (!sample->valid || sample->temp_decic == INT_MIN ||
	    sample->pmic_mc < -40000 || sample->cpu_mc < -40000 ||
	    sample->isense_mv < 2500 || sample->isense_mv > 4500 ||
	    mv <= 0 || sample->vcdt_mv <= 0)
		return Z1_SENSOR_ERROR;
	if (mv < 2800)
		return Z1_UNDERVOLTAGE;
	if (sample->vcdt_mv >= 630)
		return Z1_OVERVOLTAGE;
	if (sample->vcdt_mv < 470)
		return Z1_LOW_INPUT;
	session->hot = sample->temp_decic >= (session->hot ? 370 : 400) ||
		sample->pmic_mc >= (session->hot ? 50000 : 55000) ||
		sample->cpu_mc >= (session->hot ? 55000 : 60000);
	session->cold = sample->temp_decic <= (session->cold ? 80 : 50);
	if (session->hot)
		return Z1_HOT;
	if (session->cold)
		return Z1_COLD;
	current_ma = (sample->isense_mv - mv) * 5;
	if (charging && (current_ma > 1200 || current_ma < -1200)) {
		session->oc_streak = 0;
		return Z1_OVERCURRENT;
	}
	if (charging && (current_ma > 900 || current_ma < -900)) {
		if (++session->oc_streak >= 3) {
			session->oc_streak = 0;
			return Z1_OVERCURRENT;
		}
	} else {
		session->oc_streak = 0;
	}
	z1_effective_limits(session, sample, mode, &target_mv, &cv_code);
	(void)cv_code;
	if (!charging && !session->relaxing && mv >= target_mv) {
		session->hold = true;
		session->hold_streak = 0;
	} else if (mv >= target_mv + 25) {
		if (++session->hold_streak >= 3) {
			session->hold = true;
			session->hold_streak = 0;
		}
	} else {
		session->hold_streak = 0;
	}
	if (session->hold) {
		session->relaxing = false;
		session->cc_active_ms = 0;
		if (mv > profile->restart_mv) {
			session->restart_start = 0;
			session->restarting = false;
		} else if (!session->restarting) {
			session->restart_start = now;
			session->restarting = true;
		} else if (now - session->restart_start >= 10000) {
			session->hold = false;
			session->full = false;
			z1_reset_eoc(session);
		}
		if (session->hold)
			return session->full ? Z1_COMPLETE : Z1_HOLD;
	}
	if (session->relaxing) {
		if (!charging && now - session->relax_start >= 1000) {
			z1_update_dc_ir(session, sample, current_ma, now);
			session->relaxing = false;
			session->cc_active_ms = 0;
			return Z1_CHARGE;
		}
		return Z1_RELAX;
	}
	if (charging && mv >= 3200 && mv < 4050 && mv < target_mv - 25) {
		u64 relax_interval = 0;

		/* A rejected resistance estimate must not trigger a 9 s
		 * retry loop. Count actual charging time, including across
		 * the 3800 mV boundary, and wait for a quiet ADC window.
		 */
		if (!session->initial_relax_done)
			relax_interval = 150000;
		else if (mv >= 3800)
			relax_interval = 180000;

		if (relax_interval) {
			session->cc_active_ms += elapsed;
			if (session->cc_active_ms >= relax_interval && sample->quiet &&
			    !sample->two_wire_fallback) {
				session->initial_relax_done = true;
				session->quiet_on = sample->quiet && !sample->two_wire_fallback;
				session->filtered_on_mv = sample->avg_mv;
				session->filtered_on_ma = sample->avg_ma;
				session->relax_on_mv = mv;
				session->relax_on_ma = current_ma;
				session->relax_start = now;
				session->relaxing = true;
				return Z1_RELAX;
			}
		} else {
			session->cc_active_ms = 0;
		}
	} else {
		session->cc_active_ms = 0;
	}
	z1_update_dynamic_cs(session, sample, mode, charging, current_ma, target_mv);
	session->in_cv = mv >= target_mv - 25;
	if (!charging || !session->in_cv || current_ma < -20 || current_ma > 65) {
		z1_reset_eoc(session);
		return Z1_CHARGE;
	}
	session->sum_ma += current_ma;
	if (++session->samples == 8) {
		session->average_ma = session->sum_ma / 8;
		session->samples = 0;
		session->sum_ma = 0;
		if (!session->eoc_start)
			session->eoc_start = now;
	}
	if (session->eoc_start && now - session->eoc_start >= 90000) {
		session->hold = true;
		session->full = mode == Z1_PROTECT || mode == Z1_FULL;
		return session->full ? Z1_COMPLETE : Z1_HOLD;
	}
	return Z1_CHARGE;
}

static enum z1_decision z1_evaluate(struct z1_session *session,
				    const struct z1_sample *sample,
				    enum z1_mode mode, bool calibrated,
				    bool charging, u64 now)
{
	enum z1_decision decision;

	if ((unsigned int)mode > Z1_DUMMY || now < session->last_ms)
		decision = Z1_SENSOR_ERROR;
	else
		decision = z1_policy_step(session, sample, mode, calibrated, charging, now);
	if (decision != Z1_CHARGE && decision != Z1_RELAX &&
	    decision != Z1_COMPLETE && decision != Z1_HOLD) {
		z1_reset_eoc(session);
		session->relaxing = false;
		session->cc_active_ms = 0;
	}
	return decision;
}

#endif
