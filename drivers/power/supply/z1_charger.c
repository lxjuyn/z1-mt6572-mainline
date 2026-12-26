// SPDX-License-Identifier: GPL-2.0-only
/*
 * z1_charger.c - Z1 (MT6572 + MT6323) USB charger presence via power_supply
 *
 * Problem this solves
 * -------------------
 * Android 9 health HAL (android.hardware.health@2.0-service, AOSP
 * healthd/BatteryMonitor) classifies each /sys/class/power_supply entry by its
 * "type" file: entries of type "USB" contribute their "online" to
 * BatteryProperties.chargerUsbOnline.  The Z1 tree only exposes the
 * generic-adc-battery node (type "Battery"), so the USB online link is
 * broken: the framework never sees the charger.  This driver registers a
 * small power_supply of type USB whose "online" mirrors the MT6323 hardware
 * charger-detect status bit.
 *
 * Detection source (reverse-engineered from the vendor 3.4.67 kernel,
 * drsami/mt6572_kernel, same PMIC as Z1):
 *   - The charger-present read-only status bit is RGS_CHRDET:
 *     CHR_CON0 (0x0000) bit 5.  Vendor code path:
 *       IRQ10 CHRDET -> chrdet_int_handler()          pmic_mt6323.c:956
 *         -> do_chrdet_int_task()                     battery_common.c:2019
 *           -> upmu_is_chr_det()                      battery_common.c:242
 *             -> charging_get_chrdet_status()         charging_hw_pmic.c:656
 *               -> upmu_get_rgs_chrdet()              upmu_common.c:77
 *                  = pmic_read_interface(CHR_CON0, PMIC_RGS_CHRDET)
 *     with PMIC_RGS_CHRDET_MASK=0x1 SHIFT=5           upmu_hw.h:414-415
 *   - CHRSTATUS (0x0142) is NOT the charger-detect register.  Its bit 4 is
 *     PCHR_CHRDET (precharger module view), bit 3 VBAT_OV, bit 5
 *     RO_BATON_UNDET, bits 1/2 power/home-key debounce (upmu_common.c
 *     CHRSTATUS block).  It is dumped at probe and USB removal.
 *   - VCDT (AUXADC channel 4 -> internal register AUXADC_ADC2) is the
 *     charger-input voltage tap; the mainline mt6323-auxadc driver exposes
 *     it as the iio channel with scale 1800 mV / 2^15 (mt6323-auxadc.c,
 *     IIO_CHAN_INFO_SCALE, mult=1 branch).  We expose that raw reading as
 *     voltage_now (millivolts * 1000 = uV as per power_supply ABI).  NOTE:
 *     this is the voltage at the VCDT tap (after the PMIC-internal
 *     divider), not a calibrated VBUS voltage; the VBUS:VCDT ratio is to be
 *     measured on hardware and documented in the stage notes.
 *
 * Event sources, in order of preference:
 *   1. PMIC IRQ 10 (MT6323_IRQ_STATUS_CHRDET) if the DT node carries an
 *      interrupts property; the mt6397 MFD irq domain is linear and its
 *      default xlate takes specifier[0] as hwirq, so <10 IRQ_TYPE_LEVEL_HIGH>
 *      resolves to hwirq 10.
 *   2. Polling every 2 s as a fallback (the RGS bit is
 *      live hardware comparator output; polling alone still yields correct
 *      online state, just with up to ~2 s latency).
 *
 */

#include <linux/workqueue.h>
#include <linux/devm-helpers.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/suspend.h>
#include <linux/cpufreq.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mfd/mt6323/registers.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/thermal.h>

#include "z1_charge_policy.h"

static char z1_boot_mode[16] = "protect";
module_param_string(mode, z1_boot_mode, sizeof(z1_boot_mode), 0444);
static bool z1_allow_2wire;
module_param_named(allow_2wire, z1_allow_2wire, bool, 0444);

/*
 * CHR_CON0 (MT6323_CHR_CON0 == 0x0000, registers.h:10) bit fields per the
 * vendor 3.4.67 kernel (upmu_hw.h:404-419):
 *   [0]    RG_VCDT_HV_EN
 *   [1]    RGS_CHR_LDO_DET
 *   [2]    RG_PCHR_AUTOMODE
 *   [3]    RG_CSDAC_EN
 *   [4]    RG_CHR_EN
 *   [5]    RGS_CHRDET     <- charger present, read-only, used here
 *   [6]    RGS_VCDT_LV_DET
 *   [7]    RGS_VCDT_HV_DET
 */
#define Z1_CHR_CON0_RGS_CHRDET_SHIFT	5

/* Charger control bits, vendor upmu_hw.h (see header comment).  Register
 * addresses are MT6323_CHR_CONn from <linux/mfd/mt6323/registers.h>. */
#define Z1_CHR_CON0_VCDT_HV_EN		BIT(0)
#define Z1_CHR_CON0_CSDAC_EN		BIT(3)
#define Z1_CHR_CON0_CHR_EN		BIT(4)
#define Z1_CHR_CON0_VCDT_HV_DET		BIT(7)
#define Z1_CHR_CON1_HV_MASK		0xf0
#define Z1_CHR_CON1_HV_6V		0x90
#define Z1_CHR_CON2_VBAT_CV_EN		BIT(1)
#define Z1_CHR_CON2_CS_EN		BIT(3)
#define Z1_CHR_CON3_VBAT_CV_VTH_MASK	0x1f	/* [4:0], idx0 = 4.2 V */
#define Z1_CHR_CON4_CS_VTH_MASK		0xf	/* [3:0], idx12 = 450 mA */
#define Z1_CHR_CON6_VBAT_OV_EN		BIT(0)
#define Z1_CHR_CON6_VBAT_OV_VTH_MASK	0x7	/* [3:1], 1 = 4.3 V */
#define Z1_CHR_CON6_VBAT_OV_VTH_SHIFT	1
#define Z1_CHR_CON6_VBAT_OV_DET		BIT(6)
#define Z1_CHR_CON7_BATON_EN		BIT(0)
#define Z1_CHR_CON7_BATON_HT_EN		BIT(1)	/* vendor writes 0 */
#define Z1_CHR_CON7_BATON_UNDET		BIT(12)
#define Z1_CHR_CON10_PCHR_FLAG_EN	BIT(4)
#define Z1_CHR_CON13_CHRWDT_TD_MASK	0xf	/* [3:0], 0 = 4 s */
#define Z1_CHR_CON13_CHRWDT_EN		BIT(4)
#define Z1_CHR_CON13_CHRWDT_WR		BIT(8)
#define Z1_CHR_CON15_CHRWDT_INT_EN	BIT(0)
#define Z1_CHR_CON15_CHRWDT_FLAG_WR	BIT(1)
#define Z1_CHR_CON16_USBDL_RST		BIT(2)
#define Z1_CHR_CON16_USBDL_SET		BIT(3)
#define Z1_CHR_CON18_BC11_BB_CTRL	BIT(0)
#define Z1_CHR_CON18_BC11_RST		BIT(1)
#define Z1_CHR_CON20_CSDAC_STP_INC_MASK	0x7	/* [2:0] */
#define Z1_CHR_CON20_CSDAC_STP_DEC_MASK	0x7	/* [6:4] */
#define Z1_CHR_CON20_CSDAC_STP_DEC_SHIFT 4
#define Z1_CHR_CON21_CSDAC_DLY_MASK	0x7	/* [2:0] */
#define Z1_CHR_CON21_CSDAC_STP_MASK	0x7	/* [6:4] */
#define Z1_CHR_CON21_CSDAC_STP_SHIFT	4
#define Z1_CHR_CON22_LOW_ICH_DB_MASK	0x3f	/* [5:0] */
#define Z1_CHR_CON23_VCDT_MODE		BIT(1)	/* vendor writes 0 */
#define Z1_CHR_CON23_CSDAC_MODE		BIT(2)
#define Z1_CHR_CON23_HWCV_EN		BIT(6)
#define Z1_CHR_CON23_ULC_DET_EN		BIT(7)

/* Charger setpoints (vendor tables, conservative picks). */
#define Z1_CS_VTH_450MA			12
#define Z1_CS_VTH_200MA			14
#define Z1_VBAT_OV_VTH_4V3		1	/* vendor: 4.3 V */

/* Name of the generic-adc-battery psy on this device (board-verified:
 * /sys/class/power_supply/battery/). */
#define Z1_BATTERY_PSY_NAME		"battery"

#define Z1_CHARGER_POLL_MS		500

static int z1_cs_code_to_ma(int code)
{
	switch (code) {
	case 10:
		return 650;
	case 11:
		return 550;
	case 12:
		return 450;
	case 13:
		return 300;
	case 14:
		return 200;
	case 15:
		return 70;
	default:
		return -EINVAL;
	}
}
#define Z1_CHARGER_WDT_WARN_MS		3000

#define Z1_FAULT_INPUT_OV			BIT(0)
#define Z1_FAULT_BATTERY_OV		BIT(1)
#define Z1_FAULT_BATTERY_ABSENT		BIT(2)
#define Z1_FAULT_HW_STOP			BIT(3)

/* AUXADC VCDT: IIO_VOLTAGE processed value is millivolts (the auxadc
 * provider's scale is 1800 mV / 2^15 raw, mt6323-auxadc.c
 * IIO_CHAN_INFO_SCALE); power_supply voltage_now takes uV, same *1000
 * convention as generic-adc-battery. */

/* Pending cleanup blocks all heartbeat/enable work. charging is cleared only
 * after CHR_EN and CSDAC_EN have both been read back as zero; cleanup errors
 * retain pending even after the master has stopped. A watchdog successfully
 * armed by this driver is not disarmed until that stop is confirmed. Inherited
 * LK watchdog state cannot be established while the bus is failing.
 */
