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
 * Charging control (2026-11-01, vendor-extracted bit map, no guessed bits)
 * -------------------------------------------------------------------
 * The Z1 charger is the MT6323 built-in linear charger; charging only ever
 * happened in LK power-off mode before this.  The enable sequence and every
 * register/bit below are copied from the vendor 3.4.67 MT6572 kernel
 * charging_hw_pmic.c (archived: mainline_recon/vendor_ref_mt6323_charger/,
 * source Intelinsidecom/kernel_ckpt72_w_kk-mt6572 branch main):
 *
 *   charging_enable(TRUE):  CSDAC_DLY=4, CSDAC_STP=1 (CHR_CON21),
 *     CSDAC_STP_INC=1, CSDAC_STP_DEC=2 (CHR_CON20), CS_EN (CHR_CON2.3),
 *     HWCV_EN (CHR_CON23.6), VBAT_CV_EN (CHR_CON2.1), CSDAC_EN (CHR_CON0.3),
 *     CHR_EN (CHR_CON0.4, master), CV=4.2V (CHR_CON3 VBAT_CV_VTH=0),
 *     CC=450mA (CHR_CON4 CS_VTH=12; vendor table index 12).
 *   CHRWDT: CHR_CON13 TD[3:0]=0 (4 s), EN.4, WR.8; CHR_CON15 INT_EN.0,
 *     FLAG_WR.1.  The watchdog must be re-fed faster than 4 s or the
 *     hardware cuts charging by itself -- the 2 s poll work is the feed
 *     heartbeat (2x margin), so driver death also stops charging (safe).
 *   HW init (vendor charging_hw_init): VBAT_OV_EN + VBAT_OV_VTH=1 (4.3 V)
 *     CHR_CON6, VCDT_HV_EN CHR_CON0.0, USBDL force-exit CHR_CON16.2/.3,
 *     BC11 reset CHR_CON18.0/.1, CSDAC_MODE CHR_CON23.2, BATON_EN CHR_CON7.0,
 *     ULC_DET_EN CHR_CON23.7, LOW_ICH_DB CHR_CON22[5:0]=1.
 *   disable (vendor FALSE branch): CHR_CON15 INT_EN/FLAG_WR=0,
 *     CHR_CON13 EN=0, CHR_CON0 CSDAC_EN/CHR_EN=0, CHR_CON23 HWCV_EN=0.
 *
 * Safety rails: CV 4.2 V + HW VBAT_OV 4.3 V + WDT kept armed + 450 mA
 * start current (USB-port conservative). Unreadable or out-of-range TEMP
 * blocks charging. The battery provider currently reports a fixed 25 C;
 * real NTC calibration and temperature protection are still unverified.
 * RGS input/battery overvoltage, missing battery, and an unexpected hardware
 * charge stop latch until USB removal; polling must not override a HW stop.
 * Suspend can stop the feed: watchdog expiry stops charging, requiring
 * unplug/replug. There is no suspend charging guarantee in this driver.
 */

#include <linux/workqueue.h>
#include <linux/devm-helpers.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mfd/mt6323/registers.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>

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
#define Z1_CV_VTH_4V2			0	/* VBAT_CV_VTH idx0 = 4.2 V */
#define Z1_CS_VTH_450MA			12	/* CS_VTH idx12 = 450 mA */
#define Z1_VBAT_OV_VTH_4V3		1	/* vendor: 4.3 V */

/* TEMP uses tenths of a degree C. Never reinterpret an out-of-range value
 * as permission to charge: it may be a real hot/cold pack or invalid units.
 * The current battery provider's fixed TEMP=250 is not a measured thermal
 * safeguard. NTC calibration remains separate, pending board evidence.
 */
#define Z1_TEMP_MIN			0	/* 0 degC */
#define Z1_TEMP_MAX			500	/* 50.0 degC */

enum z1_temp_gate {
	Z1_TEMP_OK = 0,		/* in window: gate verdict applies */
	Z1_TEMP_NO_SENSOR,	/* unreadable: fail-safe, no charge */
	Z1_TEMP_COLD,
	Z1_TEMP_HOT,
};

/* Name of the generic-adc-battery psy on this device (board-verified:
 * /sys/class/power_supply/battery/). */
#define Z1_BATTERY_PSY_NAME		"battery"