struct z1_charger {
	/* Diagnostic image only. Protected by the existing charger lock. */
	u64 diag_last_ms, diag_sample_ms;
	unsigned int diag_count;
	int diag_min_mv;
	int diag_bat[3], diag_is[3];
	unsigned int pair_us[3], off_checks;
	bool oc_stopped;
	struct z1_oc_pause oc;
	unsigned int stable_ticks;
	int stable_mv;
	u64 stable_ms;
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct iio_channel *chan_vcdt;
	struct iio_channel *chan_batsns;
	struct iio_channel *chan_isense;
	struct iio_channel *chan_baton;
	struct iio_channel *chan_bat_temp;
	struct z1_sample sample;
	struct z1_window window;
	struct z1_session session;
	int last_ocv_uv;
	u64 ocv_sample_ms;
	int applied_cs_code;
	/* A verified register setting is not a cell current measurement. */
	int verified_cs;
	unsigned int trace_pos, trace_count;
	struct {
		u64 ms;
		int bat, sense, vcdt, request, verified, filtered;
		bool quiet;
	} recent[5];
	int applied_cv_code;
	enum z1_mode mode;
	enum z1_decision decision;
	bool calibrated;
	bool allow_2wire;
	u64 offline_since;
	struct delayed_work poll_work;
	bool online;
	bool have_vcdt;
	bool charging;			/* charge enable bits applied */
	bool disable_pending;		/* stop/cleanup must complete before enabling */
	int cable_irq;
	struct cpufreq_policy *cpu_policy;
	struct freq_qos_request cpu_req;
	int cpu_cap, paused_mv;
	int est_ir_mohm;
	int pre_enable_mv;
	bool step_ir_pending;
	u64 cap_until, paused_at;
	bool suspended;
	bool stopping;			/* remove/shutdown: never enable again */
	unsigned int fault_latched;	/* only OC_PAUSE permits online recovery */
	int last_error;			/* latest control/status bus failure */
	bool have_wdt_timestamp;
	bool have_successful_feed;	/* lifetime validity, retained across disable */
	bool hw_init_logged;
	bool first_poll_logged;
	u64 last_wdt_ms;
	u64 max_wdt_gap_ms;
	/* serialize regmap access from irq thread + poll work */
	struct mutex lock;
};

static const char *const z1_charger_psy_name = "usb"; /* std name so the A9 health HAL isPowered() sees the charger */

static DEFINE_SPINLOCK(z1_relaxed_lock);
static int z1_relaxed_ocv_uv;
static u64 z1_relaxed_ocv_seq, z1_relaxed_at;

int z1_charger_get_relaxed_ocv_uv(u64 *seq_out);
int z1_charger_get_relaxed_ocv_uv(u64 *seq_out)
{
	unsigned long flags;
	int uv;
	u64 seq;

	spin_lock_irqsave(&z1_relaxed_lock, flags);
	uv = ktime_get_boottime_seconds() - z1_relaxed_at <= 20 ? z1_relaxed_ocv_uv : 0;
	seq = z1_relaxed_ocv_seq;
	spin_unlock_irqrestore(&z1_relaxed_lock, flags);
	if (!seq || uv < 2500000 || uv > 4450000)
		return -ENODATA;
	if (seq_out)
		*seq_out = seq;
	return uv;
}
EXPORT_SYMBOL_GPL(z1_charger_get_relaxed_ocv_uv);

static void z1_charger_apply(struct z1_charger *chg, bool online);
static int z1_charger_disable(struct z1_charger *chg);

/* These RGS bits are defined in vendor upmu_hw.h / upmu_common.c, and used
 * by mt6323-charger.c in FuQuan233's 990c5fc2207f. CHRSTATUS aliases are
 * diagnostic only. A bus error is not evidence that a comparator is clear.
 */
static int z1_charger_check_faults(struct z1_charger *chg, unsigned int *c0)
{
	unsigned int c6 = 0, c7 = 0, old_faults = chg->fault_latched;
	int ret;

	ret = regmap_read(chg->regmap, MT6323_CHR_CON0, c0);
	if (ret)
		goto read_error;
	if (*c0 & Z1_CHR_CON0_VCDT_HV_DET)
		chg->fault_latched |= Z1_FAULT_INPUT_OV;
	ret = regmap_read(chg->regmap, MT6323_CHR_CON6, &c6);
	if (ret)
		goto read_error;
	if (c6 & Z1_CHR_CON6_VBAT_OV_DET)
		chg->fault_latched |= Z1_FAULT_BATTERY_OV;
	ret = regmap_read(chg->regmap, MT6323_CHR_CON7, &c7);
	if (ret)
		goto read_error;
	chg->last_error = 0;
	/* A disabled BATON detector has no usable absence verdict. Enable
	 * checks again after hw_init enables it, before setting CHR_EN.
	 * When allow_2wire is active and BATSNS proves a cell is present,
	 * tolerate an open BATON pin so 2-wire replacement cells can charge
	 * under thermal-zone + 4.10V derated protection.
	 */
	if (!(chg->allow_2wire && chg->sample.batsns_mv >= 3100 &&
	      chg->sample.batsns_mv <= 4200) &&
	    (c7 & (Z1_CHR_CON7_BATON_EN | Z1_CHR_CON7_BATON_UNDET)) ==
	    (Z1_CHR_CON7_BATON_EN | Z1_CHR_CON7_BATON_UNDET))
		chg->fault_latched |= Z1_FAULT_BATTERY_ABSENT;
	if (chg->fault_latched & ~old_faults)
		dev_err(chg->dev,
			"charge fault 0x%x latched until unplug: CON0=%04x CON6=%04x CON7=%04x\n",
			chg->fault_latched, *c0, c6, c7);
	return chg->fault_latched ? -EPERM : 0;

read_error:
	chg->last_error = ret;
	dev_err_ratelimited(chg->dev, "charge fault-status read failed: %d\n", ret);
	return ret;
}

static void z1_charger_record_feed(struct z1_charger *chg)
{
	u64 now = div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
	u64 gap = chg->have_wdt_timestamp ? now - chg->last_wdt_ms : 0;

	if (gap > chg->max_wdt_gap_ms)
		chg->max_wdt_gap_ms = gap;
	if (gap >= Z1_CHARGER_WDT_WARN_MS)
		dev_warn_ratelimited(chg->dev,
			"late charge-watchdog feed: gap=%llu ms max=%llu ms (timeout 4000 ms)\n",
			(unsigned long long)gap,
			(unsigned long long)chg->max_wdt_gap_ms);
	chg->last_wdt_ms = now;
	chg->have_wdt_timestamp = true;
	chg->have_successful_feed = true;
}

/* Only the known control/live-status registers already read by this driver
 * (CON0/6/7) or its watchdog read-modify-write paths (CON13/15). In particular,
 * do not extend this to interrupt/status banks with unknown read-clear rules.
 * Diagnostic read failures never substitute for the policy's own reads.
 * Called under chg->lock; at most one hw_init pair and one poll snapshot.
 */
static void z1_charger_early_snapshot(struct z1_charger *chg,
				      const char *phase, int init_ret)
{
	unsigned int c0 = 0, c6 = 0, c7 = 0, c13 = 0, c15 = 0;
	int r0, r6, r7, r13, r15;
	u64 now = div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);

	r0 = regmap_read(chg->regmap, MT6323_CHR_CON0, &c0);
	r6 = regmap_read(chg->regmap, MT6323_CHR_CON6, &c6);
	r7 = regmap_read(chg->regmap, MT6323_CHR_CON7, &c7);
	r13 = regmap_read(chg->regmap, MT6323_CHR_CON13, &c13);
	r15 = regmap_read(chg->regmap, MT6323_CHR_CON15, &c15);
	dev_info(chg->dev,
		 "early %s boot_ms=%llu init_ret=%d CON0=%04x/%d CON6=%04x/%d CON7=%04x/%d CON13=%04x/%d CON15=%04x/%d last_feed_valid=%d last_feed_boot_ms=%llu\n",
		 phase, (unsigned long long)now, init_ret, c0, r0, c6, r6,
		 c7, r7, c13, r13, c15, r15, chg->have_successful_feed,
		 (unsigned long long)chg->last_wdt_ms);
}

static int z1_charger_read_online(struct z1_charger *chg, bool *online)
{
	unsigned int val;
	int ret;

	ret = regmap_read(chg->regmap, MT6323_CHR_CON0, &val);
	if (ret)
		return ret;

	*online = !!(val & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT));
	return 0;
}

/* Independent upper bound on the shared CPU cluster. The cpufreq core
 * applies the aggregate asynchronously. Never wait for DVFS on a PMIC IRQ.
 * Called only with chg->lock held. The CPU policy can probe after us.
 */
static void z1_cpu_cap(struct z1_charger *chg, int khz)
{
	int ret;

	if (chg->stopping || chg->cpu_cap == khz)
		return;
	if (!chg->cpu_policy) {
		struct cpufreq_policy *p = cpufreq_cpu_get(0);

		if (!p)
			return;
		ret = freq_qos_add_request(&p->constraints, &chg->cpu_req,
					   FREQ_QOS_MAX, khz);
		if (ret < 0) {
			cpufreq_cpu_put(p);
			goto failed;
		}
		chg->cpu_policy = p;
	} else {
		ret = freq_qos_update_request(&chg->cpu_req, khz);
		if (ret < 0)
			goto failed;
	}
	chg->cpu_cap = khz;
	dev_info_ratelimited(chg->dev, "[z1cap] request=%d paused_mv=%d\n",
			     khz, chg->paused_mv);
	return;
failed:
	dev_warn_ratelimited(chg->dev, "[z1cap] QoS failed %d\n", ret);
}

static void z1_cpu_drop(struct z1_charger *chg)
{
	unsigned long flags;

	spin_lock_irqsave(&z1_relaxed_lock, flags);
	z1_relaxed_ocv_uv = 0;
	spin_unlock_irqrestore(&z1_relaxed_lock, flags);
	chg->last_ocv_uv = 0;
	chg->window.n = chg->window.pos = 0;
	chg->paused_mv = 0;
	chg->stable_ticks = 0;
	chg->cap_until = ktime_get_boottime_seconds() + 3;
	z1_cpu_cap(chg, 598000);
}

static int z1_effective_ir_mohm(const struct z1_charger *chg)
{
	if (chg->session.confirmed_ir >= 100)
		return clamp(chg->session.confirmed_ir, 120, 1200);
	if (chg->est_ir_mohm >= 100)
		return clamp(chg->est_ir_mohm, 120, 1200);
	return 250;
}

static int z1_est_ocv_mv(const struct z1_charger *chg,
			 const struct z1_sample *s, bool charging)
{
	int i_ma;

	if (!charging || s->isense_mv <= s->batsns_mv)
		return s->batsns_mv;
	i_ma = (s->isense_mv - s->batsns_mv) * 5;
	return s->batsns_mv - (i_ma * z1_effective_ir_mohm(chg)) / 1000;
}

static int z1_cpu_budget(struct z1_charger *chg, bool online, u64 now)
{
	const struct z1_sample *s = &chg->sample;
	int ocv_mv = s->valid ? z1_est_ocv_mv(chg, s, online && chg->charging) : 0;

	if (now < chg->cap_until || chg->disable_pending || chg->last_error ||
	    (chg->fault_latched && chg->fault_latched != Z1_FAULT_OC_PAUSE) ||
	    (s->valid && ocv_mv < 3500))
		return 598000;
	if ((chg->cap_until && now < chg->cap_until + 2) ||
	    (chg->fault_latched == Z1_FAULT_OC_PAUSE && online) ||
	    (s->valid && ocv_mv < 3620))
		return 806000;
	if (online && chg->charging && chg->decision == Z1_CHARGE &&
	    !chg->fault_latched && s->valid && ocv_mv >= 3680 &&
	    s->pmic_mc > 0 && s->pmic_mc < 50000 &&
	    s->cpu_mc > 0 && s->cpu_mc < 58000)
		return 1300000;
	if (!online && !chg->fault_latched && chg->stable_ticks >= 3 &&
	    s->valid && ocv_mv >= 3780 &&
	    s->pmic_mc > 0 && s->pmic_mc < 50000 &&
	    s->cpu_mc > 0 && s->cpu_mc < 58000)
		return 1300000;
	return 1001000;
}

static int z1_adc_mv(struct iio_channel *channel);
static int z1_zone_mc(const char *name);

static bool z1_charger_update(struct z1_charger *chg)
{
	bool was_charging = chg->charging;
	enum z1_decision previous = chg->decision;
	unsigned int faults = chg->fault_latched;
	bool online;
	int ret;

	if (chg->stopping)
		return false;

	ret = z1_charger_read_online(chg, &online);
	if (ret) {
		z1_cpu_drop(chg);
		chg->offline_since = 0;
		chg->fault_latched |= Z1_FAULT_HW_STOP;
		z1_reset_eoc(&chg->session);
		chg->last_error = ret;
		dev_err_ratelimited(chg->dev, "RGS_CHRDET read failed: %d\n", ret);
		if (chg->charging || chg->disable_pending)
			z1_charger_disable(chg);
		if (was_charging != chg->charging || faults != chg->fault_latched)
			power_supply_changed(chg->psy);
		return false;
	}

	/* Charge policy + watchdog heartbeat ride on the same tick as the
	 * detection update (500 ms poll or CHRDET IRQ). */
	if (!online && chg->online)
		z1_cpu_drop(chg);
	chg->oc_stopped = false;
	z1_charger_apply(chg, online);

	/* Use fresh terminal and temperature readings, never the latched
	 * fault snapshot. Allow an early recovery only during the existing
	 * unplug hold or after an electrically verified charger stop. */
	if (!chg->charging && !chg->disable_pending && !chg->last_error &&
	    chg->calibrated && !chg->allow_2wire &&
	    ((online && chg->oc_stopped) ||
	     (!online && !chg->fault_latched && chg->cap_until &&
	      div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC) >= chg->offline_since + 450 &&
	      ktime_get_boottime_seconds() < chg->cap_until + 6))) {
		u64 ms = div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
		int mv = z1_adc_mv(chg->chan_batsns);
		int ntc = z1_ntc_decic(z1_adc_mv(chg->chan_baton));
		int pmic = z1_zone_mc("pmic-vts-thermal");
		int cpu = z1_zone_mc("cpu-thermal");

		if (mv < (online ? 3670 : 3800) || mv >= 4150 ||
		    ntc <= 120 || ntc >= 350 || pmic <= 0 || pmic >= 48000 ||
		    cpu <= 0 || cpu >= 55000) {
			chg->stable_ticks = 0;
		} else if (!chg->stable_ticks || ms - chg->stable_ms > 1100 ||
			   abs(mv - chg->stable_mv) > 60) {
			chg->stable_ticks = 1;
			chg->stable_mv = mv;
			chg->stable_ms = ms;
		} else if (ms - chg->stable_ms >= 450) {
			if (chg->stable_ticks < 9)
				chg->stable_ticks++;
			chg->stable_ms = ms;
		}
	} else {
		chg->stable_ticks = 0;
	}
	z1_cpu_cap(chg, z1_cpu_budget(chg, online, ktime_get_boottime_seconds()));

	if (online != chg->online) {
		dev_info(chg->dev, "charger %s (RGS_CHRDET CHR_CON0[5] -> %d)\n",
			 online ? "plugged" : "unplugged", online);
		chg->online = online;
		power_supply_changed(chg->psy);
		return !online;
	}

	if (was_charging != chg->charging || previous != chg->decision ||
	    faults != chg->fault_latched)
		power_supply_changed(chg->psy);
	return false;
}

/* This path also works before the battery power_supply has registered. */
static int z1_charger_read_batsns_uv(struct z1_charger *chg, int *uv)
{
	union power_supply_propval voltage;
	struct power_supply *battery;
	int ret = -ENODEV, mv;

	battery = power_supply_get_by_name(Z1_BATTERY_PSY_NAME);
	if (battery) {
		ret = power_supply_get_property(battery,
					       POWER_SUPPLY_PROP_VOLTAGE_NOW,
					       &voltage);
		power_supply_put(battery);
		if (!ret) {
			*uv = voltage.intval;
			return 0;
		}
	}
	if (!chg->chan_batsns)
		return ret;
	ret = iio_read_channel_processed(chg->chan_batsns, &mv);
	if (!ret)
		*uv = mv * 1000;
	return ret;
}

/* AUXADC may sleep: callers release the charger lock before sampling. */
static void z1_charger_log_unplug(struct z1_charger *chg)
{
	unsigned int status = 0;
	int status_ret, voltage_ret, voltage_uv = 0;

	status_ret = regmap_read(chg->regmap, MT6323_CHRSTATUS, &status);
	voltage_ret = z1_charger_read_batsns_uv(chg, &voltage_uv);
	if (voltage_ret)
		dev_info(chg->dev,
			 "USB removal snapshot: CHRSTATUS=0x%04x (ret=%d), BATSNS unavailable (ret=%d)\n",
			 status, status_ret, voltage_ret);
	else
		dev_info(chg->dev,
			 "USB removal snapshot: CHRSTATUS=0x%04x (ret=%d), BATSNS=%d uV\n",
			 status, status_ret, voltage_uv);
}

static int z1_charger_read_vcdt_mv(struct z1_charger *chg, int *mv)
{
	/* iio_read_channel_processed applies the provider scale: for the
	 * mt6323 auxadc VCDT channel this is raw * 1800 mV / 2^15. */
	return iio_read_channel_processed(chg->chan_vcdt, mv);
}

/* Vendor charging_hw_init() (charging_hw_pmic.c:532): watchdog armed,
 * HW overvoltage 4.3 V, charger-input (VCDT) HV detect on, USBDL forced
 * off, BC11 block reset, CSDAC/baton/low-current-debounce defaults. */
static int z1_charger_hw_init(struct z1_charger *chg)
{
	struct regmap *map = chg->regmap;
	int ret;

	ret = regmap_update_bits(map, MT6323_CHR_CON13,
				 Z1_CHR_CON13_CHRWDT_TD_MASK, 0);
	if (ret)
		return ret;
	ret = regmap_write_bits(map, MT6323_CHR_CON13,
				  Z1_CHR_CON13_CHRWDT_EN | Z1_CHR_CON13_CHRWDT_WR,
				  Z1_CHR_CON13_CHRWDT_EN | Z1_CHR_CON13_CHRWDT_WR);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON15,
				  Z1_CHR_CON15_CHRWDT_INT_EN,
				  Z1_CHR_CON15_CHRWDT_INT_EN);
	if (ret)
		return ret;
	/* Clear a latched charge-watchdog flag.  LK arms the same 4 s
	 * watchdog in its power-off-charging path; by the time Linux
	 * probes (~20 s later) it has long expired and the PMIC can
	 * refuse CHR_EN until the flag is cleared.  The vendor
	 * charging_reset_watch_dog_timer() writes this every time. */
	ret = regmap_write_bits(map, MT6323_CHR_CON15,
				  Z1_CHR_CON15_CHRWDT_FLAG_WR,
				  Z1_CHR_CON15_CHRWDT_FLAG_WR);
	if (ret)
		return ret;
	/* Timestamp the successful hardware refresh itself, even if subsequent
	 * setpoint programming fails. This does not add a watchdog bus write.
	 */
	z1_charger_record_feed(chg);
	ret = regmap_update_bits(map, MT6323_CHR_CON6,
				  Z1_CHR_CON6_VBAT_OV_EN |
				  (Z1_CHR_CON6_VBAT_OV_VTH_MASK <<
				   Z1_CHR_CON6_VBAT_OV_VTH_SHIFT),
				  Z1_CHR_CON6_VBAT_OV_EN |
				  (Z1_VBAT_OV_VTH_4V3 <<
				   Z1_CHR_CON6_VBAT_OV_VTH_SHIFT));
	if (ret)
		return ret;
	/* Vendor upmu_set_rg_vcdt_hv_en() targets CHR_CON0[0].
	 * CHR_CON1[3:0] is the LV threshold; do not change its calibration.
	 */
	ret = regmap_update_bits(map, MT6323_CHR_CON1, Z1_CHR_CON1_HV_MASK,
				 Z1_CHR_CON1_HV_6V);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON0,
				  Z1_CHR_CON0_VCDT_HV_EN,
				  Z1_CHR_CON0_VCDT_HV_EN);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON16,
				  Z1_CHR_CON16_USBDL_SET |
				  Z1_CHR_CON16_USBDL_RST,
				  Z1_CHR_CON16_USBDL_RST);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON18,
				  Z1_CHR_CON18_BC11_BB_CTRL |
				  Z1_CHR_CON18_BC11_RST,
				  Z1_CHR_CON18_BC11_BB_CTRL |
				  Z1_CHR_CON18_BC11_RST);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON23,
				  Z1_CHR_CON23_CSDAC_MODE |
				  Z1_CHR_CON23_ULC_DET_EN,
				  Z1_CHR_CON23_CSDAC_MODE |
				  Z1_CHR_CON23_ULC_DET_EN);
	if (ret)
		return ret;
	/* Vendor hw_init also clears these two; we never wrote them. */
	ret = regmap_update_bits(map, MT6323_CHR_CON23,
				  Z1_CHR_CON23_VCDT_MODE, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON7,
				  Z1_CHR_CON7_BATON_EN,
				  Z1_CHR_CON7_BATON_EN);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON7,
				  Z1_CHR_CON7_BATON_HT_EN, 0);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON22,
				  Z1_CHR_CON22_LOW_ICH_DB_MASK, 1);
	if (ret)
		return ret;
	return 0;
}