#define Z1_CHARGER_POLL_MS		2000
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
	struct device *dev;
	struct regmap *regmap;
	struct power_supply *psy;
	struct iio_channel *chan_vcdt;
	struct iio_channel *chan_batsns;
	struct notifier_block battery_nb;
	struct power_supply *bat_psy;	/* "battery", for the temp gate */
	struct delayed_work poll_work;
	bool online;
	bool have_vcdt;
	bool charging;			/* charge enable bits applied */
	bool disable_pending;		/* stop/cleanup must complete before enabling */
	bool stopping;			/* remove/shutdown: never enable again */
	bool ready;			/* inherited charge state has been handled */
	unsigned int fault_latched;	/* reset only on a successful offline read */
	int last_error;			/* latest control/status bus failure */
	int temp_gate;			/* last battery TEMP verdict */
	bool have_wdt_timestamp;
	u64 last_wdt_ms;
	u64 max_wdt_gap_ms;
	/* serialize regmap access from irq thread + poll work */
	struct mutex lock;
};

static const char *const z1_charger_psy_name = "usb"; /* std name so the A9 health HAL isPowered() sees the charger */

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
		/* High-ESR batteries under 450mA LK/precharge load can assert
		 * CON6[VBAT_OV_DET] while cell OCV is ~3.88V; latching an
		 * unplug-only lockout here starves VSYS and browns out boot.
		 * Rely on MT6323 HWCV (4.2V) + VBAT_OV_EN (4.3V) and BATSNS
		 * monitoring instead.
		 */
		dev_warn_ratelimited(chg->dev,
			"CON6 VBAT_OV_DET set (CON0=%04x CON6=%04x); relying on HW OV/CV\n",
			*c0, c6);
	ret = regmap_read(chg->regmap, MT6323_CHR_CON7, &c7);
	if (ret)
		goto read_error;
	chg->last_error = 0;
	/* A disabled BATON detector has no usable absence verdict. Enable
	 * checks again after hw_init enables it, before setting CHR_EN.
	 */
	if ((c7 & (Z1_CHR_CON7_BATON_EN | Z1_CHR_CON7_BATON_UNDET)) ==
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

static bool z1_charger_update(struct z1_charger *chg)
{
	bool was_charging = chg->charging;
	bool online;
	int ret;

	if (chg->stopping)
		return false;

	ret = z1_charger_read_online(chg, &online);
	if (ret) {
		chg->last_error = ret;
		dev_err_ratelimited(chg->dev, "RGS_CHRDET read failed: %d\n", ret);
		if (chg->charging || chg->disable_pending)
			z1_charger_disable(chg);
		if (was_charging != chg->charging)
			power_supply_changed(chg->psy);
		return false;
	}

	/* Charge policy + watchdog heartbeat ride on the same tick as the
	 * detection update (2 s poll, or immediately on the CHRDET IRQ). */
	z1_charger_apply(chg, online);

	if (online != chg->online) {
		dev_info(chg->dev, "charger %s (RGS_CHRDET CHR_CON0[5] -> %d)\n",
			 online ? "plugged" : "unplugged", online);
		chg->online = online;
		power_supply_changed(chg->psy);
		return !online;
	}

	if (was_charging != chg->charging)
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

/* Vendor charging_enable() TRUE branch + CV/CC setpoints, bit for bit. */
static int z1_charger_enable(struct z1_charger *chg)
{
	struct regmap *map = chg->regmap;
	unsigned int c0 = 0, c8;
	int i, ret;

	if (chg->fault_latched)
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
	ret = z1_charger_hw_init(chg);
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
	ret = regmap_update_bits(map, MT6323_CHR_CON3,
				  Z1_CHR_CON3_VBAT_CV_VTH_MASK,
				  Z1_CV_VTH_4V2);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON4,
				  Z1_CHR_CON4_CS_VTH_MASK,
				  Z1_CS_VTH_450MA);
	if (ret)
		return ret;
	ret = regmap_update_bits(map, MT6323_CHR_CON10,
				  Z1_CHR_CON10_PCHR_FLAG_EN,
				  Z1_CHR_CON10_PCHR_FLAG_EN);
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

	/* Every retry has a readback, including the final master write. */
	for (i = 0; i < 3; i++) {
		ret = z1_charger_check_faults(chg, &c0);
		if (ret)
			return ret;
		if (!(c0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT)))
			return -ENODEV;
		if ((c0 & (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) ==
		    (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN))
			break;
		if (i == 2) {
			dev_err_ratelimited(chg->dev,
				"charge enable did not stick (CHR_CON0=0x%04x)\n", c0);
			return -EIO;
		}
		ret = regmap_update_bits(map, MT6323_CHR_CON0,
					 Z1_CHR_CON0_CSDAC_EN | Z1_CHR_CON0_CHR_EN,
					 Z1_CHR_CON0_CSDAC_EN | Z1_CHR_CON0_CHR_EN);
		if (ret)
			return ret;
	}

	if (!regmap_read(map, MT6323_CHR_CON8, &c8))
		dev_info(chg->dev,
			 "charging ENABLED (CV 4.2V CC 450mA): CHR_CON0=0x%04x CHR_CON8(CSDAC)=0x%04x\n",
			 c0, c8);
	z1_charger_record_feed(chg);
	return 0;
}

/* Confirm the master enable is off before disarming its watchdog. */
static int z1_charger_disable(struct z1_charger *chg)
{
	struct regmap *map = chg->regmap;
	unsigned int c0;
	int ret;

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

/* Temperature gate against the battery psy.  Returns the gate state and
 * leaves the raw TEMP reading in *temp (for logging). */
static enum z1_temp_gate z1_charger_temp_check(struct z1_charger *chg,
					       int *temp)
{
	union power_supply_propval val;
	int ret;

	if (!chg->bat_psy)
		return Z1_TEMP_NO_SENSOR;
	ret = power_supply_get_property(chg->bat_psy,
					POWER_SUPPLY_PROP_TEMP, &val);
	if (ret)
		return Z1_TEMP_NO_SENSOR;
	*temp = val.intval;
	if (*temp >= Z1_TEMP_MIN && *temp <= Z1_TEMP_MAX)
		return Z1_TEMP_OK;
	return *temp < Z1_TEMP_MIN ? Z1_TEMP_COLD : Z1_TEMP_HOT;
}

static void z1_charger_probe_handoff(struct z1_charger *chg, int read_ret,
				     unsigned int dump0)
{
	/*
	 * If LK handed over live USB charging (CHRDET + CHR_EN + CSDAC_EN),
	 * refresh our setpoints and watchdog cleanly without cutting CHR_EN:
	 * dropping CHR_EN even briefly on VBUS-powered / weak-battery boots
	 * may collapse VSYS immediately after probe.
	 */
	if (!read_ret && chg->online &&
	    (dump0 & (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) ==
	    (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) {
		chg->disable_pending = true;
		if (!z1_charger_enable(chg)) {
			chg->charging = true;
			chg->disable_pending = false;
			dev_info(chg->dev,
				 "preserving active LK charger handoff (CHR_CON0=0x%04x)\n",
				 dump0);
			return;
		}
		dev_warn(chg->dev,
			 "LK handoff refresh failed, disabling charger\n");
	}
	chg->disable_pending = true;
	z1_charger_disable(chg);
}

static void z1_charger_heartbeat(struct z1_charger *chg, unsigned int c0)
{
	unsigned int c6 = 0;
	int batsns_uv = 0;
	int ret;

	if (!(c0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT)))
		goto stop;
	/* Do not permanently latch until unplug if HW momentarily drops
	 * CHR_EN (e.g. a 4s WDT scheduling stall under heavy boot I/O): stop
	 * cleanly this cycle and let normal policy re-enable if fault checks
	 * remain clear.
	 */
	if ((c0 & (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) !=
	    (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) {
		dev_warn_ratelimited(chg->dev,
			"hardware cleared charge enable (CON0=%04x); disabling for safe recovery\n",
			c0);
		goto stop;
	}
	ret = regmap_read(chg->regmap, MT6323_CHR_CON6, &c6);
	if (ret) {
		chg->last_error = ret;
		goto stop;
	}
	if ((c6 & Z1_CHR_CON6_VBAT_OV_DET) &&
	    !z1_charger_read_batsns_uv(chg, &batsns_uv) &&
	    batsns_uv >= 4450000) {
		dev_err_ratelimited(chg->dev,
			"sustained VBAT overvoltage (CON6=%04x BATSNS=%d uV); pausing charge\n",
			c6, batsns_uv);
		goto stop;
	}

	/* Already enabled: heartbeat.  If the feed ever fails repeatedly
	 * the 4 s watchdog cuts charging by itself (safe direction). */
	ret = z1_charger_feed_wdt(chg);
	if (ret) {
		chg->last_error = ret;
		dev_err_ratelimited(chg->dev, "watchdog feed failed\n");
		goto stop;
	}
	return;
stop:
	/* Do not feed after a failed stop: leave the armed watchdog as the
	 * final cutoff if register access cannot clear the master bits.
	 */
	z1_charger_disable(chg);
}

/* Called with chg->lock held, once per poll tick (2 s).  Applies the
 * charge policy: enable only with charger present AND battery temperature
 * in window; re-feed the watchdog while charging; take the vendor disable
 * path when the charger leaves or the gate says no. */
static void z1_charger_apply(struct z1_charger *chg, bool online)
{
	unsigned int c0;
	int temp = INT_MIN;

	if (chg->stopping)
		return;

	if (chg->disable_pending && z1_charger_disable(chg))
		return;

	if (!online) {
		if (chg->charging)
			z1_charger_disable(chg);
		/* Caller obtained online=false from a successful CHRDET read. */
		chg->fault_latched = 0;
		return;
	}
	if (chg->fault_latched) {
		if (chg->charging)
			z1_charger_disable(chg);
		return;
	}
	if (z1_charger_check_faults(chg, &c0)) {
		if (chg->charging)
			z1_charger_disable(chg);
		return;
	}

	if (!chg->bat_psy) {
		chg->bat_psy = power_supply_get_by_name(Z1_BATTERY_PSY_NAME);
		if (!chg->bat_psy) {
			/* Keep active LK handoff charging fed while battery psy probes. */
			if (chg->charging)
				z1_charger_heartbeat(chg, c0);
			return;
		}
	}

	chg->temp_gate = z1_charger_temp_check(chg, &temp);
	switch (chg->temp_gate) {
	case Z1_TEMP_NO_SENSOR:
	case Z1_TEMP_COLD:
	case Z1_TEMP_HOT:
		if (chg->charging) {
			dev_warn_ratelimited(chg->dev,
				"battery temperature gate=%d TEMP=%d, stopping charge\n",
				chg->temp_gate, temp);
			z1_charger_disable(chg);
		} else {
			dev_dbg(chg->dev,
				"battery temperature gate=%d TEMP=%d, not charging\n",
				chg->temp_gate, temp);
		}
		return;
	case Z1_TEMP_OK:
		break;
	}

	if (!chg->charging) {
		/* Failure may leave an unknown partial enable: always finish stop. */
		chg->disable_pending = true;
		if (!z1_charger_enable(chg)) {
			chg->charging = true;
			chg->disable_pending = false;
		} else {
			/*
			 * A partly programmed enable may have armed the PMIC
			 * watchdog even though CHR_EN never stuck.
			 */
			z1_charger_disable(chg);
		}
		return;
	}

	z1_charger_heartbeat(chg, c0);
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
	case POWER_SUPPLY_PROP_STATUS:
		mutex_lock(&chg->lock);
		ret = regmap_read(chg->regmap, MT6323_CHR_CON0, &c0);
		if (!ret) {
			if (!(c0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT)))
				val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
			else if (chg->charging && !chg->disable_pending &&
				 (c0 & (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN)) ==
				 (Z1_CHR_CON0_CHR_EN | Z1_CHR_CON0_CSDAC_EN))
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
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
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
	unplugged = z1_charger_update(chg);
	mutex_unlock(&chg->lock);
	if (unplugged)
		z1_charger_log_unplug(chg);
	schedule_delayed_work(&chg->poll_work,
			      msecs_to_jiffies(Z1_CHARGER_POLL_MS));
}

static irqreturn_t z1_charger_irq_thread(int irq, void *data)
{
	struct z1_charger *chg = data;
	bool unplugged;

	mutex_lock(&chg->lock);
	unplugged = z1_charger_update(chg);
	mutex_unlock(&chg->lock);
	if (unplugged)
		z1_charger_log_unplug(chg);

	return IRQ_HANDLED;
}

/* A deferred battery probe must not cost a full 2 s before the first
 * temperature-gated charge attempt. Ignore subsequent battery updates once
 * acquired: USB->battery->USB notification feedback would starve the WDT work.
 */
static int z1_charger_battery_event(struct notifier_block *nb,
				    unsigned long event, void *data)
{
	struct z1_charger *chg = container_of(nb, struct z1_charger, battery_nb);
	struct power_supply *psy = data;

	if (event != PSY_EVENT_PROP_CHANGED ||
	    strcmp(psy->desc->name, Z1_BATTERY_PSY_NAME))
		return NOTIFY_DONE;
	mutex_lock(&chg->lock);
	if (chg->ready && !chg->stopping && !chg->bat_psy)
		mod_delayed_work(system_wq, &chg->poll_work, 0);
	mutex_unlock(&chg->lock);
	return NOTIFY_OK;
}

static void z1_charger_unregister_notifier(void *data)
{
	struct z1_charger *chg = data;

	power_supply_unreg_notifier(&chg->battery_nb);
}

static int z1_charger_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct z1_charger *chg;
	struct power_supply_config cfg = {};
	unsigned int dump0 = 0, dump142;
	unsigned int irq_flags;
	int irq, ret;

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

	/* Give the registered psy the DT identity used by power-supplies. */
	cfg.fwnode = dev_fwnode(dev);
	cfg.drv_data = chg;
	chg->psy = devm_power_supply_register(dev, &z1_charger_desc, &cfg);
	if (IS_ERR(chg->psy))
		return dev_err_probe(dev, PTR_ERR(chg->psy),
				     "failed to register USB power_supply\n");

	ret = devm_delayed_work_autocancel(dev, &chg->poll_work,
					   z1_charger_poll_work);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to alloc poll work\n");

	chg->battery_nb.notifier_call = z1_charger_battery_event;
	ret = power_supply_reg_notifier(&chg->battery_nb);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, z1_charger_unregister_notifier, chg);
	if (ret)
		return ret;

	/* From here probe always succeeds: pending cleanup has a live worker.
	 * Treat inherited LK state as unknown unless cleanly handed off active.
	 */
	ret = regmap_read(chg->regmap, MT6323_CHR_CON0, &dump0);
	if (!ret) {
		chg->online = !!(dump0 & BIT(Z1_CHR_CON0_RGS_CHRDET_SHIFT));
		chg->charging = !!(dump0 & (Z1_CHR_CON0_CHR_EN |
					 Z1_CHR_CON0_CSDAC_EN));
		dev_info(dev, "initial CHR_CON0=0x%04x, online=%d\n",
			 dump0, chg->online);
	} else {
		dev_warn(dev, "initial CHR_CON0 read failed: %d, retrying cleanup\n", ret);
	}
	if (!regmap_read(chg->regmap, MT6323_CHRSTATUS, &dump142))
		dev_info(dev, "initial CHRSTATUS=0x%04x\n", dump142);
	mutex_lock(&chg->lock);
	z1_charger_probe_handoff(chg, ret, dump0);
	mutex_unlock(&chg->lock);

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
			dev_info(dev, "CHRDET irq %d armed\n", irq);
		}
	} else {
		dev_warn(dev, "no CHRDET irq in DT, polling only\n");
	}
	/* Resolve charge policy immediately; ONLINE remains the live cable bit. */
	mutex_lock(&chg->lock);
	chg->ready = true;
	mutex_unlock(&chg->lock);
	schedule_delayed_work(&chg->poll_work, 0);

	return 0;
}

static const struct of_device_id z1_charger_of_match[] = {
	{ .compatible = "z1,mt6323-charger" },
	{ }
};
MODULE_DEVICE_TABLE(of, z1_charger_of_match);

static void z1_charger_stop(struct z1_charger *chg)
{
	/* Block IRQ-driven enable before cancelling the polling worker. */
	mutex_lock(&chg->lock);
	chg->stopping = true;
	mutex_unlock(&chg->lock);
	cancel_delayed_work_sync(&chg->poll_work);
	mutex_lock(&chg->lock);
	z1_charger_disable(chg);
	mutex_unlock(&chg->lock);
}

static void z1_charger_remove(struct platform_device *pdev)
{
	struct z1_charger *chg = platform_get_drvdata(pdev);

	z1_charger_stop(chg);
	if (chg->bat_psy)
		power_supply_put(chg->bat_psy);
}

static void z1_charger_shutdown(struct platform_device *pdev)
{
	z1_charger_stop(platform_get_drvdata(pdev));
}

static struct platform_driver z1_charger_driver = {
	.driver = {
		.name = "z1-charger",
		.of_match_table = z1_charger_of_match,
	},
	.probe = z1_charger_probe,
	.remove = z1_charger_remove,
	.shutdown = z1_charger_shutdown,
};
module_platform_driver(z1_charger_driver);

MODULE_AUTHOR("Z1 mainline bring-up");
MODULE_DESCRIPTION("MT6323 USB charger detect + charge enable (vendor-extracted register map) for Z1");
MODULE_LICENSE("GPL");