static int z1_charger_verify(struct z1_charger *chg)
{
	int target_mv, cv_code;
	unsigned int index, value;
	int ret;

	z1_effective_limits(&chg->session, &chg->sample, chg->mode,
			    &target_mv, &cv_code);
	(void)target_mv;
	{
		const struct {
			unsigned int reg, mask, expected;
		} fields[] = {
			{ MT6323_CHR_CON0, Z1_CHR_CON0_VCDT_HV_EN, Z1_CHR_CON0_VCDT_HV_EN },
			{ MT6323_CHR_CON1, Z1_CHR_CON1_HV_MASK, Z1_CHR_CON1_HV_6V },
			{ MT6323_CHR_CON2, 0x0a, 0x0a },
			{ MT6323_CHR_CON3, Z1_CHR_CON3_VBAT_CV_VTH_MASK, cv_code },
			{ MT6323_CHR_CON4, Z1_CHR_CON4_CS_VTH_MASK,
			  z1_effective_cs_code(&chg->session) },
			{ MT6323_CHR_CON6, 0xf, Z1_CHR_CON6_VBAT_OV_EN |
				(Z1_VBAT_OV_VTH_4V3 << Z1_CHR_CON6_VBAT_OV_VTH_SHIFT) },
			{ MT6323_CHR_CON7, Z1_CHR_CON7_BATON_EN, Z1_CHR_CON7_BATON_EN },
			{ MT6323_CHR_CON13, 0x1f, Z1_CHR_CON13_CHRWDT_EN },
			{ MT6323_CHR_CON15, Z1_CHR_CON15_CHRWDT_INT_EN, Z1_CHR_CON15_CHRWDT_INT_EN },
			{ MT6323_CHR_CON23, Z1_CHR_CON23_HWCV_EN, Z1_CHR_CON23_HWCV_EN },
		};

		for (index = 0; index < ARRAY_SIZE(fields); index++) {
			ret = regmap_read(chg->regmap, fields[index].reg, &value);
			if (ret)
				return ret;
			if ((value & fields[index].mask) != fields[index].expected)
				return -EIO;
		}
	}
	chg->verified_cs = z1_effective_cs_code(&chg->session);
	return 0;
}

static int z1_charger_enable(struct z1_charger *chg)
{
	struct regmap *map = chg->regmap;
	unsigned int c0 = 0, c8;
	bool observe_hw_init;
	int ret;

	if (chg->fault_latched || chg->mode == Z1_DUMMY || !chg->calibrated ||
	    chg->decision != Z1_CHARGE || chg->stopping)
		return -EPERM;
	ret = regmap_read(map, MT6323_CHR_CON0, &c0);
	if (ret) {
		chg->last_error = ret;
		return ret;
	}
	if (c0 & Z1_CHR_CON0_VCDT_HV_DET) {
		chg->fault_latched |= Z1_FAULT_INPUT_OV;
		dev_err(chg->dev,
			"charge fault 0x%x latched until unplug before hw_init: CON0=%04x\n",
			chg->fault_latched, c0);
		return -EPERM;
	}
	observe_hw_init = !chg->hw_init_logged;
	if (observe_hw_init) {
		chg->hw_init_logged = true;
		z1_charger_early_snapshot(chg, "pre-hw-init", 0);
	}
	ret = z1_charger_hw_init(chg);
	if (observe_hw_init)
		z1_charger_early_snapshot(chg, "post-hw-init", ret);
	if (ret)
		return ret;

	ret = regmap_update_bits(map, MT6323_CHR_CON21,
				  Z1_CHR_CON21_CSDAC_DLY_MASK, 0x4);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON21,
				  Z1_CHR_CON21_CSDAC_STP_MASK <<
				  Z1_CHR_CON21_CSDAC_STP_SHIFT,
				  0x1 << Z1_CHR_CON21_CSDAC_STP_SHIFT);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON20,
				  Z1_CHR_CON20_CSDAC_STP_INC_MASK, 0x1);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON20,
				  Z1_CHR_CON20_CSDAC_STP_DEC_MASK <<
				  Z1_CHR_CON20_CSDAC_STP_DEC_SHIFT,
				  0x2 << Z1_CHR_CON20_CSDAC_STP_DEC_SHIFT);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON2,
				  Z1_CHR_CON2_CS_EN, Z1_CHR_CON2_CS_EN);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON23,
				  Z1_CHR_CON23_HWCV_EN,
				  Z1_CHR_CON23_HWCV_EN);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON2,
				  Z1_CHR_CON2_VBAT_CV_EN,
				  Z1_CHR_CON2_VBAT_CV_EN);
	if (ret)
		return ret;
	{
		int target_mv, cv_code;

		z1_effective_limits(&chg->session, &chg->sample, chg->mode,
				    &target_mv, &cv_code);
		(void)target_mv;
		ret = regmap_update_bits(map, MT6323_CHR_CON3,
					 Z1_CHR_CON3_VBAT_CV_VTH_MASK,
					 cv_code);
		if (!ret)
			chg->applied_cv_code = cv_code;
	}
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON4,
				 Z1_CHR_CON4_CS_VTH_MASK,
				 z1_effective_cs_code(&chg->session));
	if (ret)
		return ret;
	chg->applied_cs_code = z1_effective_cs_code(&chg->session);
	if (chg->oc.retried) {
		unsigned int cs;

		ret = regmap_read(map, MT6323_CHR_CON4, &cs);
		if (ret || (cs & Z1_CHR_CON4_CS_VTH_MASK) != 13)
			return ret ? ret : -EIO;
	}
	ret = regmap_update_bits(map, MT6323_CHR_CON10,
				  Z1_CHR_CON10_PCHR_FLAG_EN,
				  Z1_CHR_CON10_PCHR_FLAG_EN);
	if (ret)
		return ret;
	ret = z1_charger_verify(chg);
	if (ret)
		return ret;
	/* hw_init enabled BATON; recheck live faults before the first master
	 * enable, including a fault arriving while setpoints were programmed.
	 */
	ret = z1_charger_check_faults(chg, &c0);
	if (ret)
		return ret;
	if (!(c0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT)))
		return -ENODEV;
	ret = regmap_update_bits(map, MT6323_CHR_CON0,
				  Z1_CHR_CON0_CSDAC_EN | Z1_CHR_CON0_CHR_EN,
				  Z1_CHR_CON0_CSDAC_EN | Z1_CHR_CON0_CHR_EN);
	if (ret)
		return ret;

	ret = z1_charger_check_faults(chg, &c0);
	if (ret)
		return ret;
	if (!(c0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT)))
		return -ENODEV;
	if ((c0 & (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) !=
	    (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) {
		chg->fault_latched |= Z1_FAULT_HW_STOP;
		return -EIO;
	}

	if (!regmap_read(map, MT6323_CHR_CON8, &c8)) {
		int target_mv, cv_code;
		int cs_code = z1_effective_cs_code(&chg->session);
		int cs_ma = z1_cs_code_to_ma(cs_code);

		z1_effective_limits(&chg->session, &chg->sample, chg->mode,
				    &target_mv, &cv_code);
		(void)cv_code;
		dev_info(chg->dev,
			 "charging ENABLED (target %d mV, %d mA): CON0=%04x CON8=%04x\n",
			 target_mv, cs_ma, c0, c8);
	}
	return 0;
}

/* Confirm the master enable is off before disarming its watchdog. */
static int z1_charger_disable(struct z1_charger *chg)
{
	struct regmap *map = chg->regmap;
	unsigned int c0;
	int ret;

	if (chg->charging)
		z1_cpu_drop(chg);
	chg->disable_pending = true;
	ret = regmap_update_bits(map, MT6323_CHR_CON0,
				 Z1_CHR_CON0_CSDAC_EN | Z1_CHR_CON0_CHR_EN, 0);
	if (ret)
		goto out;
	ret = regmap_read(map, MT6323_CHR_CON0, &c0);
	if (ret)
		goto out;
	if (c0 & (Z1_CHR_CON0_CSDAC_EN | Z1_CHR_CON0_CHR_EN)) {
		ret = -EIO;
		goto out;
	}
	chg->charging = false;
	ret = regmap_update_bits(map, MT6323_CHR_CON23, Z1_CHR_CON23_HWCV_EN, 0);
	if (ret)
		goto out;
	ret = regmap_update_bits(map, MT6323_CHR_CON15,
				 Z1_CHR_CON15_CHRWDT_INT_EN |
				 Z1_CHR_CON15_CHRWDT_FLAG_WR, 0);
	if (ret)
		goto out;
	ret = regmap_update_bits(map, MT6323_CHR_CON13, Z1_CHR_CON13_CHRWDT_EN, 0);
	if (ret)
		goto out;
	chg->disable_pending = false;
	chg->have_wdt_timestamp = false;
	dev_info(chg->dev, "charging DISABLED (read back)\n");
out:
	if (ret)
		dev_err_ratelimited(chg->dev, "charge-disable pending: %d\n", ret);
	return ret;
}

/* Vendor charging_reset_watch_dog_timer(): re-arm the 4 s watchdog.  The
 * poll work calls this every 2 s while charging. */
static int z1_charger_feed_wdt(struct z1_charger *chg)
{
	struct regmap *map = chg->regmap;
	int ret;

	/* WR/FLAG_WR are write triggers, not just stored configuration.
	 * Like vendor pmic_config_interface(), send a bus write every tick
	 * even when their readback is still 1. regmap_update_bits() can skip
	 * an unchanged value and silently fail to refresh the watchdog.
	 */
	ret = regmap_update_bits(map, MT6323_CHR_CON13,
				  Z1_CHR_CON13_CHRWDT_TD_MASK, 0);
	if (ret)
		return ret;
	ret = regmap_write_bits(map, MT6323_CHR_CON13,
				  Z1_CHR_CON13_CHRWDT_WR |
				  Z1_CHR_CON13_CHRWDT_EN,
				  Z1_CHR_CON13_CHRWDT_WR |
				  Z1_CHR_CON13_CHRWDT_EN);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON15,
				  Z1_CHR_CON15_CHRWDT_INT_EN,
				  Z1_CHR_CON15_CHRWDT_INT_EN);
	if (ret)
		return ret;
	ret = regmap_write_bits(map, MT6323_CHR_CON15,
				  Z1_CHR_CON15_CHRWDT_FLAG_WR,
				  Z1_CHR_CON15_CHRWDT_FLAG_WR);
	if (ret)
		return ret;
	z1_charger_record_feed(chg);
	return ret;
}

static int z1_adc_mv(struct iio_channel *channel)
{
	int mv;

	if (!channel || iio_read_channel_processed(channel, &mv) || mv < 0 || mv > 7200)
		return -ENODATA;
	return mv;
}

static int z1_zone_mc(const char *name)
{
	struct thermal_zone_device *zone = thermal_zone_get_zone_by_name(name);
	int temp;

	if (IS_ERR(zone) || thermal_zone_get_temp(zone, &temp))
		return INT_MIN;
	return temp;
}

static int z1_median3(int a, int b, int c)
{
	if ((a >= b && a <= c) || (a <= b && a >= c))
		return a;
	if ((b >= a && b <= c) || (b <= a && b >= c))
		return b;
	return c;
}

static void z1_charger_sample(struct z1_charger *chg)
{
	struct z1_sample *sample = &chg->sample;

	memset(chg->diag_bat, 0, sizeof(chg->diag_bat));
	memset(chg->diag_is, 0, sizeof(chg->diag_is));
	if (chg->chan_batsns && chg->chan_isense) {
		int b[3], i[3], n = 0, k;

		for (k = 0; k < 3; k++) {
			u64 start_ns = ktime_get_boottime_ns();
			int bv, iv;

			if (iio_read_channel_processed_pair(chg->chan_batsns,
							    chg->chan_isense, &bv, &iv) ||
			    bv < 0 || bv > 7200 || iv < 0 || iv > 7200)
				bv = iv = -ENODATA;

			chg->pair_us[k] = div_u64(ktime_get_boottime_ns() - start_ns, 1000);
			chg->diag_bat[k] = bv;
			chg->diag_is[k] = iv;
			if (bv > 0 && ktime_get_boottime_seconds() < 180) {
				if (!chg->diag_count || bv < chg->diag_min_mv)
					chg->diag_min_mv = bv;
				chg->diag_count++;
			}
			if (bv > 0 && iv > 0) {
				b[n] = bv;
				i[n] = iv;
				n++;
			}
		}
		if (n == 3) {
			sample->batsns_mv = z1_median3(b[0], b[1], b[2]);
			sample->isense_mv = z1_median3(i[0], i[1], i[2]);
		} else if (n > 0) {
			sample->batsns_mv = b[0];
			sample->isense_mv = i[0];
		} else {
			sample->batsns_mv = z1_adc_mv(chg->chan_batsns);
			sample->isense_mv = z1_adc_mv(chg->chan_isense);
		}
	} else {
		sample->batsns_mv = z1_adc_mv(chg->chan_batsns);
		sample->isense_mv = z1_adc_mv(chg->chan_isense);
	}
	sample->baton_mv = z1_adc_mv(chg->chan_baton);
	sample->vcdt_mv = z1_adc_mv(chg->chan_vcdt);
	sample->bat_temp_mv = z1_adc_mv(chg->chan_bat_temp);
	sample->two_wire_fallback = false;
	sample->temp_decic = chg->calibrated ? z1_ntc_decic(sample->baton_mv) : INT_MIN;
	sample->pmic_mc = z1_zone_mc("pmic-vts-thermal");
	sample->cpu_mc = z1_zone_mc("cpu-thermal");
	if (chg->calibrated && chg->allow_2wire && sample->temp_decic == INT_MIN &&
	    sample->pmic_mc != INT_MIN && sample->cpu_mc != INT_MIN &&
	    sample->batsns_mv >= 3100 && sample->batsns_mv <= 4200) {
		int pmic_d = sample->pmic_mc / 100 - 60;
		int cpu_d = sample->cpu_mc / 100 - 180;
		int est = pmic_d > cpu_d ? pmic_d : cpu_d;

		if (est < -200)
			est = -200;
		if (est > 800)
			est = 800;
		sample->temp_decic = est;
		sample->two_wire_fallback = true;
	}
	sample->valid = sample->batsns_mv > 0 && sample->isense_mv > 0 &&
		sample->vcdt_mv > 0 && sample->temp_decic != INT_MIN &&
		sample->pmic_mc != INT_MIN && sample->cpu_mc != INT_MIN;
	z1_collect(&chg->window, sample, chg->diag_bat, chg->diag_is,
		   chg->charging, div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC));
	if (sample->valid && sample->batsns_mv >= 2500 && sample->batsns_mv <= 4450) {
		if (!chg->charging) {
			/* A stopped diagnostic sample is not a charge estimate. */
			chg->last_ocv_uv = 0;
		} else if (sample->isense_mv >= 2500) {
			int i_ma = sample->quiet ? sample->avg_ma :
				(sample->isense_mv - sample->batsns_mv) * 5;
			int r_mohm = z1_effective_ir_mohm(chg);
			int ocv_mv;

			if (r_mohm < 150)
				r_mohm = 150;
			if (r_mohm > 1200)
				r_mohm = 1200;
			ocv_mv = (sample->quiet ? sample->avg_mv : sample->batsns_mv) -
				(i_ma > 0 ? (i_ma * r_mohm) / 1000 : 0);
			if (ocv_mv >= 2500 && ocv_mv <= 4450) {
				int ocv_uv = ocv_mv * 1000;

				chg->ocv_sample_ms = div_u64(ktime_get_boottime_ns(), 1000000);
				chg->last_ocv_uv = chg->last_ocv_uv ?
					(chg->last_ocv_uv * 3 + ocv_uv) / 4 : ocv_uv;
			}
		}
	}
}

static void z1_charger_probe_handoff(struct z1_charger *chg, int read_ret,
				     unsigned int dump0)
{
	if (read_ret)
		chg->fault_latched |= Z1_FAULT_HW_STOP;
	else if (dump0 & Z1_CHR_CON0_VCDT_HV_DET)
		chg->fault_latched |= Z1_FAULT_INPUT_OV;
	if (z1_charger_disable(chg))
		chg->fault_latched |= Z1_FAULT_HW_STOP;
}

static void z1_charger_apply(struct z1_charger *chg, bool online)
{
	const unsigned int enables = Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN;
	u64 now = div_u64(ktime_get_boottime_ns(), NSEC_PER_MSEC);
	unsigned int c0 = 0;
	int ret;

	if (chg->stopping)
		return;
	if (chg->disable_pending && z1_charger_disable(chg))
		return;
	if (!online) {
		if (chg->charging && z1_charger_disable(chg))
			return;
		chg->off_checks = 0;
		chg->oc.since = 0;
		chg->step_ir_pending = false;
		chg->est_ir_mohm = 0;
		chg->session.ir_count = chg->session.confirmed_ir = 0;
		chg->session.relaxing = false;
		chg->session.cc_active_ms = 0;
		if (chg->session.esr_grade == Z1_ESR_GOOD)
			chg->session.esr_grade = Z1_ESR_UNKNOWN;
		if (!chg->offline_since)
			chg->offline_since = now;
		if (now - chg->offline_since >= 2000) {
			chg->fault_latched = 0;
			chg->oc = (struct z1_oc_pause){};
			chg->last_error = 0;
			chg->session = (struct z1_session){};
			chg->decision = Z1_IDLE;
		}
		z1_reset_eoc(&chg->session);
		chg->sample.valid = false;
		return;
	}
	chg->offline_since = 0;
	ret = z1_charger_check_faults(chg, &c0);
	if (ret && ret != -EPERM)
		goto failed;
	if (!(c0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT)))
		goto stop;
	if (chg->charging ? (c0 & enables) != enables : (c0 & enables) != 0)
		chg->fault_latched |= Z1_FAULT_HW_STOP;
	if (chg->charging && chg->have_wdt_timestamp && now - chg->last_wdt_ms >= 4000)
		chg->fault_latched |= Z1_FAULT_HW_STOP;
	/* Compare ADC offsets only after a verified stop. Never clear
	 * a fault or overwrite the trip sample based on these reads. */
	chg->oc_stopped = ret == -EPERM && !chg->charging && !(c0 & enables) &&
	    !chg->disable_pending && chg->fault_latched == Z1_FAULT_OC_PAUSE &&
	    chg->decision == Z1_OVERCURRENT;
	if (chg->off_checks && chg->oc_stopped) {
		int bat, sense;

		if (!chg->chan_batsns || !chg->chan_isense ||
		    iio_read_channel_processed_pair(chg->chan_batsns,
						    chg->chan_isense, &bat, &sense))
			bat = sense = -ENODATA;
		chg->off_checks--;
		dev_info(chg->dev, "[z1off] BAT/IS=%d/%d remaining=%u\n",
			 bat, sense, chg->off_checks);
		(void)bat;
		(void)sense;
	}
	if (chg->fault_latched == Z1_FAULT_BATTERY_OV && !chg->charging &&
	    !chg->disable_pending && chg->mode == Z1_PROTECT && !chg->last_error) {
		z1_charger_sample(chg);
		if (chg->sample.valid && chg->sample.batsns_mv >= 2800 &&
		    chg->sample.batsns_mv < 4000 && chg->sample.vcdt_mv < 630) {
			chg->fault_latched &= ~Z1_FAULT_BATTERY_OV;
			chg->session.cs_code = 14; /* 200 mA */
			dev_info(chg->dev,
				 "OV recovered at %d mV, resuming at 200 mA\n",
				 chg->sample.batsns_mv);
		} else {
			goto stop;
		}
	} else if (chg->oc_stopped && chg->oc.candidate && chg->calibrated &&
	    !chg->allow_2wire && chg->mode == Z1_PROTECT && !chg->last_error) {
		struct z1_sample trip = chg->sample;

		z1_charger_sample(chg);
		if (!chg->sample.valid || chg->sample.batsns_mv < 2800 ||
		    chg->sample.batsns_mv >= 4200 || chg->sample.vcdt_mv >= 630) {
			chg->oc.candidate = false;
			chg->fault_latched |= Z1_FAULT_HW_STOP;
		}
		if (!z1_oc_quiet(&chg->oc, &chg->sample, now)) {
			chg->sample = trip;
			goto stop;
		}
		/* Exact mask checked above under chg->lock. Full policy and
		 * hardware interlocks still run before CHR_EN is set. */
		chg->oc.retried = true;
		chg->oc.candidate = false;
		chg->oc_stopped = false;
		chg->fault_latched &= ~Z1_FAULT_OC_PAUSE;
		dev_info(chg->dev, "OC pause ended, re-evaluate at 300 mA ceiling\n");
	} else {
		if (chg->fault_latched || chg->mode == Z1_DUMMY)
			goto stop;
		z1_charger_sample(chg);
	}
	if (!chg->charging && chg->session.relaxing && chg->sample.valid &&
	    !chg->sample.two_wire_fallback && chg->sample.off_quiet && !chg->disable_pending &&
	    abs(chg->sample.isense_mv - chg->sample.batsns_mv) <= 5 &&
	    now - chg->session.relax_start >= 1000 && now - chg->session.relax_start <= 2000 &&
	    chg->sample.batsns_mv >= 3200 && chg->sample.batsns_mv <= 4200) {
		unsigned long flags;

		/* Paused terminal sample, not a measurement of total cell current. */
		chg->paused_mv = chg->sample.batsns_mv;
		chg->paused_at = ktime_get_boottime_seconds();
		if (chg->session.quiet_on && chg->session.esr_grade == Z1_ESR_GOOD &&
		    chg->paused_mv >= 3800 && chg->paused_mv < 4150 &&
		    chg->session.relax_on_mv >= chg->paused_mv &&
		    chg->session.relax_on_mv - chg->paused_mv <= 100 &&
		    chg->sample.temp_decic > 120 && chg->sample.temp_decic < 350 &&
		    chg->sample.pmic_mc > 0 && chg->sample.pmic_mc < 48000 &&
		    chg->sample.cpu_mc > 0 && chg->sample.cpu_mc < 55000)
			chg->cap_until = chg->paused_at;
		spin_lock_irqsave(&z1_relaxed_lock, flags);
		z1_relaxed_ocv_uv = chg->sample.batsns_mv * 1000;
		z1_relaxed_at = chg->paused_at;
		z1_relaxed_ocv_seq++;
		spin_unlock_irqrestore(&z1_relaxed_lock, flags);
	}
	chg->decision = z1_evaluate(&chg->session, &chg->sample, chg->mode,
				    chg->calibrated, chg->charging, now);
	/* No additional PMIC reads or serial output on the watchdog path.
	 * The verified setting belongs to the previous successful check.
	 * Preserve this poll's request before the ceiling is applied. */
	if (chg->charging && chg->sample.valid) {
		unsigned int pos = chg->trace_pos;

		chg->recent[pos].ms = now;
		chg->recent[pos].bat = chg->sample.batsns_mv;
		chg->recent[pos].sense = chg->sample.isense_mv;
		chg->recent[pos].vcdt = chg->sample.vcdt_mv;
		chg->recent[pos].verified = chg->verified_cs;
		chg->recent[pos].request = chg->decision == Z1_CHARGE ?
			z1_effective_cs_code(&chg->session) : -1;
		chg->recent[pos].quiet = chg->sample.quiet;
		chg->recent[pos].filtered = chg->sample.avg_ma;
		chg->trace_pos = (pos + 1) % 5;
		if (chg->trace_count < 5)
			chg->trace_count++;
	}
	if (chg->charging && chg->step_ir_pending && chg->sample.valid &&
	    chg->sample.isense_mv > chg->sample.batsns_mv) {
		int i_ma = (chg->sample.isense_mv - chg->sample.batsns_mv) * 5;

		if (i_ma >= 150) {
			int dv = chg->sample.batsns_mv - chg->pre_enable_mv;

			if (dv > 0) {
				chg->est_ir_mohm = clamp(dv * 1000 / i_ma, 120, 1200);
				dev_info(chg->dev,
					 "auto-detected path IR=%d mOhm (dv=%d mV, i=%d mA)\n",
					 chg->est_ir_mohm, dv, i_ma);
			}
			chg->step_ir_pending = false;
		}
	}
	/* Auto high-IR anti-OV-FAULT guard: taper early on high-resistance
	 * packs/wires (>= 500 mOhm) while keeping low-IR packs unrestricted.
	 */
	if (chg->sample.valid) {
		int ir = z1_effective_ir_mohm(chg);

		if (ir >= 800) {
			if (chg->sample.batsns_mv >= 3750 && chg->session.cs_code < 14)
				chg->session.cs_code = 14; /* 200 mA */
		} else if (ir >= 500) {
			if (chg->sample.batsns_mv >= 3900 && chg->session.cs_code < 14)
				chg->session.cs_code = 14; /* 200 mA */
			else if (chg->sample.batsns_mv >= 3750 && chg->session.cs_code < 13)
				chg->session.cs_code = 13; /* 300 mA */
		}
	}
	if (chg->oc.retried &&
	    (chg->session.cs_code < 13 || chg->session.cs_code > 15))
		chg->session.cs_code = 13; /* 300 mA ceiling until confirmed detach */
	if (now < 180000) {
		const struct z1_sample *s = &chg->sample;

		if (now - chg->diag_last_ms >= 1000) {
			dev_info(chg->dev,
				 "[z1adc] window_ms=%llu gap_ms=%llu n=%u min_mv=%d bat=%d is=%d vcdt=%d valid=%d pre_en=%d dec=%d two_wire=%d temp_dC=%d pmic=%d cpu=%d\n",
				 now - chg->diag_last_ms, now - chg->diag_sample_ms,
				 chg->diag_count, chg->diag_count ? chg->diag_min_mv : -1,
				 s->batsns_mv, s->isense_mv, s->vcdt_mv, s->valid,
				 !!(c0 & Z1_CHR_CON0_CHR_EN), chg->decision,
				 s->two_wire_fallback, s->temp_decic, s->pmic_mc, s->cpu_mc);
			chg->diag_last_ms = now;
			chg->diag_count = 0;
		}
		chg->diag_sample_ms = now;
	}
	switch (chg->decision) {
	case Z1_OVERVOLTAGE:
		chg->fault_latched |= chg->sample.batsns_mv >= 4200 ?
			Z1_FAULT_BATTERY_OV : Z1_FAULT_INPUT_OV;
		goto stop;
	case Z1_OVERCURRENT:
		chg->oc.candidate = chg->mode == Z1_PROTECT && !chg->allow_2wire &&
			!chg->oc.retried &&
			(chg->verified_cs == Z1_CS_VTH_200MA ||
			 chg->verified_cs == Z1_CS_VTH_450MA) &&
			chg->sample.isense_mv > chg->sample.batsns_mv &&
			z1_oc_disputed(chg->diag_bat, chg->diag_is);
		chg->oc.since = 0;
		chg->fault_latched |= Z1_FAULT_OC_PAUSE;
		goto stop;
	case Z1_TIMEOUT:
	case Z1_UNDERVOLTAGE:
	case Z1_SENSOR_ERROR:
		chg->fault_latched |= Z1_FAULT_HW_STOP;
		goto stop;
	case Z1_CHARGE:
		break;
	default:
		goto stop;
	}
	if (!chg->charging) {
		if (chg->sample.valid) {
			chg->pre_enable_mv = chg->sample.batsns_mv;
			chg->step_ir_pending = true;
		}
		chg->disable_pending = true;
		ret = z1_charger_enable(chg);
		if (ret)
			goto failed;
		chg->charging = true;
		chg->trace_pos = chg->trace_count = 0;
		chg->disable_pending = false;
		return;
	}
	{
		int want_cs = z1_effective_cs_code(&chg->session);
		int cur_cs = chg->applied_cs_code ? chg->applied_cs_code : Z1_CS_VTH_450MA;
		int target_mv, want_cv;

		z1_effective_limits(&chg->session, &chg->sample, chg->mode,
				    &target_mv, &want_cv);
		if (chg->applied_cv_code && chg->applied_cv_code != want_cv) {
			ret = regmap_update_bits(chg->regmap, MT6323_CHR_CON3,
						 Z1_CHR_CON3_VBAT_CV_VTH_MASK,
						 want_cv);
			if (ret)
				goto failed;
			chg->applied_cv_code = want_cv;
			dev_info(chg->dev, "dynamic CV -> %d mV (code=%d)\n",
				 target_mv, want_cv);
		}
		if (cur_cs != want_cs) {
			ret = regmap_update_bits(chg->regmap, MT6323_CHR_CON4,
						 Z1_CHR_CON4_CS_VTH_MASK, want_cs);
			if (ret)
				goto failed;
			chg->applied_cs_code = want_cs;
			dev_info(chg->dev,
				 "dynamic CS_VTH -> %d mA (code=%d I_bat=%d mA)\n",
				 z1_cs_code_to_ma(want_cs),
				 want_cs,
				 (chg->sample.isense_mv - chg->sample.batsns_mv) * 5);
		}
	}
	ret = z1_charger_verify(chg);
	if (!ret)
		ret = z1_charger_feed_wdt(chg);
	if (!ret)
		return;
failed:
	chg->last_error = ret;
	chg->fault_latched |= Z1_FAULT_HW_STOP;
stop:
	if (chg->charging || chg->disable_pending || (c0 & enables)) {
		if (z1_charger_disable(chg))
			chg->fault_latched |= Z1_FAULT_HW_STOP;
		if (chg->decision != Z1_RELAX)
			dev_warn(chg->dev,
				 "charge stop: dec=%d faults=%#x err=%d CON0=%04x batsns=%d isense=%d vcdt=%d baton=%d bat_temp=%d pmic=%d cpu=%d\n",
				 chg->decision, chg->fault_latched, chg->last_error, c0,
				 chg->sample.batsns_mv, chg->sample.isense_mv,
				 chg->sample.vcdt_mv, chg->sample.baton_mv,
				 chg->sample.bat_temp_mv, chg->sample.pmic_mc,
				 chg->sample.cpu_mc);
		if (chg->decision == Z1_OVERCURRENT) {
			if (!chg->disable_pending && !chg->charging) {
				unsigned int left;

				chg->off_checks = 3;
				for (left = chg->trace_count; left; left--) {
					unsigned int pos = (chg->trace_pos + 5 - left) % 5;

					dev_info(chg->dev,
						 "[z1trip] ms=%llu prev_cs=%d requested=%d bat=%d is=%d vcdt=%d trim_ok=%d trim_ma=%d\n",
						 (unsigned long long)chg->recent[pos].ms,
						 chg->recent[pos].verified, chg->recent[pos].request,
						 chg->recent[pos].bat, chg->recent[pos].sense,
						 chg->recent[pos].vcdt, chg->recent[pos].quiet,
						 chg->recent[pos].filtered);
				}
			}
			dev_warn_ratelimited(chg->dev,
				"overcurrent paired BAT/IS mV=%d/%d,%d/%d,%d/%d pending=%d pair_us=%u,%u,%u\n",
				chg->diag_bat[0], chg->diag_is[0],
				chg->diag_bat[1], chg->diag_is[1],
				chg->diag_bat[2], chg->diag_is[2], chg->disable_pending,
				chg->pair_us[0], chg->pair_us[1], chg->pair_us[2]);
		}
	}
	if (chg->decision != Z1_HOLD && chg->decision != Z1_COMPLETE &&
	    chg->decision != Z1_RELAX)
		z1_reset_eoc(&chg->session);
}

static int z1_charger_health(struct z1_charger *chg)
{
	if (chg->fault_latched & (Z1_FAULT_INPUT_OV | Z1_FAULT_BATTERY_OV))
		return POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	if (chg->fault_latched & Z1_FAULT_BATTERY_ABSENT)
		return POWER_SUPPLY_HEALTH_NO_BATTERY;
	if (chg->decision == Z1_TIMEOUT)
		return POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE;
	if (chg->decision == Z1_OVERCURRENT)
		return POWER_SUPPLY_HEALTH_OVERCURRENT;
	if (chg->decision == Z1_UNDERVOLTAGE || chg->decision == Z1_LOW_INPUT)
		return POWER_SUPPLY_HEALTH_UNDERVOLTAGE;
	if (chg->fault_latched || chg->disable_pending || chg->last_error)
		return POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
	if (chg->decision == Z1_COLD)
		return POWER_SUPPLY_HEALTH_COLD;
	if (chg->decision == Z1_HOT)
		return POWER_SUPPLY_HEALTH_OVERHEAT;
	if (!chg->calibrated || chg->mode == Z1_DUMMY || !chg->sample.valid)
		return POWER_SUPPLY_HEALTH_UNKNOWN;
	return POWER_SUPPLY_HEALTH_GOOD;
}

static int z1_charger_get_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	struct z1_charger *chg = power_supply_get_drvdata(psy);
	bool online = chg->online;
	unsigned int c0;
	int mv;
	int ret;

	switch (psp) {
	case POWER_SUPPLY_PROP_HEALTH:
		mutex_lock(&chg->lock);
		val->intval = z1_charger_health(chg);
		mutex_unlock(&chg->lock);
		return 0;
	case POWER_SUPPLY_PROP_TEMP:
		mutex_lock(&chg->lock);
		ret = -ENODATA;
		/* The full charging sample is invalid while unplugged. Read
		 * BATON1 independently, never mark the charge sample valid. */
		if (!chg->online && !chg->stopping && !chg->charging &&
		    !chg->disable_pending && chg->calibrated && !chg->fault_latched &&
		    !chg->allow_2wire && !z1_charger_read_online(chg, &online) && !online) {
			int temp = z1_ntc_decic(z1_adc_mv(chg->chan_baton));

			if (temp != INT_MIN) {
				val->intval = temp;
				ret = 0;
			}
		} else if (chg->online && chg->sample.valid && chg->calibrated &&
			   !chg->fault_latched) {
			val->intval = chg->sample.temp_decic;
			ret = 0;
		}
		mutex_unlock(&chg->lock);
		return ret;
	case POWER_SUPPLY_PROP_STATUS:
		mutex_lock(&chg->lock);
		ret = regmap_read(chg->regmap, MT6323_CHR_CON0, &c0);
		if (!ret) {
			if (!(c0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT)))
				val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			else if (chg->decision == Z1_COMPLETE && !chg->disable_pending &&
				 !chg->fault_latched && !(c0 & (Z1_CHR_CON0_CHR_EN |
				 Z1_CHR_CON0_CSDAC_EN)))
				val->intval = POWER_SUPPLY_STATUS_FULL;
			else if ((chg->charging && !chg->disable_pending &&
				 (c0 & (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) ==
				 (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) ||
				 (chg->decision == Z1_RELAX && !chg->disable_pending &&
				 !chg->fault_latched))
				val->intval = POWER_SUPPLY_STATUS_CHARGING;
			else
				val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
		}
		mutex_unlock(&chg->lock);
		return ret;
	case POWER_SUPPLY_PROP_PRESENT:
	case POWER_SUPPLY_PROP_ONLINE:
		/* Read the live bit, fall back to the cached state on error
		 * so the framework still gets a sane answer off the poll
		 * work. */
		mutex_lock(&chg->lock);
		ret = z1_charger_read_online(chg, &online);
		mutex_unlock(&chg->lock);
		if (ret) {
			dev_err_once(chg->dev,
				     "RGS_CHRDET read failed: %d (cached %d)\n",
				     ret, chg->online);
			online = chg->online;
		}
		val->intval = online ? 1 : 0;
		return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		mutex_lock(&chg->lock);
		ret = chg->online && chg->charging && chg->decision == Z1_CHARGE &&
			!chg->fault_latched && !chg->last_error && !chg->disable_pending &&
			!chg->stopping && !chg->suspended && chg->sample.valid &&
			chg->last_ocv_uv > 0 &&
			div_u64(ktime_get_boottime_ns(), 1000000) - chg->ocv_sample_ms <= 1500 ?
			0 : -ENODATA;
		if (!ret)
			val->intval = chg->last_ocv_uv;
		mutex_unlock(&chg->lock);
		return ret;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		mutex_lock(&chg->lock);
		/* A fault freezes the trip sample. It is not live current. */
		ret = chg->online && chg->charging && chg->sample.valid &&
			!chg->fault_latched && !chg->disable_pending &&
			chg->sample.batsns_mv > 0 && chg->sample.isense_mv > 0 ?
			0 : -ENODATA;
		if (!ret)
			val->intval = (chg->sample.isense_mv - chg->sample.batsns_mv) * 5000;
		mutex_unlock(&chg->lock);
		return ret;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		if (!chg->have_vcdt)
			return -ENODATA;
		mutex_lock(&chg->lock);
		ret = z1_charger_read_vcdt_mv(chg, &mv);
		mutex_unlock(&chg->lock);
		if (ret)
			return ret;
		/* power_supply ABI: uV. Value is the VCDT tap voltage. */
		val->intval = (s64)mv * 1000;
		return 0;
	default:
		return -EINVAL;
	}
}

static const enum power_supply_property z1_charger_props[] = {
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_CURRENT_NOW,
};

static const struct power_supply_desc z1_charger_desc = {
	.name		= z1_charger_psy_name,
	.type		= POWER_SUPPLY_TYPE_USB,
	.properties	= z1_charger_props,
	.num_properties	= ARRAY_SIZE(z1_charger_props),
	.get_property	= z1_charger_get_property,
};

static void z1_charger_poll_work(struct work_struct *work)
{
	struct z1_charger *chg = container_of(to_delayed_work(work),
					      struct z1_charger, poll_work);
	bool unplugged;

	mutex_lock(&chg->lock);
	if (chg->suspended) {
		mutex_unlock(&chg->lock);
		return;
	}
	unplugged = z1_charger_update(chg);
	if (!chg->first_poll_logged) {
		chg->first_poll_logged = true;
		z1_charger_early_snapshot(chg, "first-poll", 0);
	}
	mutex_unlock(&chg->lock);
	if (unplugged)
		z1_charger_log_unplug(chg);
	/* A separate high-priority worker pool reduces competition with boot I/O
	 * for the 4 s charger watchdog. It is not a real-time feed guarantee.
	 */
	queue_delayed_work(system_highpri_wq, &chg->poll_work,
			      msecs_to_jiffies(Z1_CHARGER_POLL_MS));
}

static irqreturn_t z1_charger_irq_thread(int irq, void *data)
{
	struct z1_charger *chg = data;
	bool unplugged;

	mutex_lock(&chg->lock);
	if (chg->suspended) {
		pm_system_wakeup();
		mutex_unlock(&chg->lock);
		return IRQ_HANDLED;
	}
	unplugged = z1_charger_update(chg);
	mutex_unlock(&chg->lock);
	if (unplugged)
		z1_charger_log_unplug(chg);

	return IRQ_HANDLED;
}

static int z1_parse_mode(const char *name)
{
	int index;

	for (index = 0; index < ARRAY_SIZE(z1_profiles); index++)
		if (sysfs_streq(name, z1_profiles[index].name))
			return index;
	return -EINVAL;
}

static ssize_t charge_mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct z1_charger *chg = power_supply_get_drvdata(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%s\n", z1_profiles[READ_ONCE(chg->mode)].name);
}

static ssize_t charge_mode_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct z1_charger *chg = power_supply_get_drvdata(dev_get_drvdata(dev));
	int mode = z1_parse_mode(buf);
	int ret = 0;

	if (mode < 0 || mode == Z1_DUMMY)
		return -EINVAL;
	mutex_lock(&chg->lock);
	if (chg->suspended || chg->stopping || chg->mode == Z1_DUMMY) {
		ret = -EPERM;
	} else if (chg->mode != mode) {
		if (chg->fault_latched || chg->disable_pending) {
			ret = -EBUSY;
		} else if (chg->charging && z1_charger_disable(chg)) {
			chg->fault_latched |= Z1_FAULT_HW_STOP;
			ret = -EIO;
		} else {
			WRITE_ONCE(chg->mode, mode);
			chg->session.full = false;
			chg->session.hold = false;
			z1_reset_eoc(&chg->session);
			chg->decision = Z1_IDLE;
			mod_delayed_work(system_highpri_wq, &chg->poll_work, 0);
		}
	}
	mutex_unlock(&chg->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(charge_mode);

static ssize_t charge_diag_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char *const reasons[] = {
		"idle", "charging", "relax", "uncalibrated", "sensor-error", "cold", "hot",
		"input-low", "hold", "full", "overvoltage", "undervoltage",
		"overcurrent", "timeout",
	};
	static const char *const grades[] = {
		"unknown", "good", "aged", "critical",
	};
	struct z1_charger *chg = power_supply_get_drvdata(dev_get_drvdata(dev));
	struct z1_sample *sample = &chg->sample;
	const struct z1_profile *profile;
	int target_mv, cv_code;
	ssize_t length;

	mutex_lock(&chg->lock);
	profile = &z1_profiles[chg->mode];
	z1_effective_limits(&chg->session, sample, chg->mode, &target_mv, &cv_code);
	length = sysfs_emit(buf,
		"mode=%s calibrated=%d online=%d charging=%d pending=%d faults=%#x error=%d last_policy=%s target_mv=%d cv_code=%d valid=%d batsns_mv=%d isense_mv=%d vcdt_mv=%d baton1_mv=%d bat_temp_mv=%d pmic_mc=%d cpu_mc=%d charge_ms=%llu cv_ms=%llu max_wdt_gap_ms=%llu dc_ir_mohm=%d esr_grade=%s two_wire=%d cs_code=%d cpu_budget_khz=%d ir_confirmed_mohm=%d ir_windows=%d trim_ok=%d trim_ma=%d oc_candidate=%d oc_quiet_ms=%llu oc_retry_used=%d est_ir_mohm=%d\n",
		profile->name, chg->calibrated, chg->online, chg->charging,
		chg->disable_pending, chg->fault_latched, chg->last_error,
		reasons[chg->decision], target_mv, cv_code,
		sample->valid, sample->batsns_mv, sample->isense_mv, sample->vcdt_mv,
		sample->baton_mv, sample->bat_temp_mv, sample->pmic_mc, sample->cpu_mc,
		chg->session.charge_ms, chg->session.cv_ms, chg->max_wdt_gap_ms,
		chg->session.dc_ir_mohm, grades[chg->session.esr_grade],
		sample->two_wire_fallback, z1_effective_cs_code(&chg->session),
		chg->cpu_cap, chg->session.confirmed_ir, chg->session.ir_count,
		sample->quiet, sample->avg_ma,
		chg->oc.candidate && chg->fault_latched == Z1_FAULT_OC_PAUSE,
		chg->oc.candidate && chg->fault_latched == Z1_FAULT_OC_PAUSE &&
		chg->oc.since ? chg->oc.last - chg->oc.since : 0ULL, chg->oc.retried,
		z1_effective_ir_mohm(chg));
	mutex_unlock(&chg->lock);
	return length;
}
static DEVICE_ATTR_RO(charge_diag);

static struct attribute *z1_attrs[] = {
	&dev_attr_charge_mode.attr,
	&dev_attr_charge_diag.attr,
	NULL,
};
ATTRIBUTE_GROUPS(z1);

/* Live status after LK handoff, not a latched reset reason. No writes. */
static void z1_boot_rails(struct z1_charger *chg)
{
	unsigned int pg = 0, oc0 = 0, oc1 = 0, cs = 0;
	int a, b, c, d;

	a = regmap_read(chg->regmap, MT6323_PGSTATUS, &pg);
	b = regmap_read(chg->regmap, MT6323_OCSTATUS0, &oc0);
	c = regmap_read(chg->regmap, MT6323_OCSTATUS1, &oc1);
	d = regmap_read(chg->regmap, MT6323_CHRSTATUS, &cs);
	dev_info(chg->dev, "[z1rails] post-handoff pg=%04x oc=%04x/%04x chr=%04x rc=%d,%d,%d,%d\n",
		 pg, oc0, oc1, cs, a, b, c, d);
}

static int z1_charger_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct z1_charger *chg;
	struct power_supply_config cfg = {};
	unsigned int dump0 = 0;
	unsigned int irq_flags;
	int irq, ret, mode;

	chg = devm_kzalloc(dev, sizeof(*chg), GFP_KERNEL);
	if (!chg)
		return -ENOMEM;

	chg->dev = dev;
	mutex_init(&chg->lock);
	platform_set_drvdata(pdev, chg);

	/* Same regmap chain as mt6323-auxadc: MFD child -> parent is the
	 * mt6397-pmic platform device whose regmap is the pwrap map. */
	chg->regmap = dev_get_regmap(dev->parent->parent, NULL);
	if (!chg->regmap)
		return dev_err_probe(dev, -ENODEV, "failed to get PMIC regmap\n");
	ret = regmap_read(chg->regmap, MT6323_CHR_CON0, &dump0);
	chg->online = !ret && (dump0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT));
	z1_charger_probe_handoff(chg, ret, dump0);
	z1_boot_rails(chg);
	mode = z1_parse_mode(z1_boot_mode);
	if (of_property_read_bool(of_chosen, "z1,dummy-supply") || mode < 0)
		mode = Z1_DUMMY;
	chg->mode = mode;
	chg->allow_2wire = z1_allow_2wire;
	chg->calibrated = mode != Z1_DUMMY &&
		of_property_read_bool(dev->of_node, "z1,verified-baton1-10k-200mohm");
	dev_info(dev, "initial CHR_CON0=%04x mode=%s calibrated=%d\n",
		 dump0, z1_profiles[mode].name, chg->calibrated);

	/* VCDT AUXADC channel is optional: online works without it and only
	 * POWER_SUPPLY_PROP_VOLTAGE_NOW is lost.  Defer properly if the
	 * auxadc provider is not registered yet. */
	chg->chan_vcdt = devm_iio_channel_get(dev, "vcdt");
	if (IS_ERR(chg->chan_vcdt)) {
		ret = PTR_ERR(chg->chan_vcdt);
		if (ret == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		chg->chan_vcdt = NULL;
		dev_info(dev, "no VCDT iio channel (%d), online-only\n", ret);
	} else {
		chg->have_vcdt = true;
	}

	/* Optional on older DTs; direct BATSNS keeps unplug diagnostics valid
	 * even if adc-battery has not registered (or is being removed). */
	chg->chan_batsns = devm_iio_channel_get(dev, "batsns");
	if (IS_ERR(chg->chan_batsns)) {
		ret = PTR_ERR(chg->chan_batsns);
		if (ret == -EPROBE_DEFER)
			return ret;
		chg->chan_batsns = NULL;
	}

	chg->chan_isense = devm_iio_channel_get(dev, "isense");
	chg->chan_baton = devm_iio_channel_get(dev, "baton1");
	chg->chan_bat_temp = devm_iio_channel_get(dev, "bat-temp");
	if (PTR_ERR_OR_ZERO(chg->chan_isense) == -EPROBE_DEFER ||
	    PTR_ERR_OR_ZERO(chg->chan_baton) == -EPROBE_DEFER ||
	    PTR_ERR_OR_ZERO(chg->chan_bat_temp) == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (IS_ERR(chg->chan_isense))
		chg->chan_isense = NULL;
	if (IS_ERR(chg->chan_baton))
		chg->chan_baton = NULL;
	if (IS_ERR(chg->chan_bat_temp))
		chg->chan_bat_temp = NULL;
	ret = devm_delayed_work_autocancel(dev, &chg->poll_work, z1_charger_poll_work);
	if (ret)
		return ret;
	cfg.attr_grp = z1_groups;
	cfg.fwnode = dev_fwnode(dev);
	cfg.drv_data = chg;
	mutex_lock(&chg->lock);
	chg->psy = devm_power_supply_register(dev, &z1_charger_desc, &cfg);
	mutex_unlock(&chg->lock);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy),
				     "failed to register USB power_supply\n");

	/* PMIC CHRDET IRQ (hwirq 10) is optional: the mt6397 irq domain has
	 * no explicit xlate so the default takes specifier[0] as hwirq
	 * (kernel/irq/irqdomain.c, irq_domain_xlate fallback). */
	irq = of_irq_get(dev->of_node, 0);
	if (irq > 0) {
		ret = of_property_read_u32_index(dev->of_node, "interrupts",
						 1, &irq_flags);
		if (ret || irq_flags == IRQ_TYPE_NONE)
			irq_flags = IRQ_TYPE_LEVEL_HIGH;

		ret = devm_request_threaded_irq(dev, irq, NULL,
						z1_charger_irq_thread,
						IRQF_ONESHOT | irq_flags,
						"z1-charger", chg);
		if (ret) {
			dev_warn(dev,
				 "CHRDET irq %d request failed: %d, polling only\n",
				 irq, ret);
		} else {
			chg->cable_irq = irq;
			dev_info(dev, "CHRDET irq %d armed\n", irq);
		}
	} else {
		dev_warn(dev, "no CHRDET irq in DT, polling only\n");
	}
	/* Resolve charge policy immediately; ONLINE remains the live cable bit. */
	queue_delayed_work(system_highpri_wq, &chg->poll_work, 0);

	return 0;
}

static const struct of_device_id z1_charger_of_match[] = {
	{ .compatible = "z1,mt6323-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, z1_charger_of_match);

static void z1_charger_stop(struct z1_charger *chg)
{
	int attempt;

	/* Block IRQ-driven enable before cancelling the polling worker. */
	mutex_lock(&chg->lock);
	chg->stopping = true;
	mutex_unlock(&chg->lock);
	cancel_delayed_work_sync(&chg->poll_work);
	mutex_lock(&chg->lock);
	for (attempt = 0; attempt < 3; attempt++)
		if (!z1_charger_disable(chg))
			break;
	mutex_unlock(&chg->lock);
}

static void z1_charger_remove(struct platform_device *pdev)
{
	struct z1_charger *chg = platform_get_drvdata(pdev);

	z1_charger_stop(chg);
	if (chg->cpu_policy) {
		freq_qos_remove_request(&chg->cpu_req);
		cpufreq_cpu_put(chg->cpu_policy);
	}
}

static void z1_charger_shutdown(struct platform_device *pdev)
{
	z1_charger_stop(platform_get_drvdata(pdev));
}

/* Never pause the charge watchdog. Allow suspend only with a working
 * cable IRQ and a hardware-confirmed idle, unplugged charger. */
static bool z1_suspend_idle(struct z1_charger *chg, unsigned int con0)
{
	return chg->cable_irq > 0 && !chg->online && !chg->charging &&
	       !chg->stopping && !chg->disable_pending && !chg->fault_latched &&
	       !chg->last_error && !chg->have_wdt_timestamp &&
	       !(con0 & (BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT) |
			 Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN));
}

static int z1_charger_suspend(struct device *dev)
{
	struct z1_charger *chg = dev_get_drvdata(dev);
	unsigned int con0;
	int ret = -EBUSY;

	mutex_lock(&chg->lock);
	if (!z1_suspend_idle(chg, 0))
		goto out;
	ret = enable_irq_wake(chg->cable_irq);
	if (ret)
		goto out;
	ret = regmap_read(chg->regmap, MT6323_CHR_CON0, &con0);
	if (ret || !z1_suspend_idle(chg, con0)) {
		disable_irq_wake(chg->cable_irq);
		ret = ret ?: -EBUSY;
		goto out;
	}
	chg->suspended = true;
out:
	mutex_unlock(&chg->lock);
	if (!ret)
		cancel_delayed_work_sync(&chg->poll_work);
	return ret;
}

static int z1_charger_resume(struct device *dev)
{
	struct z1_charger *chg = dev_get_drvdata(dev);

	mutex_lock(&chg->lock);
	if (chg->suspended) {
		disable_irq_wake(chg->cable_irq);
		chg->suspended = false;
		mod_delayed_work(system_highpri_wq, &chg->poll_work, 0);
	}
	mutex_unlock(&chg->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(z1_charger_pm, z1_charger_suspend, z1_charger_resume);

static struct platform_driver z1_charger_driver = {
	.driver = {
		.name = "z1-charger",
		.of_match_table = z1_charger_of_match,
		.pm = pm_sleep_ptr(&z1_charger_pm),
	},
	.probe = z1_charger_probe,
	.remove = z1_charger_remove,
	.shutdown = z1_charger_shutdown,
};
module_platform_driver(z1_charger_driver);

MODULE_AUTHOR("Z1 mainline bring-up");
MODULE_DESCRIPTION("MT6323 USB charger detect + charge enable (vendor-extracted register map) for Z1");
MODULE_LICENSE("GPL");
