// SPDX-License-Identifier: GPL-2.0
/*
 * MAX77705 read-only battery monitor for the Exynos9810 Note9 (crownlte).
 *
 * Stage 1 of the MAX77705 charger/fuel-gauge port. This driver never writes
 * to the MAX77705. It reads the fuel gauge (I2C 0x36), the charger block
 * (0x69), the PMIC ID (0x66) and one USB-C MCU status register (0x25, which
 * is bound to the exynos9810-max77705-muic driver).
 *
 * int13-fix B1: 0x66 belongs to the PMIC block driver whenever the DT has
 * its node (crownlte-max77705-pmic, hw-1): that client exists from the
 * adapter registration on, so a dummy client here always failed with
 * -EBUSY and the battery never probed. With an owner, the PMIC ID/REV come
 * from the owner's probe-time cache (crownlte_max77705_pmic_id()), nothing
 * here touches 0x66, and the probe defers only until the owner has read
 * them. Without an owner node the old reservation stays. The PMIC ID is
 * informational: no outcome of it fails the probe (the fuel gauge reads
 * below prove the chip answers). From these reads it
 * builds the power_supply devices that the Lineage/Samsung health HAL scans:
 * "battery" (Battery), "ac" (Mains), "usb" (USB) and "wireless" (Wireless).
 * The power_supply core adds a tripless thermal zone named "battery" because
 * "battery" reports POWER_SUPPLY_PROP_TEMP, and one named "ac" when the
 * charger thermistor is wired (DT io-channels "adc-chg-temp").
 *
 * Temperatures come from the SoC ADC thermistors as on 4.9 (sec_battery.c
 * sec_bat_get_temperature_info(), battery,thermal_source = <2> ADC):
 * "adc-temp" = battery NTC, "adc-chg-temp" = charger NTC (4.9 "ac"/TEMP),
 * "adc-usb-temp" = USB connector NTC. Each value is the 4.9 trimmed mean
 * of adc_check_count conversions (sec_adc.c sec_bat_get_adc_data()) mapped
 * through the 4.9 DT table with linear interpolation
 * (sec_bat_get_value_by_adc()). 4.9 also wrote the battery temperature into
 * the fuel gauge TEMP register (CONFIG.TEX=1); this driver does not, so FG
 * TEMP stays stale and is only used if the ADC is not wired.
 *
 * The register conversions and the capacity pipeline follow the 4.9 Samsung
 * drivers (drivers/battery_v2/max77705_fuelgauge.c, max77705_charger.c and
 * sec_battery.c in the crownlte 4.9 tree), so that the battery percentage
 * shown by Lineage matches 4.9:
 *   - SOCREP is scaled by capacity_min/capacity_max (dynamic scale);
 *   - with CAPACITY_TYPE_ATOMIC, the percentage moves by at most 1 per poll;
 *   - with CAPACITY_TYPE_SKIP_ABNORMAL, it never rises while not charging;
 *   - "battery" reports 100 while the charger says FULL.
 *
 * Everything 4.9 did with I2C writes is left out: the battery model and
 * quick-start (fg_reset_soc), CONFIG.TEX, VEMPTY/VALRT, fuel alerts,
 * QRTABLE, auto-discharge, the FG temperature write-back, DesignCap on JIG,
 * the charger initialisation, the watchdog enable and kick, input and charge
 * current, float voltage, OTG and the shutdown register writes. Interrupt
 * registers are not read either, because reading them clears them.
 *
 * Read-only by construction: every bus access goes through mx_read(), which
 * issues I2C_SMBUS_READ transfers only. The write APIs are poisoned below, so
 * a future edit that calls one fails to compile.
 *
 * One exception, off unless the DT has samsung,charger-wdt-kick: the charger
 * watchdog kick of 4.9 max77705_chg_set_wdtmr_kick() (charger.c:227-235,
 * called from max77705_get_charging_health(), :300, i.e. when the charger's
 * HEALTH is read). SBoot leaves fast charge on with
 * CNFG_00.WDTEN=1, and without a kick the charger stops charging after
 * ~80 s (CHG_DTLS 0xb). The kick is a read-modify-write of CNFG_06 (0x69
 * reg 0xbd): bits 1:0 WDTCLR = 01, bits 7:2 as just read. It is sent every
 * 10 s, and only while the supervisor below accepts a sample taken in the
 * same poll; otherwise kicking stops and the watchdog ends charging by
 * itself. The watchdog is never disabled and no other register is written.
 * mx_chg_wdt_kick_write() is the only write and is defined before the
 * poison, with the address, register and value fixed.
 *
 * chg-49 (owner gates G-CHG-CURRENT and G-CHG-CV, DT samsung,chg-current and
 * samsung,chg-cv, both only with the kick; Documentation/crownlte/charger-49.md):
 * 4.9's charging currents and float voltage. mx_chg49_write() (also before
 * the poison) writes one field of CNFG_09 (CHGIN_ILIM), CNFG_02 (CHG_CC),
 * CNFG_03 (TO_ITH) or CNFG_04 (CHG_CV_PRM, 4350 or 4150 mV only), each
 * re-read before and read back after; every managed register is verified
 * before anything is applied. A mismatch or failure lowers the armed fields
 * to safe values (never up) and only lowers from then on; when no safe state
 * can be verified the kick stops and, with G-CHG-RESTART open, CNFG_00 CHG is
 * cleared. The CNFG_00 mode (G-CHG-MODE) is never written by these gates.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/notifier.h>
#include <soc/samsung/crownlte-max77705-pmic.h>
#include <soc/samsung/exynos9810-sleep.h>	/* r4: display power notifier */
#include <linux/iio/iio.h>		/* struct iio_chan_spec: channel number for logs */
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/power/max77705_ro_battery.h>
#include <linux/soc/samsung/exynos9810-max77705-muic.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>

/*
 * The only MAX77705 write in this driver (samsung,charger-wdt-kick): charger
 * slave 0x69, CNFG_06 0xbd, (cnfg06 & ~0x03) | 0x01 = WDTCLR. @cnfg06 is the
 * value read just before; the caller checks bits 7:2 before and after.
 */
#define MX_KICK_ADDR		0x69
#define MX_KICK_REG		0xbd
#define MX_KICK_MASK		0x03
#define MX_KICK_WDTCLR		0x01

static int mx_chg_wdt_kick_write(struct i2c_adapter *adap, u8 cnfg06)
{
	union i2c_smbus_data d = {
		.byte = (cnfg06 & ~MX_KICK_MASK) | MX_KICK_WDTCLR,
	};

	return i2c_smbus_xfer(adap, MX_KICK_ADDR, 0, I2C_SMBUS_WRITE,
			      MX_KICK_REG, I2C_SMBUS_BYTE_DATA, &d);
}

/*
 * int13-fix r2, owner gate G-CHG-RESTART (DT samsung,charger-wdt-restart,
 * absent = closed): the 4.9 recovery of an expired charger watchdog or
 * fast-charge timer, max77705_get_charging_health() (charger.c:343-349:
 * CHG_DTLS 0x08 or 0x0B while charging -> max77705_set_charger_state()
 * DISABLE then ENABLE, i.e. CNFG_00 0xb7 bit 0 CHG cleared, then set). Only
 * that bit: @cnfg00 is the value just read, the result is @cnfg00 with CHG
 * cleared (@on false) or set (@on true).
 */
#define MX_RESTART_REG		0xb7
#define MX_RESTART_CHG		0x01

static int mx_chg_restart_write(struct i2c_adapter *adap, u8 cnfg00, bool on)
{
	union i2c_smbus_data d = {
		.byte = on ? cnfg00 | MX_RESTART_CHG : cnfg00 & ~MX_RESTART_CHG,
	};

	return i2c_smbus_xfer(adap, MX_KICK_ADDR, 0, I2C_SMBUS_WRITE,
			      MX_RESTART_REG, I2C_SMBUS_BYTE_DATA, &d);
}

/*
 * chg-49, owner gates G-CHG-CURRENT / G-CHG-CV: one field of one charger
 * register, @old the value just read. Only these registers and fields, and
 * only values inside 4.9's range: CNFG_09 CHGIN_ILIM (bits 6:0) <= 3000 mA,
 * CNFG_02 CHG_CC (bits 5:0) <= 2850 mA, CNFG_03 TO_ITH (bits 2:0) <= 400 mA,
 * CNFG_04 CHG_CV_PRM (bits 5:0) = 4350 or 4150 mV. Anything else is refused
 * here, whatever the caller asks.
 */
#define MX_C49_REG_CNFG_02	0xb9
#define MX_C49_REG_CNFG_03	0xba
#define MX_C49_REG_CNFG_04	0xbb
#define MX_C49_REG_CNFG_09	0xc0
#define MX_C49_MASK_CC		0x3f
#define MX_C49_MASK_TO		0x07
#define MX_C49_MASK_CV		0x3f
#define MX_C49_MASK_ILIM	0x7f
#define MX_C49_ILIM_MAX		0x77	/* (3000 / 25) - 1 */
#define MX_C49_CC_MAX		0x39	/* 2850 / 50 */
#define MX_C49_TO_MAX		0x05	/* (400 - 150) / 50 */
#define MX_C49_CV_4350		0x13	/* (4350 - 4200) / 10 + 4 */
#define MX_C49_CV_4150		0x03	/* (4150 - 4000) / 50 */

static int mx_chg49_write(struct i2c_adapter *adap, u8 reg, u8 old, u8 mask, u8 field)
{
	union i2c_smbus_data d = { .byte = (old & ~mask) | (field & mask) };
	bool ok;

	switch (reg) {
	case MX_C49_REG_CNFG_09:
		ok = mask == MX_C49_MASK_ILIM && field <= MX_C49_ILIM_MAX;
		break;
	case MX_C49_REG_CNFG_02:
		ok = mask == MX_C49_MASK_CC && field <= MX_C49_CC_MAX;
		break;
	case MX_C49_REG_CNFG_03:
		ok = mask == MX_C49_MASK_TO && field <= MX_C49_TO_MAX;
		break;
	case MX_C49_REG_CNFG_04:
		ok = mask == MX_C49_MASK_CV && (field == MX_C49_CV_4350 || field == MX_C49_CV_4150);
		break;
	default:
		ok = false;
	}
	if (!ok)
		return -EPERM;
	return i2c_smbus_xfer(adap, MX_KICK_ADDR, 0, I2C_SMBUS_WRITE, reg,
			      I2C_SMBUS_BYTE_DATA, &d);
}

#pragma GCC poison i2c_smbus_write_byte i2c_smbus_write_byte_data
#pragma GCC poison i2c_smbus_write_word_data i2c_smbus_write_block_data
#pragma GCC poison i2c_smbus_write_i2c_block_data i2c_master_send
#pragma GCC poison i2c_master_send_dmasafe i2c_transfer __i2c_transfer
#pragma GCC poison i2c_transfer_buffer_flags
#undef I2C_SMBUS_WRITE		/* a macro cannot be poisoned; drop it first */
#pragma GCC poison I2C_SMBUS_WRITE
#pragma GCC poison regmap_write regmap_update_bits regmap_bulk_write
#pragma GCC poison regmap_raw_write regmap_multi_reg_write

/* 7-bit I2C addresses (4.9 drivers/mfd/max77705.c:48-52) */
#define MX_ADDR_PMIC		0x66
#define MX_ADDR_USBC		0x25
#define MX_ADDR_CHG		0x69
#define MX_ADDR_FG		0x36

/* PMIC (0x66) */
#define PMIC_REG_PMICID1	0x00
#define PMIC_REG_PMICREV	0x01

/* USB-C MCU (0x25): BC_STATUS is a status register, not an interrupt */
#define USBC_REG_BC_STATUS	0x08
#define  BC_VBUSDET		BIT(7)
#define  BC_PRCHGTYP(x)		(((x) >> 3) & 0x7)
#define  BC_CHGTYP(x)		((x) & 0x3)
#define  CHGTYP_NONE		0
#define  CHGTYP_SDP		1
#define  CHGTYP_CDP		2
#define  CHGTYP_DCP		3
#define  BC_DCDTMO		BIT(2)
/*
 * chg-49: CC and PD status (status registers, not the clear-on-read
 * latches), 4.9 include/linux/ccic/max77705.h
 */
#define USBC_REG_CC_STATUS0	0x0a
#define  CC0_CCSTAT(x)		((x) & 0x7)	/* 1 = SINK: we sink */
#define  CC0_CCISTAT(x)		(((x) >> 4) & 0x3)	/* source Rp: 1 default, 2 1.5 A, 3 3.0 A */
#define USBC_REG_PD_STATUS1	0x0d
#define  PD1_PSRDY		BIT(4)		/* BIT_PD_PSRDY: explicit PD contract */

/* Charger (0x69). CHG_INT (0xb0) is clear-on-read and is never read. */
#define CHG_REG_INT_OK		0xb2
#define  INT_OK_AICL		BIT(7)		/* MAX77705_AICL_OK: clear = AICL active */
#define  INT_OK_BATP		BIT(2)
#define  INT_OK_WCIN		BIT(5)
#define  INT_OK_CHGIN		BIT(6)
#define CHG_REG_DTLS_00		0xb3
#define  DTLS00_BATP(x)		((x) & 0x1)
#define  DTLS00_WCIN(x)		(((x) >> 3) & 0x3)
#define  DTLS00_CHGIN(x)	(((x) >> 5) & 0x3)
#define  DTLS00_AUTOIBUS	BIT(7)
/* CHGIN_DTLS / WCIN_DTLS (4.9 max77705_get_vbus_state()) */
#define  IN_DTLS_UVLO		0x0	/* below UVLO: no input */
#define  IN_DTLS_UV		0x1	/* above UVLO, below MBAT + headroom */
#define  IN_DTLS_OV		0x2	/* above OVLO */
#define  IN_DTLS_VALID		0x3
#define CHG_REG_DTLS_01		0xb4
#define  DTLS01_CHG(x)		((x) & 0xf)
#define  DTLS01_BAT(x)		(((x) >> 4) & 0x7)
#define CHG_REG_DTLS_02		0xb5
#define CHG_REG_CNFG_00		0xb7
#define  CNFG00_MODE(x)		((x) & 0xf)
#define  CNFG00_CHG		BIT(0)
#define  CNFG00_BUCK		BIT(2)
#define  CNFG00_WDTEN		BIT(4)
#define  CNFG00_OTG_BOOST	(BIT(1) | BIT(3))	/* OTG | BOOST: the VBUS boost */
#define CHG_REG_CNFG_02		0xb9
#define CHG_REG_CNFG_03		0xba
#define CHG_REG_CNFG_04		0xbb
#define CHG_REG_CNFG_06		0xbd
#define CHG_REG_CNFG_09		0xc0
#define CHG_REG_CNFG_10		0xc1
#define CHG_REG_CNFG_FIRST	0xb7	/* CNFG_00 */
#define CHG_REG_CNFG_LAST	0xc5	/* CNFG_14 */
#define CHG_NUM_CNFG		(CHG_REG_CNFG_LAST - CHG_REG_CNFG_FIRST + 1)

/* Fuel gauge (0x36), 16-bit little-endian registers */
#define FG_STATUS		0x00
#define  FG_STATUS_BST		BIT(3)
#define FG_VALRT_TH		0x01
#define FG_TALRT_TH		0x02
#define FG_SALRT_TH		0x03
#define FG_REPCAP		0x05
#define FG_REPSOC		0x06
#define FG_TEMP			0x08
#define FG_VCELL		0x09
#define FG_CURRENT		0x0a
#define FG_AVGCURRENT		0x0b
#define FG_FULLCAP		0x10
#define FG_FULLSOCTHR		0x13
#define FG_CYCLES		0x17
#define FG_DESIGNCAP		0x18
#define FG_AVGVCELL		0x19
#define FG_CONFIG		0x1d
#define  FG_CONFIG_TEX		BIT(8)
#define FG_ICHGTERM		0x1e
#define FG_FULLCAPNOM		0x23
#define FG_LEARNCFG		0x28
#define FG_FILTERCFG		0x29
#define FG_MISCCFG		0x2b
#define FG_QRTABLE20		0x32
#define FG_FULLCAPREP		0x35
#define FG_RCOMP		0x38
#define FG_VEMPTY		0x3a
#define FG_DISCHG_TH		0x40
#define FG_QRTABLE30		0x42
#define FG_ISYS			0x43
#define FG_TALRTTH2		0xb2
#define FG_VBYP			0xb3
#define FG_CONFIG2		0xbb
#define FG_IIN			0xd0
#define FG_VFOCV		0xfb
#define FG_VFSOC		0xff

/* 4.9 sec_charging_common.h */
#define CAP_TYPE_SCALE		2
#define CAP_TYPE_DYNAMIC_SCALE	4
#define CAP_TYPE_ATOMIC		8
#define CAP_TYPE_SKIP_ABNORMAL	16
#define CAP_MAX_CONTROL_THRESHOLD	300	/* max77705_fuelgauge.c */
#define CAP_SCALE_DEFAULT_CURRENT	1000
#define CAP_SCALE_HV_CURRENT		600

/* 4.9 enum sec_battery_cable, reported by battery/online as on 4.9 */
enum mx_cable {
	CABLE_NONE = 1,
	CABLE_TA = 3,
	CABLE_USB = 4,
	CABLE_USB_CDP = 5,
	CABLE_WIRELESS = 10,
};

/*
 * SoC ADC thermistors. Channel names, table property names and roles from
 * the 4.9 crownlte "battery" node (battery,temp_table_*, usb_temp_table_*,
 * chg_temp_table_*, io-channel-names).
 */
enum mx_therm_id { THERM_BATT, THERM_CHG, THERM_USB, THERM_NUM };

static const struct {
	const char *chan, *adc_prop, *temp_prop, *label;
} mx_therm_dt[THERM_NUM] = {
	[THERM_BATT] = { "adc-temp", "samsung,temp-table-adc",
			 "samsung,temp-table-data", "batt" },
	[THERM_CHG] = { "adc-chg-temp", "samsung,chg-temp-table-adc",
			"samsung,chg-temp-table-data", "chg" },
	[THERM_USB] = { "adc-usb-temp", "samsung,usb-temp-table-adc",
			"samsung,usb-temp-table-data", "usb" },
};

/* 0.1 degC value as signed "d.d" (also right for -0.9 .. -0.1) */
#define DC_FMT			"%s%d.%d"
#define DC_ARG(x)		(x) < 0 ? "-" : "", abs(x) / 10, abs(x) % 10

/*
 * Charger watchdog kick supervisor (samsung,charger-wdt-kick). A kick is
 * sent only if every check passes on a sample taken in the same poll:
 *  - FG, charger and both SoC ADC thermistor reads succeeded in this poll
 *    (no "previous value" fallback); the sample's first read was taken
 *    less than 20 s ago, checked again right before the kick write;
 *  - battery present per FG (STATUS.BST = 0) and charger (4.9
 *    max77705_check_battery(): INT_OK.BATP_OK or !DTLS_00.BATP_DTLS);
 *    health GOOD; a known charger state (CHG_DTLS) that agrees with the
 *    input (no charging state without CHGIN/WCIN);
 *  - a valid input from the raw DETAILS_00 fields, independent of the
 *    cable classification (4.9 max77705_get_vbus_state() and
 *    max77705_get_charging_health()): CHGIN_DTLS and WCIN_DTLS both not
 *    01 (undervoltage) or 10 (overvoltage), and CHGIN_OK with CHGIN_DTLS
 *    11 or WCIN_OK with WCIN_DTLS 11. 4.9 sec_bat_ovp_uvlo_result() stops
 *    charging on input UV/OV;
 *  - battery NTC (ch4), charger NTC (ch3) and USB connector NTC (ch1, r3)
 *    wired, read in this poll and in their table ranges;
 *  - 4.9's policy (int13-fix r2/r3, mx_kick_t49() below): 4.9 kicks when
 *    the charger's HEALTH is read, i.e. from sec_bat_voltage_check() on each
 *    monitor poll (10 s awake, 30 s asleep by its alarm), except without an
 *    input, after the 2nd full and in a bad battery health; it controls
 *    temperature, the safety timer and the end of charge with charger
 *    writes. This driver writes only the kick (and G-CHG-RESTART), so it
 *    stops kicking exactly where 4.9 has charging off, and where 4.9 only
 *    limits it requires the charger's setting to be within that limit
 *    already. The charger NTC alone never stops charging in 4.9 on a 5 V
 *    input (its 46.0 C limit is for HV/high-power PD inputs, which 6.12
 *    never negotiates). While it kicks it holds a wakeup source: this
 *    monitor does not run in suspend (Sol R3-S3);
 *  - 3000 mV <= VCELL, AvgVCELL <= 4400 mV (CV 4350 mV + 50 mV);
 *  - CNFG_00 has WDTEN and CNFG_00/02/04 equal their probe values, with
 *    CV <= 4350 mV and CC <= 1500 mA;
 *  - CNFG_06 bits 7:2 equal their probe value, before and after the kick,
 *    and CHGPROT (bits 3:2) reads 11 = unlocked, as 4.9 init leaves it
 *    (max77705_charger.c:1008-1012). Locked: no kick, no unlock write.
 * A changed CNFG_06 or locked CHGPROT stops kicking for the rest of the
 * boot. Shutdown stops all works first (no charger write at shutdown).
 */
#define KICK_PERIOD_MS		10000	/* 4.9 battery,polling_time while charging */
#define KICK_MAX_AGE_MS		20000
/*
 * int13-fix r2: the 4.9 temperature rules (crownlte 4.9 DT battery node,
 * sec_battery.c sec_bat_temperature_check(), sec_bat_swelling_check(),
 * sec_bat_check_mix_temp(), sec_bat_check_afc_temp()), 0.1 C units.
 */
#define T49_HIGH_BLOCK		500	/* temp_high_threshold_normal (>=): OVERHEAT */
#define T49_HIGH_RECOV		450	/* temp_high_recovery_normal (<=, and >= low recov) */
#define T49_LOW_BLOCK		0	/* temp_low_threshold_normal (<=): COLD */
#define T49_LOW_RECOV		50	/* temp_low_recovery_normal (>=, and <= high recov) */
#define T49_SWELL_HIGH_BLOCK	410	/* swelling_high_temp_block (>=): charging off */
#define T49_SWELL_HIGH_RECOV	390	/* swelling_high_temp_recov (<=) */
#define T49_SWELL_LOW_BLOCK_2ND	50	/* swelling_low_temp_block_2nd (<=): charging off */
#define T49_SWELL_LOW_RECOV_2ND	100	/* swelling_low_temp_recov_2nd (>=) */
#define T49_SWELL_RECHG_MV	4000	/* swelling_high/low_rechg_voltage (<): recharge */
#define T49_SWELL_CV_MV		4150	/* swelling_drop_float_voltage: a swelling top-up needs CV <= it */
#define T49_SWELL_HIGH_CC_MA	1400	/* swelling_high_temp_current */
#define T49_SWELL_LOW_CC_MA	950	/* swelling_low_temp_current */
#define T49_COOL_BLOCK		150	/* swelling_low_temp_block_1st (<=): CC 950 */
#define T49_COOL_RECOV		200	/* swelling_low_temp_recov_1st (>=) */
#define T49_MIX_BATT		420	/* mix_high_temp (>=, with the charger NTC) */
#define T49_MIX_CHG		500	/* mix_high_chg_temp (>=) */
#define T49_MIX_RECOV		390	/* mix_high_temp_recovery: kept while batt > it */
/*
 * 4.9 mix input: 435 mA (chg_float_voltage 4350 * (full_check_current_1st
 * 400 + 50) / (5 V * 90%) / 10), written by max77705_set_input_current() as
 * CNFG_09 435 / 25 - 1 = 0x10, i.e. 425 mA in the charger.
 */
#define T49_MIX_INPUT_MA	425
/* wireless inputs (4.9 sec_bat_temperature(), sec_bat_check_wpc_temp()) */
#define T49_WPC_HIGH_BLOCK	450	/* wpc_high_threshold_normal */
#define T49_WPC_HIGH_RECOV	400	/* wpc_high_recovery_normal */
#define T49_WPC_LOW_BLOCK	0	/* wpc_low_threshold_normal */
#define T49_WPC_LOW_RECOV	50	/* wpc_low_recovery_normal */
#define T49_SWELL_WC_CC_MA	950	/* swelling_wc_high/low_temp_current */
#define T49_WPC_LIMIT_TEMP	380	/* wpc_high_temp (source 1: battery NTC) */
#define T49_WPC_LIMIT_RECOV	360	/* wpc_high_temp_recovery: kept while > it */
#define T49_WPC_INPUT_MA	600	/* wpc_charging_limit_current: CNFG_10 0x17 = 600 mA */
/* 4.9 health and current_event bits */
#define T49_GOOD		0
#define T49_OVERHEAT		1
#define T49_COLD		2
#define T49_OVERHEATLIMIT	3
#define T49_SAFETY		4	/* POWER_SUPPLY_HEALTH_SAFETY_TIMER_EXPIRE */
/* r4 (Sol R4-S4): the other 4.9 health values that set NOT_CHARGING */
#define T49_OV			5	/* sec_bat_ovp_uvlo_result(): OVERVOLTAGE (CHGIN/WCIN OVLO) */
#define T49_UV			6	/* UNDERVOLTAGE (max77705_get_charging_health()) */
#define T49_MISSING		7	/* sec_bat_battery_cable_check(): UNSPEC_FAILURE */
#define T49_VBAT_OVP		8	/* sec_bat_cisd_check(): VBAT_OVP, until unplug */
#define T49_CISD_VBAT_MV	4400	/* battery,cisd_max_voltage_thr */
#define T49_CISD_VBAT_CNT	2	/* sec_cisd.c ab_vbat_max_count */
/*
 * r3 (Sol R3-S1): crownlte 4.9 sets battery,usb_thermal_source = <2>, so the
 * high limit is on the USB connector NTC (ch1), not the battery NTC
 */
#define T49_HIGHLIMIT_BLOCK	800	/* temp_highlimit_threshold_normal (>=, USB NTC) */
#define T49_HIGHLIMIT_RECOV	750	/* temp_highlimit_recovery_normal: kept while USB > it */
/* 4.9 status (DISCHARGING = no input, t49_online false) */
#define T49_ST_CHARGING		0
#define T49_ST_FULL		1
#define T49_ST_NOTCHG		2
#define T49_ST_DISCH		3	/* r5: DISCHARGING (no input) */
/* r5: 4.9 charger_mode (sec_bat_set_charge()) */
#define T49_CHG_CHARGING	0	/* SEC_BAT_CHG_MODE_CHARGING */
#define T49_CHG_OFF		1	/* SEC_BAT_CHG_MODE_CHARGING_OFF */
#define T49_CHG_BUCK_OFF	2	/* SEC_BAT_CHG_MODE_BUCK_OFF */
/* r3: 4.9 safety timer and full/recharge (crownlte DT) */
#define T49_EXPIRED_MS		10800000ULL	/* expired_time 10800 s */
#define T49_RECHG_EXPIRED_MS	5400000ULL	/* recharging_expired_time 5400 s */
#define T49_STANDARD_CURR	2850		/* standard_curr */
#define T49_FLOAT_MV		4350		/* chg_float_voltage */
#define T49_FULL_POLL_S		30		/* polling_time CHARGING: the full monitor poll */
#define T49_DCNT		5		/* full polls with avg current < 0: timer reset */
#define T49_FULL_VCELL_MV	4250		/* full_condition_vcell (full_condition_type 9) */
#define T49_RECHG_MV		4280		/* recharge_condition_vcell (type 4: VCELL) */
#define T49_RECHG_LOWTEMP_MV	(T49_FLOAT_MV - 150)	/* with the LOW_TEMP event */
#define T49_EV_LOW_SW		0x10	/* SEC_BAT_CURRENT_EVENT_LOW_TEMP_SWELLING */
#define T49_EV_HIGH_SW		0x20	/* SEC_BAT_CURRENT_EVENT_HIGH_TEMP_SWELLING */
#define T49_EV_LOW_TEMP		0x80	/* SEC_BAT_CURRENT_EVENT_LOW_TEMP */
#define T49_EV_SW_MODE		(T49_EV_LOW_SW | T49_EV_HIGH_SW | T49_EV_LOW_TEMP)
#define KICK_VCELL_MIN_MV	3000
#define KICK_VCELL_MAX_MV	4400
#define KICK_CV_MAX_MV		4350
#define KICK_CC_MAX_MA		1500
#define KICK_LOG_MAX		16	/* stop/start messages per boot */
#define KICK_CHGPROT_MASK	0x0c	/* CNFG_06 bits 3:2, 11 = unlocked */

/*
 * chg-49 (G-CHG-CURRENT, G-CHG-CV): 4.9 sec_bat_set_charging_current()
 * (sec_battery.c:773-945), sec_bat_set_rp_current() (:5184-5227), the
 * swelling float voltage (:1596-1640, :2096-2100, :3914-3920), the charger's
 * AICL (max77705_charger.c:1993-2069), crownlte 4.9 DT battery and
 * cable-info nodes. mA, mV, 0.1 C.
 */
#define C49_TA_IN		1800	/* default_input_current: TA, UNOFFICIAL TA */
#define C49_TA_CC		2100	/* default_charging_current */
#define C49_USB_IN		475	/* current_group_12 (cable 1, 4): USB */
#define C49_USB_CC		550
#define C49_CDP_CUR		1500	/* current_group_3 (cable 5): USB_CDP, in and cc */
#define C49_TIMEOUT_CUR		500	/* current_group_1 (cable 30): TIMEOUT, in and cc */
#define C49_HV_IN		1650	/* current_group_4 (cable 6, 7, 8): 9V_TA */
#define C49_HV_CC		2850
#define C49_RP3_IN		3000	/* RP_CURRENT_RP3 */
#define C49_RP2_CUR		1500	/* RP_CURRENT_RP2 */
#define C49_MAX_CC		2850	/* max_charging_current */
#define C49_TOPOFF		200	/* full_check_current_2nd, swelling_*_topoff */
#define C49_CHG_HIGH_TEMP	460	/* chg_high_temp (charger NTC) */
#define C49_CHG_HIGH_RECOV	440	/* chg_high_temp_recovery */
#define C49_CHG_LIMIT_IN	1000	/* chg_input_limit_current */
#define C49_CHG_LIMIT_CC	1700	/* chg_charging_limit_current */
#define C49_PD_POWER_MW		14500	/* pd_charging_charge_power 15000 - 500 */
#define C49_MIX_MAX_IN		450	/* full_check_current_1st 400 + 50 */
#define C49_SIOP_CC		1800	/* sec_bat_get_charging_current_by_siop(), wired */
#define C49_SIOP_IN		1200	/* siop_input_limit_current */
#define C49_SIOP_HV_IN		500	/* siop_hv_input_limit_current */
#define C49_AICL_STEP		100	/* REDUCE_CURRENT_STEP */
#define C49_AICL_MIN		300	/* MINIMUM_INPUT_CURRENT */
#define C49_AICL_MS		100	/* AICL_WORK_DELAY */
#define C49_HV_VBYP_MV		7500	/* an HV input: VBYP above it on two samples in a row */
#define C49_FLOAT_DROP_MV	4150	/* swelling_drop_float_voltage */
#define C49_LOG_MAX		64	/* "chg-49: cable ..." change lines per boot */
#define C49_CONS_IN		425	/* conservative: the 4.9 mix input (CNFG_09 0x10) */
#define C49_CONS_CC		500	/* conservative: 4.9 TIMEOUT charging current */
/*
 * fix round 2: a failure that is only an I2C transfer error gets a bounded,
 * verified recovery: C49_RECOV_TRIES attempts per episode, the first
 * C49_RECOV_MS after the failure and each further one C49_RECOV_MS later than
 * the one before (10 s, 20 s, 30 s: ~60 s in all); at most C49_RECOV_BOOT
 * recoveries per boot. Charging stays off meanwhile.
 */
#define C49_RECOV_TRIES		3
#define C49_RECOV_MS		10000
#define C49_RECOV_BOOT		8
/* CNFG_02 OTG_ILIM (bits 7:6) belongs to the USB-C boost (int15 G-OTG) */
#define MX_C49_OWN_02		0x3f

/* 4.9 cable types as this driver tells them apart (4.9 name in the log) */
enum c49_type {
	C49_NONE,		/* no input */
	C49_UNKNOWN,		/* BC/CC/PD status unreadable: conservative values */
	C49_PD,			/* PD contract (PSRDY): 4.9 PDIC, PDO list not read here: conservative values */
	C49_WIRELESS,		/* G-WPC, not this task: conservative values */
	C49_USB,		/* SDP */
	C49_CDP,
	C49_TA,			/* DCP, and SDP/CDP with PRCHGTYP 1..5 (4.9 UNOFFICIAL_TA: cable TA) */
	C49_TIMEOUT,		/* DCD timeout or no BC1.2 result: 4.9 TIMEOUT */
	C49_HV,			/* 9 V input (needs samsung,chg-hv-input) */
	C49_NUM,
};

static const char * const c49_type_name[C49_NUM] = {
	"none", "unknown (USB-C status unreadable)", "PD (PDO list not read: conservative values)",
	"wireless (G-WPC closed: conservative values)", "USB (SDP)", "USB_CDP", "TA",
	"TIMEOUT", "9V_TA",
};

/* the 4.9 values this driver wants for one sample; conservative when @cons */
struct mx_c49 {
	int type;
	bool cons;		/* in/cc/topoff: the conservative values (mx_c49_cons()) */
	int in_ma, cc_ma, to_ma, cv_mv;
	u8 in_code, cc_code, to_code, cv_code;	/* the register fields */
	bool rp;		/* 4.9 sec_bat_set_rp_current() applied */
};

static const char c49_deferred[] = "raise deferred";
/* fix round 2: the transport-only failures (an I2C transfer error, nothing read wrong) */
static const char c49_e_rd[] = "read before the write failed";
static const char c49_e_wr[] = "write failed";
static const char c49_e_rb[] = "read-back failed";
static const char c49_e_rd2[] = "a register read failed";
static const char c49_e_wr2[] = "a write to a safe value failed";

#define MX_ADC_RETRY_CNT	3	/* 4.9 sec_adc.h RETRY_CNT */
#define MX_ADC_MAX_COUNT	16

struct mx_therm {
	struct iio_channel *ch;		/* NULL: not wired in DT */
	int n;
	s32 *adc, *temp;		/* ascending ADC codes, 0.1 degC */
	int prev_raw;			/* sec_bat_adc_ap_read() prev_value */
	bool have_raw;
	bool used_prev;			/* a read fell back to prev_raw */
	unsigned long reads, errors;
};

/* FG registers that only the host changes: must not move while we run */
static const u8 fg_cfg_regs[] = {
	FG_VALRT_TH, FG_TALRT_TH, FG_SALRT_TH, FG_FULLSOCTHR, FG_DESIGNCAP,
	FG_CONFIG, FG_ICHGTERM, FG_LEARNCFG, FG_FILTERCFG, FG_MISCCFG,
	FG_VEMPTY, FG_DISCHG_TH, FG_TALRTTH2, FG_CONFIG2,
};

/* FG registers the gauge itself updates while learning (informational) */
static const u8 fg_learn_regs[] = {
	FG_QRTABLE20, FG_QRTABLE30, FG_RCOMP, FG_FULLCAPNOM, FG_FULLCAPREP,
	FG_CYCLES,
};

struct mx_snap {
	bool valid;
	/* raw */
	u16 fg_status, config;
	u8 int_ok, dtls0, dtls1, dtls2, cnfg00, cnfg02, cnfg04, cnfg09, cnfg10;
	u8 cnfg03;		/* chg-49 */
	u64 t_ms;		/* boottime before the sample's first read */
	const char *in_fault;	/* raw input check, NULL = valid input */
	int bc;			/* USBC BC_STATUS or -errno */
	int cc0, pd1;		/* chg-49: USBC CC_STATUS0, PD_STATUS1 or -errno */
	/* converted, 4.9 units */
	int vcell_mv, avgvcell_mv, vfocv_mv, vbyp_mv;
	int inow_ma, iavg_ma, inow_ua, iavg_ua;
	int temp_dc;		/* 0.1 degC: ADC battery NTC, else FG TEMP */
	int fg_temp_dc;		/* FG TEMP register, 0.1 degC */
	bool therm_ok[THERM_NUM];
	bool therm_fresh[THERM_NUM];	/* every conversion read in this poll */
	bool therm_in_table[THERM_NUM];	/* not clamped to a table end */
	int therm_raw[THERM_NUM];	/* trimmed-mean ADC code */
	int therm_dc[THERM_NUM];	/* 0.1 degC */
	int repsoc_dp;		/* 0.1 % */
	int rawsoc_cp;		/* 0.01 % */
	int vfsoc_dp;
	int fullcaprep_mah, fullcapnom_mah, repcap_mah;
	int cycles_reg;
	/* derived */
	bool present;
	int cable;
	int status;		/* POWER_SUPPLY_STATUS_* */
	int health;
	int charge_type;
	int capacity;		/* % shown by "battery" */
	int raw_capacity;	/* 0.1 %, after scaling */
	int input_ma;		/* CHGIN or WCIN input limit */
	int vmax_uv;
};

/* int14 r5: the last confirmed input state (valid samples only) */
#define MX_IN_UNKNOWN		0
#define MX_IN_UNPLUGGED		1
#define MX_IN_PLUGGED		2

struct mx_ro {
	struct device *dev;
	struct i2c_client *fg;
	struct i2c_client *chg;
	struct i2c_client *pmic;
	struct i2c_adapter *adap;

	struct mutex lock;		/* snap, scaling state, counters */
	struct mx_snap snap;
	bool stopping;			/* shutdown: no more kicks */

	/* DT, 4.9 names in comments */
	u32 fg_resistor;		/* fuelgauge,fg_resistor */
	u32 design_cap;			/* fuelgauge,capacity (register units) */
	u32 cap_max_dt;			/* fuelgauge,capacity_max */
	u32 cap_max_margin;		/* fuelgauge,capacity_max_margin */
	u32 cap_min;			/* fuelgauge,capacity_min */
	u32 cap_calc_type;		/* fuelgauge,capacity_calculation_type */
	u32 full_check_1st;		/* cable-info full_check_current_1st */
	u32 technology;			/* battery,technology */
	s32 t_high, t_high_rec, t_low, t_low_rec;	/* *_normal */
	bool current_ma;		/* 4.9 sysfs: current_now/avg in mA */
	u32 selftest_ms;
	u32 adc_selftest_ms;
	u32 poll_ms, poll_chg_ms;
	u32 adc_check_count;		/* battery,adc_check_count */
	struct mx_therm therm[THERM_NUM];

	/* 4.9 max77705_fuelgauge_data state, all software */
	int capacity_max;
	int capacity_old;
	int standard_capacity;
	int scale_cnt;
	bool initial_update;
	int low_avg_cnt;
	bool temp_bad;			/* hysteresis for OVERHEAT/COLD */
	int temp_health;

	/* zero-write evidence */
	u16 fg_cfg0[ARRAY_SIZE(fg_cfg_regs)];
	u16 fg_learn0[ARRAY_SIZE(fg_learn_regs)];
	u8 chg_cfg0[CHG_NUM_CNFG];
	u16 temp_first;
	bool temp_changed;
	unsigned long reads, read_errors;
	unsigned long writes;		/* only the kick and G-CHG-RESTART (both opt-in) */
	int muic_writes_at_probe;
	u8 pmic_id, pmic_rev;
	const char *pmic_src;		/* int13-fix B1: where the ID came from */
	bool pmic_id_pending;		/* r2 (R2-S1): owner ID still to be taken */

	/* charger watchdog kick, samsung,charger-wdt-kick (under lock) */
	bool kick_en;
	bool kicking;			/* last decision was "kick" */
	bool kick_dead;			/* CNFG_06 changed: never again */
	/*
	 * int13-fix r2: 4.9's temperature state, as sec_battery.c keeps it
	 * (see mx_kick_t49()): health, status NOT_CHARGING, swelling_mode,
	 * charging_block, the swelling current events, mix_limit, chg_limit
	 */
	u8 t49_health;			/* T49_GOOD .. T49_SAFETY */
	u8 t49_status;			/* T49_ST_* (with an input) */
	u8 t49_ev;			/* T49_EV_* (4.9 current_event bits) */
	bool t49_online, t49_swell, t49_block, t49_mix, t49_wpc_limit;
	/* r3: charging_mode NONE, is_recharging, the gated recharge edge */
	bool t49_mode_none, t49_rechg, t49_rechg_edge;
	/*
	 * r3/r4: 4.9 safety timer (sec_bat_calculate_safety_time()). r4 (Sol
	 * R4-S5): 4.9's lcd_status is the display power state from the sleep-2
	 * notifier: 1 on, 0 off, -1 unknown (no display power control, or no
	 * state yet): treated as on, so the timer stands still
	 */
	s8 t49_disp;
	bool t49_stop_timer;
	u8 t49_dcnt;
	/*
	 * r4/r5: 4.9 CISD battery overvoltage, one field per 4.9 variable:
	 * t49_cisd_cnt = cisd.ab_vbat_check_count, t49_cisd_ov = cisd.state &
	 * CISD_STATE_OVER_VOLTAGE (detection), t49_vbatovlo = is_vbatovlo with
	 * t49_health T49_VBAT_OVP (the charging stop); t49_chg_mode =
	 * charger_mode (t49_block = charging_block)
	 */
	u8 t49_cisd_cnt;
	bool t49_cisd_ov, t49_vbatovlo;
	u8 t49_chg_mode;
	/* r4 (Sol R4-S6): the last stop was a recoverable 4.9 policy stop */
	bool kick_policy_stop;
	struct notifier_block disp_nb;
	u64 t49_expired_ms, t49_prev_s, t49_poll_s;
	/* r3 (Sol R3-S3): no suspend while kicking (4.9 woke every 30 s to kick) */
	struct wakeup_source *kick_ws;
	/* owner gate G-CHG-RESTART (samsung,charger-wdt-restart) */
	bool restart_en;
	bool restart_off;		/* CHG cleared by a restart, not yet set again */
	/* int14 r5 (Sol R4-S1/S2) */
	bool chg_reinit;		/* CHG left cleared over an unplug: set at the attach */
	bool chg_on_ok;			/* the last poll's kick check passed (4.9 charges) */
	/* fix round 3 (Sol R3-S10): CNFG_00 at probe with the USB-C boost on */
	bool c00_pending;		/* the CNFG_00 reference is not verified yet */
	bool c00_logged;
	u8 c00_boot, c00_seen;		/* CNFG_00 at probe; samples matching the reference */
	u8 in_state;			/* last confirmed input (valid sample): MX_IN_* */
	unsigned long restarts, restart_fails;
	bool kick_expired_logged;
	const char *kick_why;		/* last stop reason */
	unsigned int kick_logs;
	unsigned long kicks, kick_stops;
	u64 last_kick_ms;

	/*
	 * chg-49, owner gates G-CHG-CURRENT (samsung,chg-current, sub-switch
	 * samsung,chg-hv-input) and G-CHG-CV (samsung,chg-cv); under lock
	 */
	bool c49_cur_en, c49_hv_en, c49_cv_en;
	bool c49_dead;			/* fell back to safe values: only decreases from then on */
	bool c49_unsafe;		/* no safe state verified: no kick */
	bool c49_chg_off;		/* ...and CNFG_00 CHG cleared by chg-49 (G-CHG-RESTART) */
	/* fix round 2: the bounded recovery of a transport-only failure */
	bool c49_off_retry;		/* the CHG-off failed on a transfer error: again each poll */
	bool c49_latched;		/* no recovery: no kick for the rest of the boot */
	u8 c49_recov_n;			/* recovery attempts used in this episode */
	u8 c49_recovered;		/* recoveries this boot (at most C49_RECOV_BOOT) */
	u64 c49_recov_at;		/* boottime ms of the next recovery attempt */
	int c49_try[4];			/* per c49_regs[]: the byte last written, not read back (-1: none) */
	bool c49_force;			/* recompute the target at the next poll */
	int c49_last_rp;		/* Rp level of the last target (-1: none) */
	u8 c49_exp02, c49_exp03, c49_exp04, c49_exp09;	/* expected register values */
	int siop;			/* 4.9 battery/siop_level, 100 = no limit */
	bool t49_cv_drop;		/* 4.9's float voltage is the swelling 4150 mV */
	bool t49_cont;			/* this poll reached 4.9's continue_monitor */
	int c49_tgt_siop, c49_tgt_aicl;	/* siop_level and aicl of the last target */
	bool c49_chg_limit;		/* 4.9 chg_limit (sec_bat_check_afc_temp()) */
	int c49_max_mw;			/* 4.9 max_charge_power of this connection */
	int c49_aicl_ma;		/* 4.9 aicl_current, 0 = none */
	bool c49_aicl_run;		/* the AICL step work is armed */
	u8 c49_hv_cnt;			/* consecutive samples with VBYP > 7.5 V */
	int c49_last_type;
	struct mx_c49 c49_tgt;		/* the last 4.9 target */
	struct mx_c49 c49_appl;		/* what the last poll applied (selftest) */
	const char *c49_why;		/* why the last poll wrote nothing that it wanted */
	unsigned long c49_writes, c49_fails, aicl_steps;
	unsigned int c49_logs;
	bool c49_autoibus_logged;
	struct delayed_work aicl;

	struct power_supply *psy_bat, *psy_ac, *psy_usb, *psy_wl;
	struct delayed_work monitor;
	struct delayed_work selftest;
	struct delayed_work adc_selftest;
	/* sensor hub overheat notify (crownlte sensors S3) */
	struct delayed_work notify;
	unsigned long notify_next;	/* jiffies: earliest next refresh */
	unsigned long notifies;
};

/* The only bus access in this driver. */
static int mx_read(struct mx_ro *m, u16 addr, u8 reg, int size,
		   union i2c_smbus_data *d)
{
	int ret = i2c_smbus_xfer(m->adap, addr, 0, I2C_SMBUS_READ, reg, size, d);

	m->reads++;
	if (ret < 0)
		m->read_errors++;
	return ret;
}

static int mx_read_u8(struct mx_ro *m, u16 addr, u8 reg, u8 *val)
{
	union i2c_smbus_data d;
	int ret = mx_read(m, addr, reg, I2C_SMBUS_BYTE_DATA, &d);

	if (ret < 0)
		return ret;
	*val = d.byte;
	return 0;
}

/* max77705_bulk_read(2) in 4.9: data[1] << 8 | data[0] */
static int mx_fg_word(struct mx_ro *m, u8 reg, u16 *val)
{
	union i2c_smbus_data d;
	int ret = mx_read(m, MX_ADDR_FG, reg, I2C_SMBUS_WORD_DATA, &d);

	if (ret < 0)
		return ret;
	*val = d.word;
	return 0;
}

/* --- 4.9 max77705_fuelgauge.c conversions ------------------------------ */

/* max77705_fg_read_vcell(), _vfocv(), _avg_vcell(): 78.125 uV per LSB */
static int conv_vcell(u16 w)
{
	u32 t = (w & 0xfff) * 78125;
	u32 v = t / 1000000;

	t = ((w & 0xf000) >> 4) * 78125;
	return v + ((t / 1000000) << 4);
}

/* max77705_fg_read_vbyp(): 427.246 uV per LSB */
static int conv_vbyp(u16 w)
{
	u32 t = (w & 0xfff) * 427246;
	u32 v = t / 1000000;

	t = ((w & 0xf000) >> 4) * 427246;
	return v + ((t / 1000000) << 4);
}

/* max77705_fg_read_current(): 1.5625 uV / (fg_resistor * 5 mOhm) */
static int conv_current(struct mx_ro *m, u16 w, bool ua)
{
	u32 t = w;
	bool neg = t & BIT(15);
	s32 i;

	if (neg)
		t = (~t & 0xffff) + 1;
	if (ua)
		i = t * 15625 * m->fg_resistor / 100;
	else
		i = t * 15625 * m->fg_resistor / 100000;
	return neg ? -i : i;
}

/* max77705_fg_read_temp(): result in 0.1 degC */
static int conv_temp(u16 w)
{
	u8 lo = w & 0xff, hi = w >> 8;
	int t;

	if (hi & BIT(7)) {
		t = ((~hi) & 0xff) + 1;
		t *= -1000;
		t -= ((~((int)lo)) + 1) * 39 / 10;
	} else {
		t = (hi & 0x7f) * 1000;
		t += lo * 39 / 10;
	}
	return t / 100;
}

/* max77705_fg_read_soc(): 0.1 %, capped at 1000 */
static int conv_soc_dp(u16 w)
{
	int soc = (((w >> 8) * 100) + ((w & 0xff) * 100 / 256)) / 10;

	return min(soc, 1000);
}

/* max77705_fg_read_rawsoc(): 0.01 %, capped at 10000 */
static int conv_soc_cp(u16 w)
{
	int soc = ((w >> 8) * 100) + ((w & 0xff) * 100 / 256);

	return min(soc, 10000);
}

static int conv_cap_mah(struct mx_ro *m, u16 w)
{
	return w * m->fg_resistor / 2;
}

/* --- 4.9 max77705_charger.c conversions -------------------------------- */

/* max77705_get_input_current_type(): CHGIN_ILIM / WCIN_ILIM in mA */
static int conv_chgin_ilim(u8 r)
{
	r &= 0x7f;
	if (r <= 0x3)
		return 100;
	if (r >= 0x7f)
		return 3200;
	return (r + 1) * 25;
}

static int conv_wcin_ilim(u8 r)
{
	r &= 0x3f;
	if (r <= 0x3)
		return 100;
	if (r >= 0x3f)
		return 1600;
	return (r + 1) * 25;
}

/* max77705_get_float_voltage() */
static int conv_float_mv(u8 r)
{
	r &= 0x3f;
	return r <= 0x04 ? r * 50 + 4000 : (r - 4) * 10 + 4200;
}

/* max77705_get_charge_current() */
static int conv_chg_cc_ma(u8 r)
{
	r &= 0x3f;
	return r <= 0x2 ? 100 : r * 50;
}

/* max77705_get_charger_state() */
static int chg_dtls_status(u8 dtls)
{
	switch (dtls) {
	case 0x0: case 0x1: case 0x2:
		return POWER_SUPPLY_STATUS_CHARGING;
	case 0x3: case 0x4:
		return POWER_SUPPLY_STATUS_FULL;
	case 0x5: case 0x6: case 0x7:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	case 0x8: case 0xa: case 0xb:
		return POWER_SUPPLY_STATUS_DISCHARGING;
	default:
		return POWER_SUPPLY_STATUS_UNKNOWN;
	}
}

static const char *chg_dtls_name(u8 dtls)
{
	static const char * const n[16] = {
		"precharge", "cc", "cv", "top-off", "done", "timer-fault",
		"suspended(temp)", "off(input/junction)", "off", "?9",
		"off(wdt-susp)", "wdt-expired", "?c", "?d", "?e", "?f",
	};

	return n[dtls & 0xf];
}

/* --- 4.9 capacity pipeline (software only) ------------------------------ */

static int mx_check_capacity_max(struct mx_ro *m, int cap_max)
{
	int hi = m->cap_max_dt, lo = m->cap_max_dt - m->cap_max_margin;

	return cap_max < lo ? lo : (cap_max >= hi ? hi : cap_max);
}

/* max77705_fg_calculate_dynamic_scale() */
static void mx_dynamic_scale(struct mx_ro *m, int capacity, int rawsoc_cp)
{
	int raw = rawsoc_cp / 10;

	if (raw < (int)m->cap_max_dt - (int)m->cap_max_margin) {
		dev_info(m->dev, "dynamic scale: raw soc %d too low, skipped\n", raw);
		return;
	}
	m->capacity_max = mx_check_capacity_max(m, raw * 100 / (capacity + 1));
	m->capacity_old = capacity;
	dev_info(m->dev, "dynamic scale: capacity_max %d for capacity %d\n",
		 m->capacity_max, capacity);
}

/* max77705_fg_get_scaled_capacity(), input/output in 0.1 % */
static int mx_scaled_capacity(struct mx_ro *m, struct mx_snap *s, int raw)
{
	int denom;

	if (s->cable != CABLE_NONE && DTLS01_CHG(s->dtls1) == 0x2 /* CV */ &&
	    s->input_ma >= (s->vmax_uv > 5500000 ? CAP_SCALE_HV_CURRENT :
						    CAP_SCALE_DEFAULT_CURRENT)) {
		int curr = s->iavg_ma, topoff = m->full_check_1st;
		int thr = topoff + CAP_MAX_CONTROL_THRESHOLD;
		int max_temp = m->capacity_max;
		int span = m->capacity_max - m->cap_min;

		if (curr < thr && curr > topoff && span > 0) {
			int sc = raw < (int)m->cap_min ? 0 :
				 (raw - (int)m->cap_min) * 999 / span;

			if (!m->scale_cnt) {
				m->scale_cnt = 1;
				m->standard_capacity = sc;
			} else if (m->standard_capacity < 999) {
				int sample = ((thr - curr) *
					      (999 - m->standard_capacity)) /
					     (thr - topoff);
				int gap = sc - m->standard_capacity;

				/* 4.9: no change while TEMP >= SAMPLE */
				if (gap < sample)
					max_temp -= min(sample - gap, 5);
				m->capacity_max = max_temp;
			}
		} else {
			m->scale_cnt = 0;
		}
	}

	denom = m->capacity_max - (int)m->cap_min;
	if (denom <= 0)
		return raw;
	return raw < (int)m->cap_min ? 0 :
	       (raw - (int)m->cap_min) * 1000 / denom;
}

/* max77705_get_fuelgauge_soc() + max77705_fg_get_property(CAPACITY) */
static int mx_fg_capacity(struct mx_ro *m, struct mx_snap *s, bool charging)
{
	int soc = s->repsoc_dp, val;

	if (s->vcell_mv < 3400 && s->iavg_ma < 0 && soc <= 10)
		soc = 0;

	val = soc;
	if (m->cap_calc_type & (CAP_TYPE_SCALE | CAP_TYPE_DYNAMIC_SCALE))
		val = mx_scaled_capacity(m, s, soc);
	val = clamp(val, 0, 1000);
	s->raw_capacity = val;
	val /= 10;

	if (m->initial_update) {
		m->capacity_old = val;
		m->initial_update = false;
		return val;
	}
	if (m->cap_calc_type & CAP_TYPE_ATOMIC) {
		if (m->capacity_old < val)
			val = m->capacity_old + 1;
		else if (m->capacity_old > val)
			val = m->capacity_old - 1;
	}
	if ((m->cap_calc_type & CAP_TYPE_SKIP_ABNORMAL) && !charging &&
	    m->capacity_old < val)
		val = m->capacity_old;
	m->capacity_old = val;
	return val;
}

/* sec_battery temperature health, *_normal thresholds, with recovery */
static int mx_temp_health(struct mx_ro *m, int t)
{
	if (m->temp_health == POWER_SUPPLY_HEALTH_OVERHEAT && t <= m->t_high_rec)
		m->temp_health = POWER_SUPPLY_HEALTH_GOOD;
	else if (m->temp_health == POWER_SUPPLY_HEALTH_COLD && t >= m->t_low_rec)
		m->temp_health = POWER_SUPPLY_HEALTH_GOOD;
	if (t >= m->t_high)
		m->temp_health = POWER_SUPPLY_HEALTH_OVERHEAT;
	else if (t <= m->t_low)
		m->temp_health = POWER_SUPPLY_HEALTH_COLD;
	return m->temp_health;
}

/* --- 4.9 sec_adc.c: SoC ADC thermistors ---------------------------------- */

/* sec_bat_adc_ap_read(): RETRY_CNT tries, previous value if all fail */
static int mx_adc_read_one(struct mx_therm *t, int *raw)
{
	int i, v, ret = -EIO;

	for (i = 0; i < MX_ADC_RETRY_CNT; i++) {
		t->reads++;
		ret = iio_read_channel_raw(t->ch, &v);
		if (ret >= 0 && v >= 0) {
			t->prev_raw = v;
			t->have_raw = true;
			*raw = v;
			return 0;
		}
		t->errors++;
	}
	if (!t->have_raw)
		return ret < 0 ? ret : -EIO;
	t->used_prev = true;
	*raw = t->prev_raw;
	return 0;
}

/*
 * sec_bat_get_adc_data(): "count" conversions (at least 3), drop the
 * maximum and the minimum, average the rest. The 4.9 "else if" is kept, so
 * a sample that sets a new maximum is not also checked against the minimum.
 */
static int mx_adc_avg(struct mx_ro *m, struct mx_therm *t, int *samples,
		      int *avg)
{
	int count = clamp_t(int, m->adc_check_count, 3, MX_ADC_MAX_COUNT);
	int i, v, ret, hi = 0, lo = 0xffff, total = 0;

	for (i = 0; i < count; i++) {
		ret = mx_adc_read_one(t, &v);
		if (ret)
			return ret;
		if (samples)
			samples[i] = v;
		if (i != 0) {
			if (v > hi)
				hi = v;
			else if (v < lo)
				lo = v;
		} else {
			hi = v;
			lo = v;
		}
		total += v;
	}
	*avg = (total - hi - lo) / (count - 2);
	return 0;
}

/* sec_bat_get_value_by_adc(): binary search + linear interpolation */
static int mx_adc_to_temp(const struct mx_therm *t, int adc)
{
	int low = 0, high = t->n - 1, mid, temp;

	if (t->adc[0] >= adc)
		return t->temp[0];
	if (t->adc[high] <= adc)
		return t->temp[high];

	while (low <= high) {
		mid = (low + high) / 2;
		if (t->adc[mid] > adc)
			high = mid - 1;
		else if (t->adc[mid] < adc)
			low = mid + 1;
		else
			return t->temp[mid];
	}
	temp = t->temp[high];
	temp += ((t->temp[low] - t->temp[high]) * (adc - t->adc[high])) /
		(t->adc[low] - t->adc[high]);
	return temp;
}

static void mx_sample_therm(struct mx_ro *m, struct mx_snap *s)
{
	int i, raw, ret;

	for (i = 0; i < THERM_NUM; i++) {
		struct mx_therm *t = &m->therm[i];

		s->therm_ok[i] = false;
		s->therm_fresh[i] = false;
		s->therm_in_table[i] = false;
		if (!t->ch)
			continue;
		t->used_prev = false;
		ret = mx_adc_avg(m, t, NULL, &raw);
		if (ret) {
			dev_warn_ratelimited(m->dev, "%s thermistor ADC read failed: %d\n",
					     mx_therm_dt[i].label, ret);
			continue;
		}
		s->therm_ok[i] = true;
		s->therm_fresh[i] = !t->used_prev;
		s->therm_in_table[i] = raw > t->adc[0] && raw < t->adc[t->n - 1];
		s->therm_raw[i] = raw;
		s->therm_dc[i] = mx_adc_to_temp(t, raw);
	}
}

static int mx_therm_init(struct mx_ro *m)
{
	struct device_node *np = m->dev->of_node;
	int i, j, n, ret;

	for (i = 0; i < THERM_NUM; i++) {
		struct mx_therm *t = &m->therm[i];

		if (of_property_match_string(np, "io-channel-names",
					     mx_therm_dt[i].chan) < 0)
			continue;
		n = of_property_count_u32_elems(np, mx_therm_dt[i].adc_prop);
		if (n < 2 || n != of_property_count_u32_elems(np, mx_therm_dt[i].temp_prop))
			return dev_err_probe(m->dev, -EINVAL, "%s: bad %s/%s\n",
					     mx_therm_dt[i].label,
					     mx_therm_dt[i].adc_prop,
					     mx_therm_dt[i].temp_prop);
		t->adc = devm_kcalloc(m->dev, n, sizeof(*t->adc), GFP_KERNEL);
		t->temp = devm_kcalloc(m->dev, n, sizeof(*t->temp), GFP_KERNEL);
		if (!t->adc || !t->temp)
			return -ENOMEM;
		ret = of_property_read_u32_array(np, mx_therm_dt[i].adc_prop,
						 (u32 *)t->adc, n) ?:
		      of_property_read_u32_array(np, mx_therm_dt[i].temp_prop,
						 (u32 *)t->temp, n);
		if (ret)
			return ret;
		for (j = 1; j < n; j++)
			if (t->adc[j] <= t->adc[j - 1])
				return dev_err_probe(m->dev, -EINVAL,
						     "%s: ADC table not ascending at %d\n",
						     mx_therm_dt[i].label, j);
		t->n = n;

		t->ch = devm_iio_channel_get(m->dev, mx_therm_dt[i].chan);
		if (IS_ERR(t->ch))
			return dev_err_probe(m->dev, PTR_ERR(t->ch),
					     "%s: IIO channel %s\n",
					     mx_therm_dt[i].label,
					     mx_therm_dt[i].chan);
	}
	return 0;
}

static int mx_therm_chan(const struct mx_therm *t)
{
	return t->ch ? t->ch->channel->channel : -1;
}

/* --- sampling ------------------------------------------------------------ */

static int mx_sample(struct mx_ro *m, struct mx_snap *s)
{
	u16 w[16];
	u8 bc;
	int ret, vbus, prev_status, i;
	static const u8 regs[] = {
		FG_STATUS, FG_VCELL, FG_AVGVCELL, FG_VFOCV, FG_CURRENT,
		FG_AVGCURRENT, FG_TEMP, FG_REPSOC, FG_VFSOC, FG_FULLCAPREP,
		FG_FULLCAPNOM, FG_REPCAP, FG_CYCLES, FG_VBYP, FG_CONFIG,
	};

	BUILD_BUG_ON(ARRAY_SIZE(regs) > ARRAY_SIZE(w));
	/* age of the oldest measurement: the kick supervisor checks it */
	s->t_ms = ktime_to_ms(ktime_get_boottime());
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		ret = mx_fg_word(m, regs[i], &w[i]);
		if (ret)
			return ret;
	}
	s->fg_status = w[0];
	s->vcell_mv = conv_vcell(w[1]);
	s->avgvcell_mv = conv_vcell(w[2]);
	s->vfocv_mv = conv_vcell(w[3]);
	s->inow_ma = conv_current(m, w[4], false);
	s->inow_ua = conv_current(m, w[4], true);
	s->iavg_ma = conv_current(m, w[5], false);
	s->iavg_ua = conv_current(m, w[5], true);
	s->present = !(w[0] & FG_STATUS_BST);
	s->fg_temp_dc = s->present ? conv_temp(w[6]) : 200;
	mx_sample_therm(m, s);
	s->temp_dc = s->therm_ok[THERM_BATT] ? s->therm_dc[THERM_BATT] :
					      s->fg_temp_dc;
	s->repsoc_dp = conv_soc_dp(w[7]);
	s->rawsoc_cp = conv_soc_cp(w[7]);
	s->vfsoc_dp = conv_soc_dp(w[8]);
	s->fullcaprep_mah = conv_cap_mah(m, w[9]);
	s->fullcapnom_mah = conv_cap_mah(m, w[10]);
	s->repcap_mah = conv_cap_mah(m, w[11]);
	s->cycles_reg = w[12];
	s->vbyp_mv = conv_vbyp(w[13]);
	s->config = w[14];
	if (!m->temp_changed && w[6] != m->temp_first)
		m->temp_changed = true;

	ret = mx_read_u8(m, MX_ADDR_CHG, CHG_REG_INT_OK, &s->int_ok) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_00, &s->dtls0) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_01, &s->dtls1) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_02, &s->dtls2) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &s->cnfg00) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_02, &s->cnfg02) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_03, &s->cnfg03) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_04, &s->cnfg04) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_09, &s->cnfg09) ?:
	      mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_10, &s->cnfg10);
	if (ret)
		return ret;

	/* BC1.2 result from the USB-C MCU; optional */
	ret = mx_read_u8(m, MX_ADDR_USBC, USBC_REG_BC_STATUS, &bc);
	s->bc = ret ? ret : bc;
	/* chg-49: Rp level and PD contract (status registers, optional) */
	ret = mx_read_u8(m, MX_ADDR_USBC, USBC_REG_CC_STATUS0, &bc);
	s->cc0 = ret ? ret : bc;
	ret = mx_read_u8(m, MX_ADDR_USBC, USBC_REG_PD_STATUS1, &bc);
	s->pd1 = ret ? ret : bc;

	/* cable: max77705_chg_get_property(ONLINE) + BC1.2 type */
	if (s->int_ok & INT_OK_WCIN) {
		s->cable = CABLE_WIRELESS;
		s->input_ma = conv_wcin_ilim(s->cnfg10);
	} else if (s->int_ok & INT_OK_CHGIN) {
		s->cable = CABLE_TA;
		if (s->bc >= 0 && BC_CHGTYP(s->bc) == CHGTYP_SDP)
			s->cable = CABLE_USB;
		else if (s->bc >= 0 && BC_CHGTYP(s->bc) == CHGTYP_CDP)
			s->cable = CABLE_USB_CDP;
		s->input_ma = conv_chgin_ilim(s->cnfg09);
	} else {
		s->cable = CABLE_NONE;
		s->input_ma = 0;
	}
	/*
	 * Raw input state, independent of the cable classification above
	 * (that one only looks at INT_OK and would call a UV/OV input "none").
	 */
	if (DTLS00_CHGIN(s->dtls0) == IN_DTLS_OV || DTLS00_WCIN(s->dtls0) == IN_DTLS_OV)
		s->in_fault = "input overvoltage (CHGIN/WCIN_DTLS 10)";
	else if (DTLS00_CHGIN(s->dtls0) == IN_DTLS_UV || DTLS00_WCIN(s->dtls0) == IN_DTLS_UV)
		s->in_fault = "input undervoltage (CHGIN/WCIN_DTLS 01)";
	else if (!((s->int_ok & INT_OK_CHGIN) && DTLS00_CHGIN(s->dtls0) == IN_DTLS_VALID) &&
		 !((s->int_ok & INT_OK_WCIN) && DTLS00_WCIN(s->dtls0) == IN_DTLS_VALID))
		s->in_fault = "no valid input (CHGIN/WCIN_OK with DTLS 11)";
	else
		s->in_fault = NULL;

	s->vmax_uv = s->cable == CABLE_NONE ? 0 :
		     (s->vbyp_mv > 7500 ? 9000000 : 5000000);

	/* health: max77705_get_charging_health() + sec_battery temperature */
	vbus = s->cable == CABLE_WIRELESS ? DTLS00_WCIN(s->dtls0) :
					    DTLS00_CHGIN(s->dtls0);
	if (s->cable != CABLE_NONE && vbus == 0x2)
		s->health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (DTLS01_BAT(s->dtls1) == 0x5)
		s->health = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
	else if (DTLS01_BAT(s->dtls1) == 0x2)
		s->health = POWER_SUPPLY_HEALTH_DEAD;
	else if (s->cable != CABLE_NONE && s->cable != CABLE_WIRELESS &&
		 vbus <= 0x1 && (DTLS01_CHG(s->dtls1) & 0x8) &&
		 (s->cnfg00 & CNFG00_BUCK) && (s->cnfg00 & CNFG00_CHG))
		/* 4.9 "Under voltage": unknown to healthd, reported as such */
		s->health = POWER_SUPPLY_HEALTH_UNKNOWN;
	else
		s->health = mx_temp_health(m, s->temp_dc);

	/* status: charger state while external power is present */
	prev_status = m->snap.valid ? m->snap.status : POWER_SUPPLY_STATUS_UNKNOWN;
	if (s->cable == CABLE_NONE) {
		s->status = POWER_SUPPLY_STATUS_DISCHARGING;
	} else if (s->health == POWER_SUPPLY_HEALTH_OVERVOLTAGE ||
		   s->health == POWER_SUPPLY_HEALTH_UNKNOWN) {
		s->status = POWER_SUPPLY_STATUS_DISCHARGING;
	} else {
		s->status = chg_dtls_status(DTLS01_CHG(s->dtls1));
		/* power present but charger off: say so */
		if (s->status == POWER_SUPPLY_STATUS_DISCHARGING)
			s->status = POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
	s->charge_type = s->status == POWER_SUPPLY_STATUS_CHARGING ?
			 POWER_SUPPLY_CHARGE_TYPE_FAST : POWER_SUPPLY_CHARGE_TYPE_NONE;

	/* 4.9 max77705_fg_read_avg_current() low-voltage quirk */
	if (s->vcell_mv < 3500 && m->low_avg_cnt < 10 && s->iavg_ma < 0 &&
	    s->status == POWER_SUPPLY_STATUS_CHARGING) {
		s->iavg_ma = 1;
		s->iavg_ua = 1000;
		m->low_avg_cnt++;
	}

	/* sec_bat_set_charging_status(): leaving FULL updates capacity_max */
	if ((m->cap_calc_type & CAP_TYPE_DYNAMIC_SCALE) &&
	    prev_status == POWER_SUPPLY_STATUS_FULL &&
	    s->status != POWER_SUPPLY_STATUS_FULL &&
	    s->status != POWER_SUPPLY_STATUS_CHARGING)
		mx_dynamic_scale(m, 100, s->rawsoc_cp);

	s->capacity = mx_fg_capacity(m, s,
			s->status == POWER_SUPPLY_STATUS_CHARGING ||
			s->status == POWER_SUPPLY_STATUS_FULL);

	/* sec_bat_fullcharged_check(): entering FULL updates capacity_max */
	if ((m->cap_calc_type & CAP_TYPE_DYNAMIC_SCALE) &&
	    s->status == POWER_SUPPLY_STATUS_FULL &&
	    prev_status != POWER_SUPPLY_STATUS_FULL)
		mx_dynamic_scale(m, s->capacity, s->rawsoc_cp);

	/* sec_bat_get_property(CAPACITY) */
	if (s->status == POWER_SUPPLY_STATUS_FULL)
		s->capacity = 100;

	s->valid = true;
	return 0;
}

/* --- charger watchdog kick ------------------------------------------------ */

static bool mx_sample_fresh(const struct mx_snap *s, u64 now)
{
	return now >= s->t_ms && now - s->t_ms < KICK_MAX_AGE_MS;
}

static const char *mx_kick_therm_bad(const struct mx_snap *s, int id)
{
	if (!s->therm_ok[id])
		return "read failed";
	if (!s->therm_fresh[id])
		return "stale (ADC fallback value)";
	if (!s->therm_in_table[id])
		return "outside its table (open/short?)";
	return NULL;
}

/* 4.9 sec_bat_set_current_event() */
static void t49_event(struct mx_ro *m, u8 ev, u8 mask)
{
	m->t49_ev = (m->t49_ev & ~mask) | ev;
}

/* 4.9 has charging off: the reason, else NULL */
static const char *t49_off(const struct mx_ro *m)
{
	switch (m->t49_health) {
	case T49_OVERHEATLIMIT:
		return "USB connector overheat limit (4.9: USB NTC >= 80.0 C; charging off until USB <= 75.0 C and battery 5.0..45.0 C)";
	case T49_OVERHEAT:
		return "battery overheat (4.9: >= 50.0 C, wireless 45.0 C; charging off until <= 45.0 C, wireless 40.0 C)";
	case T49_COLD:
		return "battery cold (4.9: <= 0.0 C; charging off until >= 5.0 C)";
	case T49_SAFETY:
		return "safety timer expired (4.9: charging off until the input is removed)";
	case T49_OV:
		return "input overvoltage (4.9: charging off until it clears)";
	case T49_UV:
		return "input undervoltage (4.9: charging off until it clears)";
	case T49_MISSING:
		return "battery missing (4.9: charging off)";
	case T49_VBAT_OVP:
		return "battery overvoltage: VCELL > 4400 mV twice (4.9 CISD: charging off until the input is removed)";
	}
	if (m->t49_swell && m->t49_block)
		return (m->t49_ev & T49_EV_LOW_SW) ?
		       "swelling (low, 4.9: charging off; ends at >= 10.0 C)" :
		       "swelling (high, 4.9: charging off; ends at <= 39.0 C)";
	/* gate closed: the charger's own termination and recharge run */
	if (m->t49_mode_none && m->t49_block && m->restart_en)
		return "full (4.9: charging off until VCELL <= 4280 mV, then G-CHG-RESTART recharges)";
	return NULL;
}

/*
 * r4 (Sol R4-S4): 4.9 sec_bat_set_charging_status(). Every change to
 * NOT_CHARGING (and DISCHARGING, the detach) restores expired_time and
 * clears prev_safety_time: a temperature, input, battery or timer stop
 * starts the next charge with a full safety timer. 4.9's CHARGING with
 * siop_level != 100 also sets stop_timer (chg-49: battery/siop_level).
 */
static void t49_set_status(struct mx_ro *m, u8 st)
{
	if (st == T49_ST_CHARGING && m->siop != 100)
		m->t49_stop_timer = true;
	if (st == T49_ST_NOTCHG || st == T49_ST_DISCH) {
		m->t49_expired_ms = T49_EXPIRED_MS;
		m->t49_prev_s = 0;
	}
	m->t49_status = st;
}

/*
 * r5: 4.9 sec_bat_set_charge() (sec_battery.c:943-1000): charger_mode;
 * charging_block clear only for CHARGING; any other mode also zeroes
 * cisd.ab_vbat_check_count (:993).
 */
static void t49_set_charge(struct mx_ro *m, u8 mode)
{
	m->t49_chg_mode = mode;
	m->t49_block = mode != T49_CHG_CHARGING;
	if (m->t49_block)
		m->t49_cisd_cnt = 0;
}

/*
 * r5 (Sol R5-S7/S8): 4.9 sec_bat_cisd_check() (sec_cisd.c:40-148), every
 * monitor poll (from sec_bat_get_battery_info()), by status:
 *  - CHARGING or FULL: ab_vbat_check_count = VCELL > 4400 mV ? +1 : 0; at
 *    2 without CISD_STATE_OVER_VOLTAGE: POWER_SUPPLY_EXT_PROP_VBAT_OVP
 *    (sec_battery.c:4360: is_vbatovlo, is_recharging false, charging_mode
 *    NONE, health VBAT_OVP, NOT_CHARGING, CHARGING_OFF; the charging stop,
 *    until unplug), then the state is set;
 *  - NOT_CHARGING: the same count; at 2 only the state is set (no stop).
 *    The set state suppresses a later stop from CHARGING until unplug;
 *  - DISCHARGING: nothing.
 * Reset: count and state at the detach (sec_battery.c:3974-3975); the
 * count also in every sec_bat_set_charge() other than CHARGING (:993).
 * (factory_mode, jig and skip_cisd skip it: not on 6.12.)
 */
static void t49_cisd_check(struct mx_ro *m, const struct mx_snap *s)
{
	if (m->t49_status != T49_ST_CHARGING && m->t49_status != T49_ST_FULL &&
	    m->t49_status != T49_ST_NOTCHG)
		return;
	m->t49_cisd_cnt = s->vcell_mv > T49_CISD_VBAT_MV ? min(m->t49_cisd_cnt + 1, 255) : 0;
	if (m->t49_cisd_cnt < T49_CISD_VBAT_CNT || m->t49_cisd_ov)
		return;
	if (m->t49_status != T49_ST_NOTCHG) {
		/* VBAT_OVP (status is not DISCHARGING here) */
		m->t49_vbatovlo = true;
		m->t49_rechg = false;
		m->t49_mode_none = true;
		m->t49_health = T49_VBAT_OVP;
		t49_set_status(m, T49_ST_NOTCHG);
		t49_set_charge(m, T49_CHG_OFF);
	}
	m->t49_cisd_ov = true;
}

/*
 * 4.9 max77705_get_charging_health() as sec_bat_ovp_uvlo() reads it: OVLO
 * on the input; UVLO/UV on a wired input while charging was expected (CHG_DTLS
 * bit 3, buck and charger on), or kept while the input stays low after one.
 */
static u8 t49_input_health(const struct mx_ro *m, const struct mx_snap *s, u8 dtls)
{
	bool wl = s->cable == CABLE_WIRELESS;
	u8 vbus = wl ? DTLS00_WCIN(s->dtls0) : DTLS00_CHGIN(s->dtls0);

	if (vbus == IN_DTLS_OV)
		return T49_OV;
	if (!wl && vbus <= IN_DTLS_UV &&
	    (((dtls & 0x8) && (s->cnfg00 & CNFG00_BUCK) && (s->cnfg00 & CNFG00_CHG)) ||
	     m->t49_health == T49_UV))
		return T49_UV;
	return T49_GOOD;
}

/*
 * 4.9 sec_bat_calculate_safety_time(): at continue_monitor (every full poll,
 * and the polls that end early) while charging_block is clear. The 3 h
 * (1.5 h after a recharge) are at standard_curr 2850 mA and stretch with
 * a lower current; 5 full polls with a negative average current restart
 * them; with battery/lcd 1 the timer stands still. 4.9's arithmetic and
 * rounding, unchanged.
 */
static void t49_safety_step(struct mx_ro *m, const struct mx_snap *s, u64 now_s)
{
	u64 e = m->t49_expired_ms, el;
	s64 input_power = (s64)s->input_ma * (s->vmax_uv / 1000000) * 1000;
	int cc = conv_chg_cc_ma(s->cnfg02), curr;
	/* 4.9 lcd_status; unknown display state: on (the timer stands still) */
	bool lcd = m->t49_disp != 0;

	if (s->iavg_ma < 0)
		m->t49_dcnt = min(m->t49_dcnt + 1, 255);
	else
		m->t49_dcnt = 0;
	if (m->t49_dcnt >= T49_DCNT) {
		m->t49_expired_ms = T49_EXPIRED_MS;
		m->t49_prev_s = 0;
		m->t49_dcnt = 0;
		return;
	} else if (lcd && m->t49_stop_timer) {
		m->t49_prev_s = 0;
		return;
	}
	if (!m->t49_prev_s)
		m->t49_prev_s = now_s;
	if (input_power > (s64)cc * T49_FLOAT_MV)
		curr = cc;
	else
		curr = (int)div_s64(input_power, T49_FLOAT_MV) * 9 / 10;
	if (lcd && !m->t49_stop_timer)
		m->t49_stop_timer = true;
	else if (!lcd && m->t49_stop_timer)
		m->t49_stop_timer = false;
	if (curr <= 0)
		return;
	el = (now_s - m->t49_prev_s) * 1000;
	e = div_u64(e * T49_STANDARD_CURR, curr);
	e = e <= el ? 0 : e - el;
	m->t49_expired_ms = div_u64(e * curr, T49_STANDARD_CURR);
	m->t49_prev_s = now_s;
}

/*
 * 4.9 sec_bat_check_recharge(), every poll (from sec_bat_voltage_check()):
 * after the full (status FULL, charging_mode NONE), outside swelling. 4.9
 * recharges at VCELL <= 4280 mV (4200 mV with LOW_TEMP) by setting CNFG_00
 * CHG again. With G-CHG-RESTART closed the kick never stopped at the full
 * (the charger's termination ended the charge and its own recharge starts
 * it again): that start, CHG_DTLS back at 0x0-0x2, is the recharge here.
 */
static bool t49_recharge_due(struct mx_ro *m, const struct mx_snap *s, u8 dtls)
{
	int v = (m->t49_ev & T49_EV_LOW_TEMP) ? T49_RECHG_LOWTEMP_MV : T49_RECHG_MV;

	if (m->t49_swell || !m->t49_mode_none)
		return false;
	if (m->t49_status == T49_ST_CHARGING)
		return true;			/* "Re-charging by NOTIMEFULL" */
	if (m->t49_status != T49_ST_FULL)
		return false;
	if (m->restart_en ? s->vcell_mv > v : dtls > 0x2)
		return false;
	m->t49_expired_ms = T49_RECHG_EXPIRED_MS;
	m->t49_prev_s = 0;
	return true;
}

/*
 * int13-fix r2/r3 (owner: match 4.9 exactly). One poll of 4.9's
 * sec_bat_monitor_work() on 4.9's own state, with the crownlte 4.9 DT values
 * (temp_check_count 1, full_check_count 1): every poll (10 s) the voltage
 * check's recharge; every full poll (30 s, polling_time) the safety timer
 * expiry, the temperature check, the swelling check and the full check;
 * then continue_monitor (input limits, safety timer). @tb battery NTC,
 * @tc charger NTC, @tu USB connector NTC, 0.1 C. Returns the reason when
 * 4.9 has charging off, else NULL; mx_kick_t49_limit() checks the limits.
 * 4.9:
 *  - no input (DISCHARGING): the detach sets health GOOD, resets swelling,
 *    mix, chg_limit, recharge and the safety timer; every discharging poll
 *    clears the swelling events and the 1st cold tier;
 *  - safety timer: 3 h of charging at 2850 mA (1.5 h after a recharge),
 *    longer at a lower current, standing still with battery/lcd 1, restarted
 *    by 5 full polls with a negative average current; expired: health
 *    SAFETY_TIMER_EXPIRE, charging off until the input is removed;
 *  - health: OVERHEATLIMIT at a USB NTC >= 80.0 C, kept while USB > 75.0 C
 *    (r3, Sol R3-S1: usb_thermal_source); OVERHEAT at a battery >= 50.0 C
 *    (wireless 45.0 C), COLD at <= 0.0 C: charging off (NOT_CHARGING);
 *    GOOD again only at a battery <= 45.0 C (wireless 40.0 C) and
 *    >= 5.0 C. The poll that enters it skips the swelling check; later ones
 *    run it with NOT_CHARGING, which resets swelling and clears the
 *    swelling events. At the recovery poll 4.9 enters swelling (charging
 *    off) when > 39.0 C or < 10.0 C, else turns charging on (off again if
 *    full and capacity 100 %; the 1st cold tier set when <= 15.0 C, or
 *    < 20.0 C after COLD), and skips the swelling check;
 *  - swelling: enters at >= 41.0 C or <= 5.0 C (charging off, BUCK_OFF,
 *    safety timer restarted), ends at <= 39.0 C and >= 10.0 C (charging on;
 *    1st cold tier when <= 15.0 C, or < 20.0 C after a low swelling);
 *    inside, 4.9 recharges below 4000 mV at CV 4150 mV, 1400 mA (high) or
 *    950 mA (low; wireless 950 mA both) until the charger reports full.
 *    r3 (Sol R3-S2): 4.9 writes CV 4150 mV first; this driver cannot, so
 *    mx_kick_t49_limit() allows that top-up only with the charger's CV
 *    already <= 4150 mV (4350 mV at probe: in the swelling zone charging
 *    resumes only when the temperature recovers);
 *  - full: 4.9's 2nd full (charger FULL with VCELL >= 4250 mV at a capacity
 *    of 100 %) ends the charge with CHG off (charging_mode NONE). Here it
 *    is the charger's own end of charge, CHG_DTLS 0x4 (done), with the same
 *    VCELL and capacity conditions. The kick
 *    stops there only with G-CHG-RESTART open (4.9's recharge needs CHG
 *    set again); closed, the charger's termination and recharge run;
 *  - 1st cold tier (outside swelling): <= 15.0 C CC 950 mA until >= 20.0 C;
 *  - mix (wired): batt >= 42.0 C with charger >= 50.0 C limits the input
 *    to 435 mA (425 mA in CNFG_09) until batt <= 39.0 C;
 *  - wireless chg_limit (wpc_temp_control_source 1, the battery NTC):
 *    >= 38.0 C limits the input to 600 mA until <= 36.0 C;
 *  - the charger NTC alone (sec_bat_check_afc_temp(): 46.0 C / 44.0 C)
 *    limits current only for HV (AFC/QC) inputs or PD at >= 14.5 W, and
 *    then to 1000 mA input / 1700 mA charging (HV) or 1800 / 2100 mA (PD):
 *    6.12 negotiates neither, and both limits are above what the probe-time
 *    checks (CC <= 1500 mA) allow anyway: no charger-NTC rule.
 */
static const char *mx_kick_t49(struct mx_ro *m, const struct mx_snap *s,
			       int tb, int tc, int tu)
{
	u64 now_s = div_u64(s->t_ms, 1000);
	bool wl = s->cable == CABLE_WIRELESS;
	int hi_block = wl ? T49_WPC_HIGH_BLOCK : T49_HIGH_BLOCK;
	int hi_recov = wl ? T49_WPC_HIGH_RECOV : T49_HIGH_RECOV;
	int lo_block = wl ? T49_WPC_LOW_BLOCK : T49_LOW_BLOCK;
	int lo_recov = wl ? T49_WPC_LOW_RECOV : T49_LOW_RECOV;
	u8 dtls = DTLS01_CHG(s->dtls1);
	bool full_poll, en_swelling = false, en_rechg = false;
	u8 pre;

	m->t49_cont = false;
	if (s->cable == CABLE_NONE) {
		if (m->t49_online) {
			/* sec_bat_cable_work() detach (sec_battery.c:3960-4031) */
			m->t49_cv_drop = false;	/* chg-49: :3914-3920 float voltage restored */
			m->t49_online = false;
			m->t49_mode_none = true;
			m->t49_rechg = false;
			m->t49_cisd_cnt = 0;
			m->t49_cisd_ov = false;
			t49_set_status(m, T49_ST_DISCH);
			m->t49_wpc_limit = false;
			m->t49_mix = false;
			m->t49_health = T49_GOOD;
			m->t49_vbatovlo = false;
			t49_set_charge(m, T49_CHG_OFF);
			m->t49_swell = false;	/* no-charge cable: swelling NONE */
		}
		/* every DISCHARGING poll: the swelling check resets swelling */
		m->t49_swell = false;
		m->t49_rechg_edge = false;
		t49_event(m, 0, T49_EV_SW_MODE);
		return NULL;
	}
	if (!m->t49_online) {
		/* sec_bat_cable_work() attach (:4041-4076); polling_count 1 */
		m->t49_online = true;
		if (!m->t49_vbatovlo && (!m->t49_block || !m->t49_swell)) {
			m->t49_mode_none = false;
			t49_set_status(m, m->t49_status == T49_ST_FULL ? T49_ST_FULL :
					  T49_ST_CHARGING);
		}
		if (!m->t49_vbatovlo)
			m->t49_health = T49_GOOD;
		if (!m->t49_vbatovlo && (!m->t49_block || !m->t49_swell))
			t49_set_charge(m, T49_CHG_CHARGING);
		m->t49_poll_s = 0;
	}

	/* polling_count: every 3rd poll (30 s) is a full one, whatever ends it */
	full_poll = !m->t49_poll_s || now_s - m->t49_poll_s >= T49_FULL_POLL_S;
	if (full_poll)
		m->t49_poll_s = now_s;

	/* sec_bat_get_battery_info() -> sec_bat_cisd_check(), every poll */
	t49_cisd_check(m, s);

	/* 1. sec_bat_battery_cable_check() (battery,check_count 0) */
	if (!s->present) {
		m->t49_health = T49_MISSING;
		if (m->t49_status != T49_ST_DISCH) {
			t49_set_status(m, T49_ST_NOTCHG);
			t49_set_charge(m, T49_CHG_BUCK_OFF);
		}
		goto continue_monitor;
	}
	if (m->t49_health == T49_MISSING) {
		m->t49_health = T49_GOOD;
		if (m->t49_status == T49_ST_NOTCHG) {
			t49_set_status(m, T49_ST_CHARGING);
			if (!m->t49_swell)
				t49_set_charge(m, T49_CHG_CHARGING);
		}
	}

	/* 2. sec_bat_voltage_check(): sec_bat_ovp_uvlo(), every poll */
	if (!(m->t49_status == T49_ST_FULL && m->t49_mode_none) &&
	    (m->t49_health == T49_GOOD || m->t49_health == T49_OV ||
	     m->t49_health == T49_UV)) {
		u8 ch = t49_input_health(m, s, dtls);

		if (ch != m->t49_health) {
			/* sec_bat_ovp_uvlo_result() */
			m->t49_health = ch;
			if (ch == T49_GOOD) {
				t49_set_status(m, T49_ST_CHARGING);
				m->t49_mode_none = false;
				if (!m->t49_swell)
					t49_set_charge(m, T49_CHG_CHARGING);
			} else {
				t49_set_status(m, T49_ST_NOTCHG);
				t49_set_charge(m, T49_CHG_OFF);
				m->t49_mode_none = true;
				m->t49_rechg = false;
			}
			goto continue_monitor;
		}
	}

	/* sec_bat_voltage_check(): the recharge */
	if (t49_recharge_due(m, s, dtls)) {
		m->t49_mode_none = false;
		m->t49_rechg = true;
		if (!m->t49_swell)
			t49_set_charge(m, T49_CHG_CHARGING);
		m->t49_rechg_edge = m->restart_en;
		goto continue_monitor;
	}
	/* the short polls end here (4.9 skip_current_monitor) */
	if (!full_poll)
		return t49_off(m);

	/* 3. sec_bat_time_management() */
	if (!m->t49_block && m->t49_expired_ms == 0 &&
	    (m->t49_status == T49_ST_CHARGING || m->t49_status == T49_ST_FULL)) {
		m->t49_mode_none = true;
		m->t49_health = T49_SAFETY;
		t49_set_status(m, T49_ST_NOTCHG);
		m->t49_rechg = false;
		t49_set_charge(m, T49_CHG_OFF);
		goto continue_monitor;
	}

	/* 4. sec_bat_temperature_check(): only from these healths */
	if (m->t49_health != T49_GOOD && m->t49_health != T49_OVERHEAT &&
	    m->t49_health != T49_COLD && m->t49_health != T49_OVERHEATLIMIT)
		goto continue_monitor;
	pre = m->t49_health;
	if (tu >= T49_HIGHLIMIT_BLOCK)
		m->t49_health = T49_OVERHEATLIMIT;
	else if (tu > T49_HIGHLIMIT_RECOV && m->t49_health == T49_OVERHEATLIMIT)
		;
	else if (tb >= hi_block)
		m->t49_health = T49_OVERHEAT;
	else if (tb <= hi_recov && tb >= lo_recov)
		m->t49_health = T49_GOOD;
	else if (tb <= lo_block)
		m->t49_health = T49_COLD;
	if (m->t49_health != T49_GOOD) {
		if (m->t49_health != pre) {
			t49_set_status(m, T49_ST_NOTCHG);	/* R4-S4: timer restored */
			t49_set_charge(m, m->t49_health == T49_COLD ? T49_CHG_OFF :
					  T49_CHG_BUCK_OFF);
			goto continue_monitor;	/* before the swelling check */
		}
		/* later polls: the buck back on below 4150 mV (overheat only) */
		if (m->t49_health != T49_COLD && m->t49_chg_mode == T49_CHG_BUCK_OFF &&
		    s->vcell_mv < T49_SWELL_CV_MV)
			t49_set_charge(m, T49_CHG_OFF);
		/* then the swelling check sees NOT_CHARGING */
		m->t49_swell = false;
		t49_event(m, 0, T49_EV_SW_MODE);
		goto continue_monitor;
	}
	if (m->t49_status == T49_ST_NOTCHG) {
		/* "recovered from not charging"; no swelling check this poll */
		t49_set_status(m, s->capacity >= 100 ? T49_ST_FULL : T49_ST_CHARGING);
		if (tb > T49_SWELL_HIGH_RECOV || tb < T49_SWELL_LOW_RECOV_2ND) {
			m->t49_swell = true;
			t49_set_charge(m, T49_CHG_BUCK_OFF);
			if (tb > T49_SWELL_HIGH_RECOV)
				t49_event(m, T49_EV_HIGH_SW, T49_EV_HIGH_SW);
			else
				t49_event(m, T49_EV_LOW_SW, T49_EV_LOW_SW);
		} else {
			m->t49_cv_drop = false;	/* chg-49: :2096-2100 "restore 4.4V float voltage" */
			t49_set_charge(m, m->t49_status == T49_ST_FULL && m->t49_mode_none ?
					  T49_CHG_OFF : T49_CHG_CHARGING);
			if (tb <= T49_COOL_BLOCK || (tb < T49_COOL_RECOV && pre == T49_COLD))
				t49_event(m, T49_EV_LOW_TEMP, T49_EV_SW_MODE);
		}
		goto continue_monitor;
	}

	/* sec_bat_swelling_check() */
	if (!m->t49_swell) {
		if (tb >= T49_SWELL_HIGH_BLOCK || tb <= T49_SWELL_LOW_BLOCK_2ND) {
			m->t49_swell = true;
			t49_set_charge(m, T49_CHG_BUCK_OFF);
			t49_event(m, tb >= T49_SWELL_HIGH_BLOCK ? T49_EV_HIGH_SW : T49_EV_LOW_SW,
				  T49_EV_SW_MODE);
			en_swelling = true;
		} else if (tb <= T49_COOL_BLOCK && !(m->t49_ev & T49_EV_LOW_TEMP)) {
			t49_event(m, T49_EV_LOW_TEMP, T49_EV_LOW_TEMP);
		} else if (tb >= T49_COOL_RECOV && (m->t49_ev & T49_EV_LOW_TEMP)) {
			t49_event(m, 0, T49_EV_LOW_TEMP);
		}
	}
	if (m->t49_swell) {
		if (tb <= T49_SWELL_HIGH_RECOV && tb >= T49_SWELL_LOW_RECOV_2ND) {
			m->t49_swell = false;
			m->t49_mode_none = false;	/* charging_mode 1ST */
			if (tb <= T49_COOL_BLOCK ||
			    (tb < T49_COOL_RECOV && (m->t49_ev & T49_EV_LOW_SW)))
				t49_event(m, T49_EV_LOW_TEMP, T49_EV_SW_MODE);
			else
				t49_event(m, 0, T49_EV_SW_MODE);
			t49_set_charge(m, T49_CHG_CHARGING);
			m->t49_cv_drop = false;	/* chg-49: :1615-1618 normal float voltage */
		} else if (s->vcell_mv < T49_SWELL_RECHG_MV && m->t49_block) {
			m->t49_mode_none = false;	/* charging_mode 1ST */
			en_rechg = true;
			m->t49_cv_drop = true;	/* chg-49: :1629-1632 drop float voltage first */
			t49_set_charge(m, T49_CHG_CHARGING);
			if (tb < T49_SWELL_LOW_RECOV_2ND)
				t49_event(m, T49_EV_LOW_SW, T49_EV_SW_MODE);
			else if (tb > T49_SWELL_HIGH_RECOV)
				t49_event(m, T49_EV_HIGH_SW, T49_EV_SW_MODE);
		}
	}
	if (en_swelling && !en_rechg) {
		/* "SAFETY TIME RESET (SWELLING MODE CHARING STOP!)" */
		m->t49_expired_ms = T49_EXPIRED_MS;
		m->t49_prev_s = 0;
	}
	if (m->t49_swell && !m->t49_block) {
		/* sec_bat_swelling_fullcharged_check(): the charger reports FULL */
		if (chg_dtls_status(dtls) == POWER_SUPPLY_STATUS_FULL) {
			m->t49_mode_none = true;
			m->t49_rechg = false;
			t49_set_charge(m, T49_CHG_OFF);
			m->t49_expired_ms = T49_EXPIRED_MS;
			m->t49_prev_s = 0;
		}
	} else if (!m->t49_mode_none && dtls == 0x4 &&
		   s->vcell_mv >= T49_FULL_VCELL_MV && s->capacity >= 100) {
		/* sec_bat_fullcharged_check(): the 2nd full (4.9: only at 100 %) */
		t49_set_status(m, T49_ST_FULL);
		m->t49_mode_none = true;
		m->t49_rechg = false;
		t49_set_charge(m, T49_CHG_OFF);
	}

continue_monitor:
	m->t49_cont = true;	/* chg-49: 4.9 calls sec_bat_set_charging_current() here */
	/* sec_bat_set_charging_current(): mix (wired), wpc chg_limit (wireless) */
	/* chg-49: 4.9 checks the mix limit only at siop_level >= 100 */
	m->t49_mix = !wl && m->siop >= 100 &&
		     ((!m->t49_mix && tb >= T49_MIX_BATT && tc >= T49_MIX_CHG) ||
		      (m->t49_mix && tb > T49_MIX_RECOV));
	m->t49_wpc_limit = wl && ((!m->t49_wpc_limit && tb >= T49_WPC_LIMIT_TEMP) ||
				  (m->t49_wpc_limit && tb > T49_WPC_LIMIT_RECOV));
	if (!m->t49_block)
		t49_safety_step(m, s, now_s);
	return t49_off(m);
}

/*
 * The current limits of the 4.9 state (sec_bat_set_charging_current(): the
 * low swelling event, the high one, then the 1st cold tier; the mix and
 * wireless input limits), and r3 (Sol R3-S2) the swelling CV. The kick is
 * allowed only when the charger's own setting is within them.
 */
static const char *mx_kick_t49_limit(const struct mx_ro *m, const struct mx_snap *s)
{
	bool wl = s->cable == CABLE_WIRELESS;
	int cc = conv_chg_cc_ma(s->cnfg02), cap = 0;
	const char *why = NULL;

	if (s->cable == CABLE_NONE)
		return NULL;
	if (m->t49_swell && !m->t49_block && conv_float_mv(s->cnfg04) > T49_SWELL_CV_MV)
		return "swelling zone: CV above 4.9's swelling 4150 mV (4.9 writes it before a top-up; G-CHG-CV closed): no top-up until the temperature recovers";
	if (m->t49_ev & T49_EV_LOW_SW) {
		cap = wl ? T49_SWELL_WC_CC_MA : T49_SWELL_LOW_CC_MA;
		why = "low swelling: CC above 4.9's 950 mA";
	} else if (m->t49_ev & T49_EV_HIGH_SW) {
		cap = wl ? T49_SWELL_WC_CC_MA : T49_SWELL_HIGH_CC_MA;
		why = wl ? "high swelling: CC above 4.9's wireless 950 mA" :
			   "high swelling: CC above 4.9's 1400 mA";
	} else if (m->t49_ev & T49_EV_LOW_TEMP) {
		cap = wl ? T49_SWELL_WC_CC_MA : T49_SWELL_LOW_CC_MA;
		why = "cold tier (<= 15.0 C until 20.0 C): CC above 4.9's 950 mA";
	}
	if (cap && cc > cap)
		return why;
	if (m->t49_mix && s->input_ma > T49_MIX_INPUT_MA)
		return "mix limit (batt >= 42.0 C, chg >= 50.0 C until batt <= 39.0 C): input above 4.9's 425 mA";
	if (m->t49_wpc_limit && s->input_ma > T49_WPC_INPUT_MA)
		return "wireless limit (batt >= 38.0 C until <= 36.0 C): input above 4.9's 600 mA";
	return NULL;
}

/*
 * int14 r5 (Sol R4-S1): CNFG_00 as the kick check accepts it: the probe value,
 * or the probe value with CHG cleared while this driver owes the CHG-on (a
 * restart whose CHG-on failed, or CHG left cleared over an unplug). The CHG-on
 * itself runs only after the whole check passed (mx_chg_restart_gate()).
 * fix round 3 (Sol R3-S10): no reference while it is pending (a boost on at
 * probe, mx_c00_ref_init()): nothing is accepted then.
 */
static bool mx_cnfg00_ok(const struct mx_ro *m, u8 cnfg00)
{
	u8 want = m->chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST];

	if (m->c00_pending)
		return false;
	return cnfg00 == want ||
	       ((m->restart_off || m->chg_reinit) && (want & MX_RESTART_CHG) &&
		cnfg00 == (want & ~MX_RESTART_CHG));
}

/*
 * fix round 3 (Sol R3-S10): CNFG_00 at probe with the USB-C boost on
 * (OTG|BOOST: a device on the port at boot, or a boost left on by the boot
 * firmware or a previous kernel). That value is no reference for charging:
 * the reference becomes the probe value without the boost bits, pending
 * until mx_c00_ref_check() has verified it. While it is pending CNFG_00 is
 * accepted nowhere: no kick, no chg-49 write, no G-CHG-RESTART write.
 * Caller: probe, before mx_chg49_arm().
 */
static void mx_c00_ref_init(struct mx_ro *m)
{
	u8 *p = &m->chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST];

	if (!(*p & CNFG00_OTG_BOOST))
		return;
	m->c00_boot = *p;
	*p &= ~CNFG00_OTG_BOOST;
	m->c00_pending = true;
	dev_warn(m->dev, "CNFG_00 %02x at probe with the USB-C boost on: charger reference %02x pending until the boost is off and CNFG_00 reads it twice (no kick, no chg-49 or G-CHG-RESTART write before)\n",
		 m->c00_boot, *p);
}

/*
 * fix round 3 (Sol R3-S10): the pending reference, on every fresh valid
 * sample. Verified when the boost bits are off and CNFG_00 equals the
 * reference on two samples in a row, the reference a charger mode (BUCK and
 * WDTEN set); anything else keeps it pending (and the boot without charging
 * until it matches: fail closed). A reference with CHG cleared (the boost ran
 * without the charger) then gets CHG, as an owed CHG-on of G-CHG-RESTART
 * (4.9 sets charging again after the OTG detach): set at the first poll in
 * which 4.9 would charge, as after an unplug; with G-CHG-RESTART closed the
 * reference stays as it is. Caller holds m->lock.
 */
static void mx_c00_ref_check(struct mx_ro *m, const struct mx_snap *s)
{
	u8 *p = &m->chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST], ref = *p;

	if (!m->c00_pending)
		return;
	if ((s->cnfg00 & CNFG00_OTG_BOOST) || s->cnfg00 != ref ||
	    (ref & (CNFG00_BUCK | CNFG00_WDTEN)) != (CNFG00_BUCK | CNFG00_WDTEN)) {
		m->c00_seen = 0;
		if (!(s->cnfg00 & CNFG00_OTG_BOOST) && !m->c00_logged) {
			m->c00_logged = true;
			dev_warn(m->dev, "boost off, but CNFG_00 %02x is not the reference %02x (probe %02x without OTG|BOOST, a charger mode): no kick and no charger write until it is\n",
				 s->cnfg00, ref, m->c00_boot);
		}
		return;
	}
	if (++m->c00_seen < 2)
		return;
	m->c00_pending = false;
	if (!(ref & MX_RESTART_CHG) && m->restart_en) {
		*p |= MX_RESTART_CHG;
		m->chg_reinit = true;
	}
	dev_info(m->dev, "boost off: CNFG_00 %02x verified on two samples: charger reference %02x%s\n",
		 s->cnfg00, *p, *p != ref ? " (CHG set again at the first poll in which 4.9 would charge, G-CHG-RESTART)" : "");
}

/*
 * The kick's battery and input checks (after the 4.9 policy step): NULL when
 * they pass. chg-49 raises currents only then.
 */
static const char *mx_kick_batt_input(const struct mx_snap *s)
{
	if (!s->present)
		return "battery not present";
	if (s->vcell_mv > KICK_VCELL_MAX_MV || s->avgvcell_mv > KICK_VCELL_MAX_MV)
		return "VCELL high";
	if (s->vcell_mv < KICK_VCELL_MIN_MV || s->avgvcell_mv < KICK_VCELL_MIN_MV)
		return "VCELL implausibly low";
	/* UNKNOWN = input undervoltage (4.9 HEALTH_UNDERVOLTAGE: charging off) */
	if (s->health != POWER_SUPPLY_HEALTH_GOOD)
		return "battery/input health not good";
	if (!((s->int_ok & INT_OK_BATP) || !DTLS00_BATP(s->dtls0)))
		return "charger reports no battery";
	if (s->status == POWER_SUPPLY_STATUS_UNKNOWN ||
	    chg_dtls_status(DTLS01_CHG(s->dtls1)) == POWER_SUPPLY_STATUS_UNKNOWN)
		return "unknown charger state";
	if (s->cable == CABLE_NONE && DTLS01_CHG(s->dtls1) <= 0x3)
		return "charging state without input";
	if (s->in_fault)
		return s->in_fault;
	return NULL;
}

/* --- chg-49: owner gates G-CHG-CURRENT and G-CHG-CV ---------------------- */

/*
 * Register codes as 4.9 writes them: max77705_set_input_current(),
 * _set_charge_current(), _set_topoff_current(), _set_float_voltage().
 */
static u8 c49_ilim_code(int ma)
{
	ma = min(ma, 3200);
	return ma < 100 ? 0 : ma / 25 - 1;
}

static u8 c49_cc_code(int ma)
{
	ma = min(ma, 3150);
	return ma < 100 ? 0 : ma / 50;
}

static u8 c49_to_code(int ma)
{
	ma = clamp(ma, 150, 500);
	return (ma - 150) / 50;
}

static u8 c49_cv_code(int mv)
{
	return mv <= 4000 ? 0 : mv >= 4500 ? 0x23 :
	       mv <= 4200 ? (mv - 4000) / 50 : (mv - 4200) / 10 + 4;
}

static int conv_topoff_ma(u8 r)
{
	return (r & MX_C49_MASK_TO) * 50 + 150;
}

/* G-CHG-CURRENT is live (armed, not fallen back) */
static bool mx_c49_live(const struct mx_ro *m)
{
	return m->c49_cur_en && !m->c49_dead;
}

/*
 * The 4.9 cable type (4.9 max77705_muic_check_new_dev()/_resolve_chgtyp(),
 * sec_bat_cable_check()): BC1.2 CHGTYP, a DCD timeout on an SDP and the
 * proprietary PRCHGTYP 1..5 (Samsung 2 A, Apple) on an SDP/CDP, which 4.9 MUIC
 * resolves to UNOFFICIAL_TA, battery cable TA (one type here: no reset between
 * them, as 4.9 sees no cable change). A PD contract (PSRDY) is 4.9's PDIC, whose PDO list this
 * driver does not read: conservative values. @hv: VBYP above 7.5 V on two samples.
 */
static int mx_chg49_type(const struct mx_snap *s, bool hv)
{
	u8 pr;

	if (s->cable == CABLE_NONE)
		return C49_NONE;
	if (s->cable == CABLE_WIRELESS)
		return C49_WIRELESS;
	if (s->bc < 0 || s->cc0 < 0 || s->pd1 < 0)
		return C49_UNKNOWN;
	if (s->pd1 & PD1_PSRDY)
		return C49_PD;
	if (hv)
		return C49_HV;
	pr = BC_PRCHGTYP(s->bc);
	switch (BC_CHGTYP(s->bc)) {
	case CHGTYP_SDP:
		if (s->bc & BC_DCDTMO)
			return C49_TIMEOUT;
		return pr >= 1 && pr <= 5 ? C49_TA : C49_USB;
	case CHGTYP_CDP:
		return pr >= 1 && pr <= 5 ? C49_TA : C49_CDP;
	case CHGTYP_DCP:
		return C49_TA;
	default:
		return C49_TIMEOUT;	/* VBUS without a BC1.2 result */
	}
}

/*
 * 4.9 charging_current[cable_type] (DT cable-info), with
 * sec_bat_set_rp_current() for USB and TA: the source's Rp while we sink
 * (CCStat 1) on a non-PD source: 3.0 A -> 3000/2850 mA, 1.5 A -> 1500/1500
 * mA, default -> the table.
 */
static void mx_chg49_table(const struct mx_snap *s, int type, int *in, int *cc, bool *rp)
{
	*rp = false;
	switch (type) {
	case C49_USB:
		*in = C49_USB_IN;
		*cc = C49_USB_CC;
		break;
	case C49_TA:
		*in = C49_TA_IN;
		*cc = C49_TA_CC;
		break;
	case C49_CDP:
		*in = *cc = C49_CDP_CUR;
		return;
	case C49_HV:
		*in = C49_HV_IN;
		*cc = C49_HV_CC;
		return;
	default:
		*in = *cc = C49_TIMEOUT_CUR;
		return;
	}
	if (CC0_CCSTAT(s->cc0) != 1)
		return;
	switch (CC0_CCISTAT(s->cc0)) {
	case 3:
		*in = C49_RP3_IN;
		*cc = C49_MAX_CC;
		*rp = true;
		break;
	case 2:
		*in = *cc = C49_RP2_CUR;
		*rp = true;
		break;
	case 1:
		*rp = true;		/* default Rp: the table values */
		break;
	}
}

/*
 * fix round 1 (Sol R1-S2/S3): the conservative values, for every cable type
 * this driver does not program (none, PD, wireless, 9 V without the
 * sub-switch, an unreadable USB-C status) and as the ceiling of a fallback:
 * never above the probe values nor the lowest 4.9 wired limits: input 425 mA
 * (the mix limit, CNFG_09 0x10), charging current 500 mA (TIMEOUT), so below
 * every 4.9 cap for any cable and state; topoff at most 4.9's 200 mA (fix
 * round 2: the probe topoff can be above 4.9's range, up to 500 mA, which
 * the writer refuses: a change to these values then fell back).
 */
static void mx_c49_cons(const struct mx_ro *m, struct mx_c49 *t)
{
	const u8 *p = m->chg_cfg0;

	t->cons = true;
	t->in_code = min_t(u8, p[CHG_REG_CNFG_09 - CHG_REG_CNFG_FIRST] & MX_C49_MASK_ILIM,
			   c49_ilim_code(C49_CONS_IN));
	t->cc_code = min_t(u8, p[CHG_REG_CNFG_02 - CHG_REG_CNFG_FIRST] & MX_C49_MASK_CC,
			   c49_cc_code(C49_CONS_CC));
	t->to_code = min_t(u8, p[CHG_REG_CNFG_03 - CHG_REG_CNFG_FIRST] & MX_C49_MASK_TO,
			   c49_to_code(C49_TOPOFF));
	t->in_ma = conv_chgin_ilim(t->in_code);
	t->cc_ma = conv_chg_cc_ma(t->cc_code);
	t->to_ma = conv_topoff_ma(t->to_code);
}

/* the float voltage of 4.9's state (cv_drop: the swelling 4150 mV) */
static void mx_c49_cv(const struct mx_ro *m, struct mx_c49 *t)
{
	t->cv_mv = m->t49_cv_drop ? C49_FLOAT_DROP_MV : T49_FLOAT_MV;
	t->cv_code = c49_cv_code(t->cv_mv);
}

/*
 * 4.9 sec_bat_set_charging_current() for @t->type, in 4.9's order: the table
 * (and Rp), aicl_current, the mix limit (input 435 mA at 5 V), the
 * charger-NTC limit sec_bat_check_afc_temp() (HV inputs, or a connection
 * that reached 14.5 W: 46.0 C / 44.0 C), SIOP below 100, the swelling and
 * cold-tier charging current, topoff 200 mA; the float voltage from 4.9's
 * swelling state (t49_cv_drop). The types this driver does not program get
 * the conservative values. Updates 4.9's chg_limit and max_charge_power.
 * Caller holds m->lock.
 */
static void mx_chg49_target(struct mx_ro *m, const struct mx_snap *s, int tc,
			    struct mx_c49 *t)
{
	int in, cc, tin, tcc, vin = t->type == C49_HV ? 9 : 5;

	mx_c49_cv(m, t);
	t->rp = false;
	if (!m->c49_cur_en || t->type <= C49_WIRELESS ||
	    (t->type == C49_HV && !m->c49_hv_en)) {
		mx_c49_cons(m, t);
		return;
	}
	t->cons = false;
	mx_chg49_table(s, t->type, &tin, &tcc, &t->rp);
	in = m->c49_aicl_ma ? m->c49_aicl_ma : tin;
	cc = tcc;
	if (m->t49_mix) {
		/* sec_bat_check_mix_temp(); it skips the heating control below */
		in = min(T49_FLOAT_MV * C49_MIX_MAX_IN / (vin * 90) / 10, C49_MIX_MAX_IN);
	} else if (m->siop >= 100) {
		bool hvw = t->type == C49_HV, pw = m->c49_max_mw >= C49_PD_POWER_MW;

		if (!m->c49_chg_limit && hvw && tc >= C49_CHG_HIGH_TEMP) {
			in = C49_CHG_LIMIT_IN;
			cc = C49_CHG_LIMIT_CC;
			m->c49_chg_limit = true;
		} else if (!m->c49_chg_limit && pw && tc >= C49_CHG_HIGH_TEMP) {
			in = C49_TA_IN;		/* default_input_current */
			cc = C49_TA_CC;
			m->c49_chg_limit = true;
		} else if (m->c49_chg_limit && (hvw || pw)) {
			if (tc <= C49_CHG_HIGH_RECOV) {
				in = tin;
				cc = tcc;
				m->c49_chg_limit = false;
			} else {
				in = C49_CHG_LIMIT_IN;
				cc = C49_CHG_LIMIT_CC;
			}
		}
	}
	if (m->siop < 100) {	/* sec_bat_get_charging_current_by_siop(), wired */
		cc = min(cc, C49_SIOP_CC);
		in = min(in, t->type == C49_HV ? C49_SIOP_HV_IN : C49_SIOP_IN);
	}
	if (m->t49_ev & T49_EV_LOW_SW)
		cc = min(cc, T49_SWELL_LOW_CC_MA);
	else if (m->t49_ev & T49_EV_HIGH_SW)
		cc = min(cc, T49_SWELL_HIGH_CC_MA);
	else if (m->t49_ev & T49_EV_LOW_TEMP)
		cc = min(cc, T49_SWELL_LOW_CC_MA);
	t->in_ma = in;
	t->cc_ma = cc;
	t->to_ma = C49_TOPOFF;
	t->in_code = c49_ilim_code(in);
	t->cc_code = c49_cc_code(cc);
	t->to_code = c49_to_code(C49_TOPOFF);
	/* 4.9 charge_power = input_voltage * input_current, max_charge_power */
	m->c49_max_mw = max(m->c49_max_mw, vin * in);
}

/*
 * fix round 2 (Sol R2-S7): the bits of @reg chg-49 compares and keeps. With
 * a chg-49 gate armed, CNFG_02 is shared with the USB-C boost (int15 G-OTG):
 * chg-49 owns CHG_CC (bits 5:0); OTG_ILIM (bits 7:6) is the boost's, which
 * chg-49 never compares, latches on or writes (its writes keep the bits
 * just read under the shared lock). With every chg-49 gate closed the kick
 * check compares the whole byte, as int14.
 */
static u8 mx_c49_own(const struct mx_ro *m, u8 reg)
{
	return reg == MX_C49_REG_CNFG_02 && (m->c49_cur_en || m->c49_cv_en) ?
	       MX_C49_OWN_02 : 0xff;
}

/* CNFG_00 and CNFG_02: read-modify-written under the shared CHG_CNFG lock */
static bool mx_c49_shared(u8 reg)
{
	return reg == MX_C49_REG_CNFG_02 || reg == CHG_REG_CNFG_00;
}

/* index into c49_regs[] and c49_try[] */
static int mx_c49_idx(u8 reg)
{
	switch (reg) {
	case MX_C49_REG_CNFG_04:
		return 0;
	case MX_C49_REG_CNFG_09:
		return 1;
	case MX_C49_REG_CNFG_02:
		return 2;
	default:
		return 3;
	}
}

/* fix round 2: an I2C transfer error, nothing read that was wrong */
static bool mx_c49_transport(const char *why)
{
	return why == c49_e_rd || why == c49_e_wr || why == c49_e_rb ||
	       why == c49_e_rd2 || why == c49_e_wr2;
}

/*
 * One field of one register, read-modify-write, read back. The bits chg-49
 * owns there (mx_c49_own()) must be what this driver expects (@exp: the
 * probe value or its own last verified write); the byte written is the byte
 * just read with only @field changed. CNFG_02 holds the shared CHG_CNFG lock
 * from the read through the read-back (fix round 2, Sol R2-S7: the USB-C
 * boost's OTG_ILIM RMW cannot interleave). NULL when the register holds
 * @field afterwards; *@exp and *@rbp then are the verified register value.
 * A write that was not read back stays in c49_try[] (it may have reached
 * the register: the recovery accepts it). Caller holds m->lock (lock order:
 * m->lock, then the shared leaf lock).
 */
static const char *mx_chg49_set(struct mx_ro *m, u8 reg, u8 mask, u8 field, u8 *exp, u8 *rbp)
{
	int *try = &m->c49_try[mx_c49_idx(reg)];
	const char *why = NULL;
	u8 old, rb, want;
	int ret;

	if (mx_c49_shared(reg))
		exynos9810_max77705_chg_cnfg00_lock();
	if (mx_read_u8(m, MX_ADDR_CHG, reg, &old)) {
		why = c49_e_rd;
		goto out;
	}
	if ((old ^ *exp) & mx_c49_own(m, reg)) {
		why = "register changed outside this driver";
		goto out;
	}
	want = (old & ~mask) | (field & mask);
	if (want == old) {
		*exp = old;
		goto out;
	}
	m->writes++;
	m->c49_writes++;
	*try = want;
	ret = mx_chg49_write(m->adap, reg, old, mask, field);
	if (ret == -EPERM) {
		*try = -1;		/* refused here: nothing sent */
		why = "write refused (outside 4.9's range)";
	} else if (ret < 0) {
		why = c49_e_wr;
	} else if (mx_read_u8(m, MX_ADDR_CHG, reg, &rb)) {
		why = c49_e_rb;
	} else if (rb != want) {
		why = "read-back is not the value written";
	} else {
		*exp = rb;
		*try = -1;
	}
out:
	if (mx_c49_shared(reg))
		exynos9810_max77705_chg_cnfg00_unlock();
	*rbp = *exp;
	return why;
}

static const struct {
	u8 reg, mask;
	const char *name;
} c49_regs[] = {	/* order: CV, input, charging current, topoff */
	{ MX_C49_REG_CNFG_04, MX_C49_MASK_CV, "CNFG_04 CV" },
	{ MX_C49_REG_CNFG_09, MX_C49_MASK_ILIM, "CNFG_09 CHGIN_ILIM" },
	{ MX_C49_REG_CNFG_02, MX_C49_MASK_CC, "CNFG_02 CHG_CC" },
	{ MX_C49_REG_CNFG_03, MX_C49_MASK_TO, "CNFG_03 TO_ITH" },
};

static u8 *mx_c49_exp(struct mx_ro *m, u8 reg)
{
	switch (reg) {
	case MX_C49_REG_CNFG_02:
		return &m->c49_exp02;
	case MX_C49_REG_CNFG_03:
		return &m->c49_exp03;
	case MX_C49_REG_CNFG_04:
		return &m->c49_exp04;
	default:
		return &m->c49_exp09;
	}
}

/* the sample's copy of a chg-49 register */
static u8 *mx_c49_smp(struct mx_snap *s, u8 reg)
{
	switch (reg) {
	case MX_C49_REG_CNFG_02:
		return &s->cnfg02;
	case MX_C49_REG_CNFG_03:
		return &s->cnfg03;
	case MX_C49_REG_CNFG_04:
		return &s->cnfg04;
	default:
		return &s->cnfg09;
	}
}

/* the field this driver wants in @reg for @t */
static u8 mx_c49_code(const struct mx_c49 *t, u8 reg)
{
	switch (reg) {
	case MX_C49_REG_CNFG_02:
		return t->cc_code;
	case MX_C49_REG_CNFG_03:
		return t->to_code;
	case MX_C49_REG_CNFG_04:
		return t->cv_code;
	default:
		return t->in_code;
	}
}

/*
 * chg-49's CNFG_00 writes (G-CHG-RESTART's CHG bit 0, 4.9
 * set_charger_state()), field only (fix round 2, Sol R2-S7): under the
 * shared CHG_CNFG lock from the read through the read-back, the byte just
 * read with only CHG changed; never the boost's OTG|BOOST bits (int15
 * G-OTG) or any other bit. 0: done; 1: a transfer error; 2: the read-back
 * is not the byte written. CHG-off clears CHG whatever the other bits hold
 * (it only ends charging). Caller holds m->lock.
 */
static int mx_chg49_chg_off(struct mx_ro *m)
{
	u8 v, rb;
	int st = 0;

	exynos9810_max77705_chg_cnfg00_lock();
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v)) {
		st = 1;
	} else if (v & MX_RESTART_CHG) {
		m->writes++;
		if (mx_chg_restart_write(m->adap, v, false) < 0 ||
		    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &rb))
			st = 1;
		else if (rb != (v & ~MX_RESTART_CHG))
			st = 2;
	}
	exynos9810_max77705_chg_cnfg00_unlock();
	return st;
}

/*
 * The recovery's one CHG-on: only from exactly the probe value with CHG
 * cleared (no boost bits, nothing else changed), to the probe value, read
 * back. 0: done; 1: a transfer error; 2: CNFG_00 not in that state, or the
 * read-back is not the probe value; 3: the boost is on (wait); 4: no valid
 * input any more (fix round 3, Sol R3-S9: INT_OK and DETAILS_00 read again
 * under the lock right before the write; an unplug after the sample: wait).
 * Caller holds m->lock.
 */
static int mx_chg49_chg_on(struct mx_ro *m)
{
	u8 want = m->chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST];
	u8 off = want & ~MX_RESTART_CHG, v, rb, ok, d0;
	int st = 0;

	exynos9810_max77705_chg_cnfg00_lock();
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_INT_OK, &ok) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_00, &d0) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v)) {
		st = 1;
	} else if (DTLS00_CHGIN(d0) == IN_DTLS_OV || DTLS00_WCIN(d0) == IN_DTLS_OV ||
		   DTLS00_CHGIN(d0) == IN_DTLS_UV || DTLS00_WCIN(d0) == IN_DTLS_UV ||
		   !(((ok & INT_OK_CHGIN) && DTLS00_CHGIN(d0) == IN_DTLS_VALID) ||
		     ((ok & INT_OK_WCIN) && DTLS00_WCIN(d0) == IN_DTLS_VALID))) {
		st = 4;		/* the input is not valid (as mx_sample()'s input fault) */
	} else if ((v & CNFG00_OTG_BOOST) && !(off & CNFG00_OTG_BOOST)) {
		st = 3;
	} else if (v != off) {
		st = 2;
	} else if (want != off) {
		m->writes++;
		if (mx_chg_restart_write(m->adap, v, true) < 0 ||
		    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &rb))
			st = 1;
		else if (rb != want)
			st = 2;
	}
	exynos9810_max77705_chg_cnfg00_unlock();
	return st;
}

/*
 * No safe state could be verified (fix round 1, Sol R1-S2). No kick, and
 * charging ends now where a gate allows a write that ends it: with
 * G-CHG-RESTART open, CNFG_00 CHG cleared (mx_chg49_chg_off()), read back;
 * a CHG-off that failed on a transfer error is tried again at every poll.
 * fix round 2: @transport (the failure was only an I2C transfer error) with
 * G-CHG-RESTART open starts the bounded recovery (mx_chg49_recover());
 * anything else latches: no kick and no CHG-on for the rest of the boot.
 * Without G-CHG-RESTART (or while CHG is not cleared) the charger runs on
 * whatever it holds until its watchdog expires (~80 s, from the q34/q48
 * logs) and then stays off. Caller holds m->lock.
 */
static void mx_chg49_unsafe(struct mx_ro *m, const char *why, bool transport)
{
	int st;

	m->c49_aicl_run = false;
	if (m->c49_unsafe) {
		if (!transport && !m->c49_latched) {
			m->c49_latched = true;
			dev_err(m->dev, "chg-49: %s during the recovery: no kick and no CHG-on for the rest of the boot\n",
				why);
		}
		return;
	}
	m->c49_unsafe = true;
	m->c49_recov_n = 0;
	m->c49_recov_at = ktime_to_ms(ktime_get_boottime()) + C49_RECOV_MS;
	if (!transport || !m->restart_en || m->c49_recovered >= C49_RECOV_BOOT)
		m->c49_latched = true;
	if (!m->restart_en) {
		dev_err(m->dev, "chg-49: no safe charger state could be verified (%s): no kick for the rest of the boot; G-CHG-RESTART closed, so the charger runs on its present settings until its watchdog expires (~80 s) and then stays off until a reboot\n",
			why);
		return;
	}
	st = mx_chg49_chg_off(m);
	m->c49_chg_off = !st;
	m->c49_off_retry = st == 1;
	if (st == 2)
		m->c49_latched = true;
	dev_err(m->dev, "chg-49: no safe charger state could be verified (%s): %s; %s\n", why,
		st == 0 ? "charging ended now (CNFG_00 CHG cleared through G-CHG-RESTART)" :
		st == 1 ? "the CHG-off write failed (again at every poll; the watchdog ends charging within ~80 s)" :
		"CNFG_00 read back wrong after CHG off (the watchdog ends charging within ~80 s)",
		!m->c49_latched ? "a transfer error only: verified recovery in 10 s (at most 3 attempts in ~60 s, charging off meanwhile)" :
		m->c49_recovered >= C49_RECOV_BOOT && transport && st != 2 ?
		"recoveries used up for this boot: no kick and no CHG-on for the rest of the boot" :
		"no kick and no CHG-on for the rest of the boot");
}

/* fix round 2: the CHG-off again, every poll after a transfer error. Caller holds m->lock. */
static void mx_chg49_retry_off(struct mx_ro *m)
{
	int st = mx_chg49_chg_off(m);

	if (st == 1)
		return;
	m->c49_off_retry = false;
	m->c49_chg_off = !st;
	if (st == 2 && !m->c49_latched) {
		m->c49_latched = true;
		dev_err(m->dev, "chg-49: CNFG_00 read back wrong after CHG off: no kick and no CHG-on for the rest of the boot\n");
	} else if (!st) {
		dev_warn(m->dev, "chg-49: charging ended (CNFG_00 CHG cleared through G-CHG-RESTART, retried)\n");
	}
}

/*
 * A chg-49 write or read-back failed, or a register changed outside this
 * driver (fix round 1, Sol R1-S2): every armed field down to a safe value,
 * never up: the input limit and charging current to at most min(the
 * conservative values, the current 4.9 target for this cable and state), the
 * CV to at most 4.9's present float voltage (the swelling 4150 mV kept), the
 * topoff as it is; the bits outside the fields and every field of a closed
 * gate must still be the probe values (CNFG_02 OTG_ILIM excepted: the
 * boost's, fix round 2). Each write through mx_chg49_set() (CNFG_02 under
 * the shared lock), read back. From then on the gates only lower values
 * (c49_dead). If any of that cannot be verified, mx_chg49_unsafe(): a
 * transport-only failure (fix round 2) when @why and every failure here
 * were I2C transfer errors. @s (may be NULL) gets the verified values.
 * Caller holds m->lock.
 */
static void mx_chg49_fail(struct mx_ro *m, struct mx_snap *s, u8 reg, const char *why)
{
	struct mx_c49 cons, cv;
	const char *bad = NULL, *e;
	bool sem = !mx_c49_transport(why);
	int i;

	m->c49_fails++;
	if (m->c49_unsafe)
		return;
	if (!m->c49_dead)
		dev_err(m->dev, "chg-49: register %02x: %s: down to safe values (never above the probe values, 4.9's limits for this cable and state, the swelling CV kept); from now on only decreases\n",
			reg, why);
	m->c49_dead = true;
	m->c49_aicl_run = false;
	mx_c49_cons(m, &cons);
	mx_c49_cv(m, &cv);
	for (i = 0; i < ARRAY_SIZE(c49_regs); i++) {
		u8 r = c49_regs[i].reg, mask = c49_regs[i].mask, own = mx_c49_own(m, r);
		u8 probe = m->chg_cfg0[r - CHG_REG_CNFG_FIRST], v, rb, cap;
		bool armed = r == MX_C49_REG_CNFG_04 ? m->c49_cv_en : m->c49_cur_en;

		if (r == MX_C49_REG_CNFG_09 && s && !(s->dtls0 & DTLS00_AUTOIBUS))
			continue;		/* the USB-C firmware's (followed) */
		if (mx_read_u8(m, MX_ADDR_CHG, r, &v)) {
			bad = c49_e_rd2;
			continue;
		}
		if (((v ^ probe) & own & ~mask) || (!armed && ((v ^ probe) & own))) {
			bad = "a register holds bits this driver never wrote";
			sem = true;
			continue;
		}
		m->c49_try[i] = -1;	/* the field is known again */
		if (armed) {
			cap = r == MX_C49_REG_CNFG_03 ? v & mask :
			      r == MX_C49_REG_CNFG_04 ? min(probe & mask, cv.cv_code) :
			      min(mx_c49_code(&cons, r), mx_c49_code(&m->c49_tgt, r));
			if ((v & mask) > cap) {
				e = mx_chg49_set(m, r, mask, cap, &v, &rb);
				if (e) {
					bad = mx_c49_transport(e) ? c49_e_wr2 : e;
					sem = sem || !mx_c49_transport(e);
					continue;
				}
			}
		}
		*mx_c49_exp(m, r) = v;
		if (s)
			*mx_c49_smp(s, r) = v;
	}
	if (bad)
		mx_chg49_unsafe(m, bad, !sem);
}

/*
 * The kick check's register and 4.9 limit part, on @s (the sample, or in the
 * recovery the values it just verified): NULL when the charger settings let
 * 4.9 charge; *@limit tells a 4.9 limit (mx_kick_t49_limit()) from a register
 * check. fix round 3 (Sol R3-S9): shared by mx_kick_check() and the recovery's
 * CHG-on, so both apply every limit, also one whose write gate is closed.
 */
static const char *mx_kick_regs(const struct mx_ro *m, const struct mx_snap *s, bool *limit)
{
	const char *why;

	*limit = false;
	if (!(s->cnfg00 & CNFG00_WDTEN))
		return "CNFG_00 WDTEN clear (nothing to kick)";
	/*
	 * chg-49: CNFG_02/03/04/09 must be what this driver expects there
	 * (the probe value, or its own last write; CNFG_09 only while the
	 * charger owns the input limit; CNFG_02 the bits chg-49 owns, fix
	 * round 2)
	 */
	if (!mx_cnfg00_ok(m, s->cnfg00) ||
	    ((s->cnfg02 ^ m->c49_exp02) & mx_c49_own(m, MX_C49_REG_CNFG_02)) ||
	    s->cnfg04 != m->c49_exp04 ||
	    (mx_c49_live(m) && (s->cnfg03 != m->c49_exp03 ||
				((s->dtls0 & DTLS00_AUTOIBUS) && s->cnfg09 != m->c49_exp09))))
		return mx_c49_live(m) || m->c49_cv_en ?
		       "CNFG_00/02/03/04/09 changed since probe or since this driver's last write" :
		       "CNFG_00/02/04 changed since probe";
	if (conv_float_mv(s->cnfg04) > KICK_CV_MAX_MV)
		return "CV above 4350 mV";
	if (conv_chg_cc_ma(s->cnfg02) > (mx_c49_live(m) ? C49_MAX_CC : KICK_CC_MAX_MA))
		return mx_c49_live(m) ? "CC above 2850 mA" : "CC above 1500 mA";
	if (mx_c49_live(m) && s->cable != CABLE_WIRELESS && s->input_ma > C49_RP3_IN)
		return "input limit above 3000 mA";
	/* the current limits of 4.9's temperature states (set by mx_kick_t49()) */
	why = mx_kick_t49_limit(m, s);
	*limit = why != NULL;
	return why;
}

/*
 * fix round 2: the bounded recovery of a transport-only failure (G-CHG-RESTART
 * open), from the kick check of a poll whose sample is fresh and valid, after
 * the 4.9 policy and the battery and input checks passed (4.9 would charge),
 * on a wired or wireless input without the boost; never a kick in that poll.
 * Charging stays off (CNFG_00 CHG cleared) until the end of a good attempt.
 * One attempt (C49_RECOV_TRIES per episode, C49_RECOV_MS * n apart):
 *  1. the CHG-off must have been read back;
 *  2. every managed register read fresh: the bits chg-49 owns must be the
 *     probe value outside the armed fields and, in an armed field, this
 *     driver's expected value or its last write that was not read back;
 *     anything else latches;
 *  3. the input limit and charging current down to at most min(the
 *     conservative values, the last 4.9 target), the CV to at most 4.9's
 *     present float voltage (the topoff as it is), each read back;
 *  4. all of them read again and compared;
 *  5. (fix round 3) the kick check's registers and 4.9 limits on those
 *     values (mx_kick_regs()): if one fails, CHG stays off, no attempt used;
 *  6. one CHG-on under the shared CHG_CNFG lock, with INT_OK and DETAILS_00
 *     read again right before it (no valid input: CHG stays off, no attempt
 *     used), read back.
 * Then only decreases for the rest of the boot (c49_dead). A transfer error
 * ends the attempt (the CHG-off is made sure again first); with the attempts
 * used up the state latches. Returns why there is no kick in this poll.
 * Caller holds m->lock.
 */
static const char *mx_chg49_recover(struct mx_ro *m, const struct mx_snap *s, u64 now)
{
	struct mx_c49 cons, cv;
	struct mx_snap k;
	const char *e = NULL, *why;
	bool sem = false, lim;
	int i, st;

	if (s->cable == CABLE_NONE || (s->cnfg00 & CNFG00_OTG_BOOST))
		return "chg-49 recovery: waits for an input (charging off)";
	if (now < m->c49_recov_at)
		return "chg-49 recovery: next attempt pending (charging off)";
	m->c49_recov_n++;
	m->c49_recov_at = now + (u64)C49_RECOV_MS * (m->c49_recov_n + 1);
	if (!m->c49_chg_off) {
		e = "the CHG-off write failed";
		goto fail;
	}
	mx_c49_cons(m, &cons);
	mx_c49_cv(m, &cv);
	if (!(s->dtls0 & DTLS00_AUTOIBUS))
		m->c49_exp09 = s->cnfg09;	/* the USB-C firmware's: followed */
	for (i = 0; i < ARRAY_SIZE(c49_regs); i++) {
		u8 r = c49_regs[i].reg, mask = c49_regs[i].mask, own = mx_c49_own(m, r);
		u8 probe = m->chg_cfg0[r - CHG_REG_CNFG_FIRST], *exp = mx_c49_exp(m, r), v;
		bool armed = r == MX_C49_REG_CNFG_04 ? m->c49_cv_en : m->c49_cur_en;
		int try = m->c49_try[i];

		if (r == MX_C49_REG_CNFG_09 && !(s->dtls0 & DTLS00_AUTOIBUS))
			continue;
		if (mx_read_u8(m, MX_ADDR_CHG, r, &v)) {
			e = c49_e_rd2;
			goto fail;
		}
		if (((v ^ probe) & own & ~mask) || (!armed && ((v ^ probe) & own)) ||
		    (armed && (v & mask) != (*exp & mask) &&
		     (try < 0 || (v & mask) != (try & mask)))) {
			e = "a register holds bits this driver never wrote";
			sem = true;
			goto fail;
		}
		*exp = v;
		m->c49_try[i] = -1;
	}
	for (i = 0; i < ARRAY_SIZE(c49_regs); i++) {
		u8 r = c49_regs[i].reg, mask = c49_regs[i].mask, *exp = mx_c49_exp(m, r), cap, rb;
		bool armed = r == MX_C49_REG_CNFG_04 ? m->c49_cv_en : m->c49_cur_en;

		if (!armed || r == MX_C49_REG_CNFG_03 ||
		    (r == MX_C49_REG_CNFG_09 && !(s->dtls0 & DTLS00_AUTOIBUS)))
			continue;
		cap = r == MX_C49_REG_CNFG_04 ?
		      min(m->chg_cfg0[r - CHG_REG_CNFG_FIRST] & mask, cv.cv_code) :
		      min(mx_c49_code(&cons, r), mx_c49_code(&m->c49_tgt, r));
		if ((*exp & mask) <= cap)
			continue;
		e = mx_chg49_set(m, r, mask, cap, exp, &rb);
		if (e) {
			sem = !mx_c49_transport(e);
			goto fail;
		}
	}
	for (i = 0; i < ARRAY_SIZE(c49_regs); i++) {
		u8 r = c49_regs[i].reg, v;

		if (r == MX_C49_REG_CNFG_09 && !(s->dtls0 & DTLS00_AUTOIBUS))
			continue;
		if (mx_read_u8(m, MX_ADDR_CHG, r, &v)) {
			e = c49_e_rd2;
			goto fail;
		}
		if ((v ^ *mx_c49_exp(m, r)) & mx_c49_own(m, r)) {
			e = "a register changed during the recovery";
			sem = true;
			goto fail;
		}
	}
	/*
	 * fix round 3 (Sol R3-S9): CHG only where the next kick check lets 4.9
	 * charge: every register check and 4.9 limit of the kick check on the
	 * values just verified and CNFG_00 as the CHG-on leaves it, including a
	 * limit whose write gate is closed (the swelling top-up's 4150 mV with
	 * G-CHG-CV closed, a swelling or mix limit with G-CHG-CURRENT closed);
	 * else CHG stays off and the attempt is not used
	 */
	k = *s;
	k.cnfg02 = m->c49_exp02;
	k.cnfg03 = m->c49_exp03;
	k.cnfg04 = m->c49_exp04;
	k.cnfg09 = m->c49_exp09;
	k.cnfg00 = m->chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST];
	if (k.cable != CABLE_NONE && k.cable != CABLE_WIRELESS)
		k.input_ma = conv_chgin_ilim(k.cnfg09);
	why = mx_kick_regs(m, &k, &lim);
	if (why) {
		m->c49_recov_n--;
		m->c49_recov_at = now;
		m->kick_policy_stop = lim;
		return why;
	}
	st = mx_chg49_chg_on(m);
	if (st == 3 || st == 4) {
		m->c49_recov_n--;	/* the boost came on / the input went: not an attempt */
		m->c49_recov_at = now;
		return "chg-49 recovery: waits for an input (charging off)";
	}
	if (st) {
		e = st == 1 ? c49_e_wr2 : "CNFG_00 not the probe value with CHG cleared, or read back wrong after CHG on";
		sem = st == 2;
		/* CHG may be set: off again (field only), tried at every poll until read back */
		st = mx_chg49_chg_off(m);
		m->c49_chg_off = !st;
		m->c49_off_retry = st == 1;
		sem = sem || st == 2;
		goto fail;
	}
	m->c49_unsafe = false;
	m->c49_chg_off = false;
	m->c49_off_retry = false;
	m->c49_dead = true;
	m->c49_force = true;
	m->c49_recovered++;
	dev_warn(m->dev, "chg-49: recovered after a transfer error (attempt %u of %d, recovery %u of %d this boot): every managed register verified, input %d mA cc %d mA cv %d mV at most, CHG set again; only decreases from now on, the kick from the next poll\n",
		 m->c49_recov_n, C49_RECOV_TRIES, m->c49_recovered, C49_RECOV_BOOT,
		 conv_chgin_ilim(m->c49_exp09), conv_chg_cc_ma(m->c49_exp02),
		 conv_float_mv(m->c49_exp04));
	m->c49_recov_n = 0;
	return "chg-49 recovered: kick from the next poll";
fail:
	if (sem || m->c49_recov_n >= C49_RECOV_TRIES) {
		m->c49_latched = true;
		dev_err(m->dev, "chg-49: recovery attempt %u of %d failed (%s)%s: no kick and no CHG-on for the rest of the boot\n",
			m->c49_recov_n, C49_RECOV_TRIES, e, sem ? "" : ", attempts used up");
		return "chg-49 fallback failed: charger settings not known good (no kick for the boot)";
	}
	dev_warn(m->dev, "chg-49: recovery attempt %u of %d failed (%s): the next in %d s, charging off meanwhile\n",
		 m->c49_recov_n, C49_RECOV_TRIES, e, C49_RECOV_MS * (m->c49_recov_n + 1) / 1000);
	return "chg-49 recovery: attempt failed (charging off)";
}

/*
 * Write the fields that differ from @t: CV first (4.9 writes the swelling
 * float voltage before it turns charging on), then the input limit, the
 * charging current and the topoff (sec_bat_set_charging_current() order). A
 * raise only with @raise; a decrease always. The input limit only while the
 * charger owns it (DETAILS_00 AUTOIBUS set: 4.9 otherwise first switches the
 * USB-C firmware's auto-IBUS off with an MCU opcode, which this driver does
 * not send). The sample gets each verified read-back (fix round 1, Sol
 * R1-S1). Returns NULL, "deferred" or the failure. Caller holds m->lock.
 */
static const char *mx_chg49_apply(struct mx_ro *m, struct mx_snap *s,
				  const struct mx_c49 *t, bool raise)
{
	const char *deferred = NULL, *why;
	int i;

	for (i = 0; i < ARRAY_SIZE(c49_regs); i++) {
		u8 r = c49_regs[i].reg, mask = c49_regs[i].mask, cur, want, rb;

		if (r == MX_C49_REG_CNFG_04 ? !m->c49_cv_en : !m->c49_cur_en)
			continue;
		if (r == MX_C49_REG_CNFG_09 && !(s->dtls0 & DTLS00_AUTOIBUS))
			continue;
		want = mx_c49_code(t, r);
		cur = *mx_c49_smp(s, r) & mask;
		if (want == cur)
			continue;
		if (want > cur && !raise) {
			deferred = c49_deferred;
			continue;
		}
		why = mx_chg49_set(m, r, mask, want, mx_c49_exp(m, r), &rb);
		if (why) {
			mx_chg49_fail(m, s, r, why);
			return why;
		}
		*mx_c49_smp(s, r) = rb;
	}
	return deferred;
}

/*
 * fix round 1 (Sol R1-S1): every register chg-49 manages, armed or not, must
 * hold what this driver expects (the probe value or its own verified write)
 * before anything is applied (fix round 2: the bits it owns; CNFG_02
 * OTG_ILIM is the boost's). Returns the register that does not, else 0.
 */
static u8 mx_chg49_verify(const struct mx_ro *m, const struct mx_snap *s)
{
	if (s->cnfg04 != m->c49_exp04)
		return MX_C49_REG_CNFG_04;
	if ((s->dtls0 & DTLS00_AUTOIBUS) && s->cnfg09 != m->c49_exp09)
		return MX_C49_REG_CNFG_09;
	if ((s->cnfg02 ^ m->c49_exp02) & mx_c49_own(m, MX_C49_REG_CNFG_02))
		return MX_C49_REG_CNFG_02;
	if (s->cnfg03 != m->c49_exp03)
		return MX_C49_REG_CNFG_03;
	return 0;
}

/*
 * fix round 1 (Sol R1-S4): the source's Rp while we sink, for the cable types
 * 4.9 applies it to (sec_bat_set_rp_current(): USB and TA); -1 otherwise.
 */
static int mx_chg49_rp(const struct mx_snap *s, int type)
{
	if ((type != C49_USB && type != C49_TA) || CC0_CCSTAT(s->cc0) != 1)
		return -1;
	return CC0_CCISTAT(s->cc0);
}

/*
 * fix round 1 (Sol R1-S5): the source sags: CHGIN_DTLS 01 (input
 * undervoltage) with VBUS still detected and no wireless input or
 * overvoltage: not a detach. 4.9's AICL worker keeps stepping down there.
 */
static bool mx_c49_sagging(const struct mx_snap *s)
{
	return DTLS00_CHGIN(s->dtls0) == IN_DTLS_UV && DTLS00_WCIN(s->dtls0) != IN_DTLS_OV &&
	       !(s->int_ok & INT_OK_WCIN) && s->bc >= 0 && (s->bc & BC_VBUSDET);
}

/*
 * chg-49, in every poll whose sample passed the kick's sensor checks, right
 * after the 4.9 policy step. Order (fix round 1):
 *  1. CNFG_00 must be this driver's apart from the boost's OTG|BOOST bits,
 *     else hands off; while the boost is on, decreases only (fix round 2);
 *  2. the cable type and the target: 4.9's values, the conservative values
 *     for the types it does not program and while the USB-C status is
 *     unreadable (no type change, no reset then: S3); while the source sags
 *     the cable as a wired input from the USB-C status (S5); an Rp change resets
 *     AICL and max_charge_power and
 *     recomputes at once (S4);
 *  3. every managed register must hold what this driver expects (S1), else
 *     the fallback;
 *  4. writes: a raise only when @allow (4.9 charges and the kick's battery
 *     and input checks pass) and the type is known; a decrease always; a
 *     confirmed unplug to the conservative values; after a fallback only
 *     decreases, never above the conservative values;
 *  5. AICL steps (also while the source sags).
 * The sample gets only verified read-backs. Caller holds m->lock.
 */
static void mx_chg49_step(struct mx_ro *m, struct mx_snap *s, int tc, bool allow)
{
	struct mx_c49 t = { 0 }, cons;
	struct mx_snap ws;
	unsigned long w0;
	const char *why;
	bool unknown, sag, uv, raise, otg;
	int type, rp;
	u8 reg;

	/*
	 * consecutive samples with VBYP above 7.5 V: on every sample the step
	 * sees (fix round 3: also while hands-off, unsafe or the CNFG_00
	 * reference is pending, so a 9 V input is known once writes resume)
	 */
	m->c49_hv_cnt = s->cable != CABLE_NONE && s->cable != CABLE_WIRELESS &&
			s->vbyp_mv > C49_HV_VBYP_MV ? min(m->c49_hv_cnt + 1, 2) : 0;
	if ((!m->c49_cur_en && !m->c49_cv_en) || m->c49_unsafe)
		return;
	/*
	 * fix round 2 (Sol R2-S7), CNFG_00 field by field: OTG|BOOST are the
	 * USB-C boost's (int15 G-OTG); the rest must be this driver's, else
	 * hands off. While the boost is on: decreases only (the swelling CV and
	 * the lower limits of the cable still apply: WCIN can charge then)
	 */
	otg = s->cnfg00 & CNFG00_OTG_BOOST;
	if (!mx_cnfg00_ok(m, s->cnfg00 & ~CNFG00_OTG_BOOST)) {
		m->c49_why = "CNFG_00 is not the probe value (changed outside the boost's bits): no chg-49 write";
		return;
	}
	if (!(s->dtls0 & DTLS00_AUTOIBUS)) {
		/* the USB-C firmware sets CHGIN_ILIM: follow it, never write it */
		m->c49_exp09 = s->cnfg09;
		if (m->c49_cur_en && !m->c49_autoibus_logged) {
			m->c49_autoibus_logged = true;
			dev_warn(m->dev, "chg-49: DETAILS_00 AUTOIBUS clear: the USB-C firmware owns the input limit (CNFG_09 %02x); not written (4.9 sends the AUTOIBUS-off opcode)\n",
				 s->cnfg09);
		}
	}
	ws = *s;
	type = mx_chg49_type(s, m->c49_hv_cnt >= 2);
	sag = false;
	if (type == C49_NONE && mx_c49_sagging(s)) {
		/*
		 * S5: CHGIN dropped out but VBUS is still there: the source sags,
		 * no detach. The cable as a wired input (the USB-C status is
		 * readable): a new cable that sags at once gets its own limits
		 */
		ws.cable = CABLE_TA;
		type = mx_chg49_type(&ws, false);
		sag = type == C49_USB || type == C49_CDP || type == C49_TA || type == C49_TIMEOUT;
		if (!sag) {
			ws = *s;
			type = C49_UNKNOWN;	/* VBUS there, no CHGIN, not a cable programmed here */
		}
	} else if (type == C49_NONE && (s->bc < 0 || (s->bc & BC_VBUSDET))) {
		/*
		 * S3/S5: an unplug only when VBUS is confirmed gone; VBUS present or
		 * unreadable without CHGIN: conservative, decreases only
		 */
		type = C49_UNKNOWN;
	}
	unknown = type == C49_UNKNOWN;
	uv = sag || (s->cable != CABLE_NONE && s->cable != CABLE_WIRELESS &&
		     DTLS00_CHGIN(s->dtls0) == IN_DTLS_UV);
	if (!unknown) {
		rp = mx_chg49_rp(&ws, type);
		if (type != m->c49_last_type) {
			/* a new connection or type: 4.9 resets aicl_current, max_charge_power, chg_limit */
			m->c49_aicl_ma = 0;
			m->c49_aicl_run = false;
			m->c49_max_mw = 0;
			m->c49_chg_limit = false;
			m->c49_last_type = type;
			m->c49_last_rp = rp;
			m->c49_force = true;	/* 4.9 sec_bat_cable_work(): set_charging_current */
		} else if (rp != m->c49_last_rp) {
			/* S4: 4.9 sec_bat_set_rp_current(): aicl and power reset, currents set now */
			m->c49_aicl_ma = 0;
			m->c49_aicl_run = false;
			m->c49_max_mw = 0;
			m->c49_last_rp = rp;
			m->c49_force = true;
		}
	}
	if (unknown) {
		/* S3: no raise, the conservative values; the type and its state kept */
		mx_c49_cons(m, &t);
		mx_c49_cv(m, &t);
		t.type = C49_UNKNOWN;
		m->c49_force = true;	/* recompute once the status is readable again */
	} else if (m->t49_cont || m->c49_force || m->siop != m->c49_tgt_siop ||
		   m->c49_aicl_ma != m->c49_tgt_aicl) {
		/*
		 * 4.9 runs sec_bat_set_charging_current() at continue_monitor (the
		 * full polls, 30 s, and the polls that end early), at a cable or Rp
		 * change, a siop_level write and the AICL notify; in between its
		 * values stand
		 */
		t.type = type;
		mx_chg49_target(m, &ws, tc, &t);
		m->c49_tgt = t;
		m->c49_tgt_siop = m->siop;
		m->c49_tgt_aicl = m->c49_aicl_ma;
		m->c49_force = false;
	} else {
		t = m->c49_tgt;
		mx_c49_cv(m, &t);
		m->c49_tgt = t;
	}
	/* S1: nothing applied before every managed register is verified */
	reg = mx_chg49_verify(m, s);
	if (reg) {
		mx_chg49_fail(m, s, reg, "register changed outside this driver");
		m->c49_why = "register changed outside this driver";
		return;
	}
	if (type != C49_NONE && type != C49_UNKNOWN && s->in_fault && !uv) {
		m->c49_why = s->in_fault;	/* input overvoltage or no valid input: no write */
		return;
	}
	raise = !unknown && !sag && !uv && (allow || type == C49_NONE);
	if (otg)
		raise = false;	/* the boost is on: decreases only */
	if (m->c49_dead) {
		/* after a fallback: only decreases, never above the conservative values */
		mx_c49_cons(m, &cons);
		t.cc_code = min(t.cc_code, cons.cc_code);
		t.in_code = min(t.in_code, cons.in_code);
		raise = false;
	}
	w0 = m->c49_writes;
	m->c49_appl = t;
	why = mx_chg49_apply(m, s, &t, raise);
	m->c49_why = why;
	/*
	 * every change, for the trials on a wall charger (no serial: the
	 * console tail in pmsg is the record); at most C49_LOG_MAX per boot
	 */
	if (m->c49_writes != w0 && m->c49_logs < C49_LOG_MAX) {
		m->c49_logs++;
		dev_info(m->dev, "chg-49: cable %s%s: now CNFG_09 %02x (%d mA) CNFG_02 %02x (%d mA) CNFG_03 %02x (%d mA) CNFG_04 %02x (%d mV)%s%s%s\n",
			 c49_type_name[clamp(t.type, 0, C49_NUM - 1)], t.rp ? " (Rp)" : "",
			 m->c49_exp09, conv_chgin_ilim(m->c49_exp09), m->c49_exp02,
			 conv_chg_cc_ma(m->c49_exp02), m->c49_exp03, conv_topoff_ma(m->c49_exp03),
			 m->c49_exp04, conv_float_mv(m->c49_exp04),
			 unknown ? " (USB-C status unreadable: conservative values)" :
			 sag || uv ? " (input sagging: decreases only)" :
			 otg ? " (the USB-C boost is on: decreases only)" :
			 m->c49_dead ? " (after a fallback: decreases only)" :
			 type == C49_NONE ? " (unplugged: conservative values)" :
			 allow ? "" : " (4.9 charging off: decreases only)",
			 why ? "; " : "", why ?: "");
	}
	if (s->cable != CABLE_NONE && s->cable != CABLE_WIRELESS)
		s->input_ma = conv_chgin_ilim(s->cnfg09);
	/*
	 * 4.9's AICL (max77705_aicl_isr_work(), enabled for wired inputs that
	 * are not HV): INT_OK.AICL_OK clear -> the input limit down 100 mA
	 * every 100 ms to 300 mA at least, while it stays clear; also while the
	 * input sags (S5: 4.9's worker does not need a valid input)
	 */
	if ((!why || why == c49_deferred) && !t.cons && mx_c49_live(m) && t.type != C49_HV &&
	    (s->dtls0 & DTLS00_AUTOIBUS) && (allow || sag || uv) &&
	    (!(s->int_ok & INT_OK_AICL) || sag || uv) &&
	    !m->c49_aicl_run && !otg && conv_chgin_ilim(s->cnfg09) > C49_AICL_MIN) {
		m->c49_aicl_run = true;
		queue_delayed_work(system_power_efficient_wq, &m->aicl,
				   msecs_to_jiffies(C49_AICL_MS));
	}
}

/* NULL = kick allowed; else the reason. Caller holds m->lock. */
static const char *mx_kick_check(struct mx_ro *m, struct mx_snap *s,
				 u64 now)
{
	const char *why;
	bool lim;
	int tb, tc;

	m->kick_policy_stop = false;
	/* chg-49: a CHG-off that failed on a transfer error, again (fix round 2) */
	if (m->c49_unsafe && m->c49_off_retry)
		mx_chg49_retry_off(m);
	if (m->c49_unsafe && m->c49_latched)
		return "chg-49 fallback failed: charger settings not known good (no kick for the boot)";
	if (!s || !s->valid)
		return "FG/charger read failed";
	if (!mx_sample_fresh(s, now))
		return "sample not fresh";
	/* fix round 3 (Sol R3-S10): a CNFG_00 reference pending after a boost-on probe */
	mx_c00_ref_check(m, s);
	if (!m->therm[THERM_BATT].ch || !m->therm[THERM_CHG].ch)
		return "battery/charger NTC not wired";
	if (mx_kick_therm_bad(s, THERM_BATT))
		return "battery NTC not usable";
	if (mx_kick_therm_bad(s, THERM_CHG))
		return "charger NTC not usable";
	/* r3 (Sol R3-S1): 4.9's high limit is on the USB connector NTC */
	if (!m->therm[THERM_USB].ch)
		return "USB NTC not wired";
	if (mx_kick_therm_bad(s, THERM_USB))
		return "USB NTC not usable";

	/*
	 * r4 (Sol R4-S5): no display state yet (no notifier event: the display
	 * power control probed after us or is absent) -> ask it; -ENODEV keeps
	 * "unknown" (the timer stands still). Under m->lock: a later event
	 * (its state is set before the notification) wins.
	 */
	if (m->t49_disp < 0) {
		int on = exynos9810_display_is_on();

		if (on >= 0)
			m->t49_disp = on;
	}
	tb = s->therm_dc[THERM_BATT];
	tc = s->therm_dc[THERM_CHG];
	/* the battery check is part of 4.9's sequence (r4): after it */
	why = mx_kick_t49(m, s, tb, tc, s->therm_dc[THERM_USB]);
	if (why) {
		m->kick_policy_stop = true;
		/* chg-49: 4.9 has charging off: decreases only */
		mx_chg49_step(m, s, tc, false);
		return why;
	}
	why = mx_kick_batt_input(s);
	/* chg-49: a raise only when the battery and input checks pass too */
	mx_chg49_step(m, s, tc, !why);
	if (why)
		return why;
	/* fix round 2: 4.9 would charge: the bounded recovery, no kick in this poll */
	if (m->c49_unsafe)
		return mx_chg49_recover(m, s, now);

	why = mx_kick_regs(m, s, &lim);
	m->kick_policy_stop = lim;
	return why;
}

/*
 * CNFG_06 RMW: bits 7:2 must equal the probe value before and after, with
 * CHGPROT unlocked, and the sample must still be fresh right before the write.
 */
static const char *mx_kick_send(struct mx_ro *m, const struct mx_snap *s)
{
	u8 want = m->chg_cfg0[CHG_REG_CNFG_06 - CHG_REG_CNFG_FIRST] & ~MX_KICK_MASK;
	u8 old, rb;
	int ret;

	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_06, &old))
		return "CNFG_06 read failed";
	if ((old & ~MX_KICK_MASK) != want) {
		m->kick_dead = true;
		return "CNFG_06 bits 7:2 changed since probe";
	}
	if ((old & KICK_CHGPROT_MASK) != KICK_CHGPROT_MASK) {
		m->kick_dead = true;
		return "CNFG_06 CHGPROT locked (bits 3:2 != 11), not unlocking";
	}
	if (!mx_sample_fresh(s, ktime_to_ms(ktime_get_boottime())))
		return "sample not fresh at kick time";
	ret = mx_chg_wdt_kick_write(m->adap, old);
	m->writes++;
	if (ret < 0)
		return "kick write failed";
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_06, &rb))
		return "CNFG_06 read-back failed";
	if ((rb & ~MX_KICK_MASK) != want) {
		m->kick_dead = true;
		return "CNFG_06 bits 7:2 changed by the kick";
	}
	return NULL;
}

/*
 * Owner gate G-CHG-RESTART: set CNFG_00 CHG again after a restart cleared
 * it. Only from exactly "probe value with CHG cleared" (this driver's own
 * write); returns NULL when CNFG_00 is the probe value afterwards. Any
 * failure leaves restart_off set. r5 (Sol R4-S1): called only where 4.9 would
 * charge: within a restart right after an allowed kick, and through
 * mx_chg_on_owed(). Caller holds m->lock.
 *
 * int15 s6 (as chg-49's recovery, chg-49 Sol R4): the input is re-read
 * right before the CHG-on write, under the shared CHG_CNFG lock every caller
 * holds, with the sample's own rule (CHGIN_OK and CHGIN_DTLS valid, or
 * WCIN_OK and WCIN_DTLS valid): a cable pulled between the sample and this
 * write must not get CHG set with no input. It covers every caller: the
 * immediate restart (timer, watchdog, 4.9 recharge; mx_chg_restart()) and
 * the owed CHG-on (retry and attach; mx_chg_on_owed()). No valid input (or
 * the re-read failed): CHG stays off and the CHG-on stays owed (restart_off),
 * for the next poll that allows charging. That includes the unbind/shutdown
 * CHG-on (mx_chg_restart_unbind(): only after an authorized last poll,
 * chg-49 fix round 6, as 4.9).
 */
static const char *mx_chg_restart_on(struct mx_ro *m)
{
	u8 want = m->chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST];
	u8 v, iok, d0;

	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v))
		return "CNFG_00 read failed before CHG on";
	if (v != want) {
		if (v != (want & ~MX_RESTART_CHG)) {
			/* not our state: never write over it */
			m->restart_off = false;
			return "CNFG_00 neither the probe value nor it with CHG off: not touched";
		}
		if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_INT_OK, &iok) ||
		    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_00, &d0))
			return "input re-read failed right before CHG on: CHG stays off, still owed";
		if (!((iok & INT_OK_CHGIN) && DTLS00_CHGIN(d0) == IN_DTLS_VALID) &&
		    !((iok & INT_OK_WCIN) && DTLS00_WCIN(d0) == IN_DTLS_VALID))
			return "no valid input right before CHG on (unplugged?): CHG stays off, still owed";
		m->writes++;
		if (mx_chg_restart_write(m->adap, v, true) < 0)
			return "CHG on write failed";
		if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v))
			return "CNFG_00 read-back failed after CHG on";
		if (v != want)
			return "CNFG_00 read-back after CHG on is not the probe value";
	}
	m->restart_off = false;
	return NULL;
}

/*
 * int14 r5 (Sol R4-S1): set CNFG_00 CHG again when this driver owes it: a
 * restart whose CHG-on failed (restart_off), or CHG left cleared over an
 * unplug (chg_reinit). Only from mx_chg_restart_gate() right after
 * mx_kick_check() passed on a fresh valid sample, i.e. 4.9 would charge
 * (temperature, swelling, USB connector, CISD, safety timer, battery present,
 * input, limits), and from mx_chg_restart_unbind() under the same rule. Never
 * during a 4.9 stop: the CHG-on stays owed until the stop ends. NULL when CHG
 * is set (or nothing was owed); a failure stays owed (restart_off). Caller
 * holds m->lock.
 */
static const char *mx_chg_on_owed(struct mx_ro *m, const char *when)
{
	const char *why;

	if (!m->restart_off && !m->chg_reinit)
		return NULL;
	m->chg_reinit = false;
	m->restart_off = true;		/* mx_chg_restart_on() clears it when done */
	exynos9810_max77705_chg_cnfg00_lock();	/* int15: shared with the USB-C boost RMW */
	why = mx_chg_restart_on(m);
	exynos9810_max77705_chg_cnfg00_unlock();
	if (why) {
		m->restart_fails++;
		dev_err(m->dev, "G-CHG-RESTART: setting CHG again (%s) failed: %s%s\n", when, why,
			m->restart_off ? " (again at the next poll that allows charging)" : "");
		return "G-CHG-RESTART: CHG not set again";
	}
	m->restarts++;
	dev_info(m->dev, "G-CHG-RESTART: CHG set again (%s), restarts=%lu\n", when, m->restarts);
	return NULL;
}

/*
 * int14 r5 (Sol R4-S1/S2), right after every kick check: @why NULL = the
 * check passed (4.9 would charge, the kick is allowed); @s NULL = the sample
 * failed. Keeps the last confirmed input across failed samples. A confirmed
 * unplug ends a pending restart: 4.9 re-initialises charging at the next
 * attach (sec_bat_cable_work() -> sec_bat_set_charge(CHARGING)), so the owed
 * CHG-on moves there (chg_reinit) and nothing holds the system awake on
 * battery. The owed CHG-on runs only when the check passed. Returns the
 * reason not to kick, else NULL.
 */
static const char *mx_chg_restart_gate(struct mx_ro *m, const struct mx_snap *s,
				       const char *why)
{
	if (s && s->valid) {
		bool plugged = s->cable != CABLE_NONE;

		if (!plugged && m->restart_off) {
			m->restart_off = false;
			m->chg_reinit = true;
			dev_info(m->dev, "G-CHG-RESTART: unplugged while CHG was owed: the pending restart ends; CHG is set again at the next attach once 4.9 would charge\n");
		}
		m->in_state = plugged ? MX_IN_PLUGGED : MX_IN_UNPLUGGED;
	}
	m->chg_on_ok = !why;
	if (!why)
		why = mx_chg_on_owed(m, m->chg_reinit ? "attach" : "retry");
	return why;
}

/*
 * int14 r5; chg-49 fix round 6 (Sol R6-S1): unbind and shutdown (no further
 * poll). The owed CHG-on runs only when the last poll's kick check passed
 * (mx_chg_on_owed()), never with a permanent kick fault or after a chg-49
 * safety stop. Otherwise CHG stays cleared, as 4.9 leaves it: 4.9 clears CHG
 * at remove and at shutdown. No exception for an input that reads absent:
 * DETAILS_00 00 is below UVLO, not disconnected (a depleted wireless receiver
 * or a wired source can recover right after any read, and power can come
 * after the unbind while the battery is still hot), and nothing supervises
 * charging from here on. 4.9's whole shutdown value (CNFG_00 0x04: CHG off
 * whatever the state, the mode bits) is G-CHG-MODE parity, closed: not
 * written here. Caller holds m->lock.
 */
static void mx_chg_restart_unbind(struct mx_ro *m)
{
	if (!m->restart_off && !m->chg_reinit)
		return;
	/* chg-49 (fix round 1): no CHG-on after a chg-49 safety stop */
	if (m->c49_unsafe) {
		dev_warn(m->dev, "G-CHG-RESTART: CHG left cleared at unbind/shutdown: chg-49 found no safe charger state\n");
		return;
	}
	if (m->kick_dead) {
		dev_warn(m->dev, "G-CHG-RESTART: CHG left cleared at unbind/shutdown: permanent kick fault (%s)\n",
			 m->kick_why ?: "-");
		return;
	}
	if (!m->chg_on_ok) {
		dev_warn(m->dev, "G-CHG-RESTART: CHG left cleared at unbind/shutdown: charging was off at the last poll (%s), as 4.9 leaves it\n",
			 m->kick_why ?: "no poll");
		return;
	}
	mx_chg_on_owed(m, "unbind");
}

/*
 * Owner gate G-CHG-RESTART, right after a kick (4.9 order): 4.9's
 * max77705_get_charging_health() kicks, reads CHG_DTLS and, when it is the
 * fast-charge timer (0x08) or the watchdog (0x0B) while charging should go
 * on (here: the supervisor just allowed the kick), clears CNFG_00 CHG and
 * sets it again (its float-voltage write in between rewrites the unchanged
 * CV: CNFG_04 is checked equal to its probe value before every kick). Every
 * write is preceded by a read that must be the expected value and followed
 * by a read-back. 4.9 retries at every health poll; so does this.
 */
static void mx_chg_restart(struct mx_ro *m)
{
	u8 want = m->chg_cfg0[CHG_REG_CNFG_00 - CHG_REG_CNFG_FIRST];
	u8 d1, dtls, v = 0;
	const char *why = NULL, *off_why = NULL;

	if (!m->restart_en)
		return;
	/* 4.9 reads CHG_DTLS after its kick */
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_01, &d1)) {
		m->restart_fails++;
		dev_err(m->dev, "G-CHG-RESTART: CHG_DTLS read after the kick failed\n");
		return;
	}
	dtls = DTLS01_CHG(d1);
	/*
	 * r3: also 4.9's recharge after the full (CNFG_00 CHG set again), which
	 * mx_kick_t49() flags with the gate open
	 */
	if (dtls != 0x0b && dtls != 0x08 && !m->t49_rechg_edge)
		return;
	m->t49_rechg_edge = false;
	exynos9810_max77705_chg_cnfg00_lock();	/* int15: read .. CHG on read-back */
	if (!(want & MX_RESTART_CHG)) {
		why = "CNFG_00 at probe has CHG off: nothing to restart";
	} else if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v)) {
		why = "CNFG_00 read failed";
	} else if (v != want) {
		why = "CNFG_00 is not its probe value: not touched";
	} else {
		m->writes++;
		m->restart_off = true;	/* from here on CHG must end up set */
		if (mx_chg_restart_write(m->adap, v, false) < 0)
			why = "CHG off write failed";
		else if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &v))
			why = "CNFG_00 read-back failed after CHG off";
		else if (v != (want & ~MX_RESTART_CHG))
			why = "CNFG_00 read-back after CHG off is not the probe value with CHG off";
		/* CHG on again in every case once the off write was tried */
		off_why = why;
		why = mx_chg_restart_on(m);
	}
	exynos9810_max77705_chg_cnfg00_unlock();
	if (off_why || why) {
		m->restart_fails++;
		dev_err(m->dev, "G-CHG-RESTART: charger restart (CHG_DTLS %x) failed: %s%s%s (CNFG_00 read %02x, probe %02x)%s\n",
			dtls, off_why ?: "", off_why && why ? "; " : "", why ?: "",
			v, want, m->restart_off ? ", CHG set again at the next poll that allows charging" :
			", CNFG_00 back at its probe value");
	} else {
		m->restarts++;
		dev_info(m->dev, "G-CHG-RESTART: charger restarted after CHG_DTLS %x (4.9 set_charger_state off/on), restarts=%lu\n",
			 dtls, m->restarts);
	}
}

/*
 * r3 (Sol R3-S3): 4.9 kicks from its monitor, every 10 s awake and, while
 * charging, every 30 s asleep (its alarm wakes the system). This monitor
 * does not run in suspend, so the system stays awake while the kick goes on
 * and, with G-CHG-RESTART open, while a 4.9 temperature stop waits for its
 * recovery (4.9 re-checks it every 30 s asleep). Caller holds m->lock.
 */
static void mx_kick_ws(struct mx_ro *m, const struct mx_snap *s)
{
	bool input = s && s->valid && s->cable != CABLE_NONE && !s->in_fault;
	/*
	 * r4 (Sol R4-S6): only a stop 4.9 recovers from by itself while the
	 * input stays: a temperature or limit stop of the 4.9 policy. Not a
	 * permanent kick fault (kick_dead), not a sensor/read/register fault,
	 * not the safety timer or the CISD overvoltage (until unplug), not the
	 * full (4.9 polls hourly there, without a kick).
	 */
	bool recoverable = m->restart_en && !m->kick_dead && m->kick_policy_stop &&
			   m->t49_online && m->t49_health != T49_SAFETY &&
			   m->t49_health != T49_VBAT_OVP && m->t49_health != T49_MISSING &&
			   !(m->t49_mode_none && m->t49_block && !m->t49_swell);
	/*
	 * int14 r4/r5 (Sol R4-S2): a restart's CHG-on failed and is owed. Stay
	 * awake so the next poll that allows charging sets CHG again: while the
	 * last confirmed input is plugged (a failed sample keeps it, a confirmed
	 * unplug ends the pending restart), not with a permanent kick fault, not
	 * in the safety-timer or CISD stop (charging off until unplug), not with
	 * an input over/undervoltage (the input itself is not usable, as R4-S6),
	 * not at 4.9's full (released there, as R4-S6).
	 */
	bool restart_hold = m->restart_off && !m->kick_dead && m->in_state == MX_IN_PLUGGED &&
			    m->t49_health != T49_SAFETY && m->t49_health != T49_VBAT_OVP &&
			    m->t49_health != T49_OV && m->t49_health != T49_UV &&
			    !(m->t49_status == T49_ST_FULL && m->t49_mode_none);
	bool hold = !m->stopping && ((input && (m->kicking || recoverable)) || restart_hold);

	/*
	 * chg-49 (fix round 1): nothing to wait for after its safety stop;
	 * fix round 2: except its recovery, on an input, outside a 4.9 stop
	 * that does not end by itself
	 */
	if (m->c49_unsafe)
		hold = !m->c49_latched && !m->stopping && input &&
		       (!m->kick_policy_stop || recoverable);

	if (!m->kick_ws)
		return;
	if (hold)
		__pm_stay_awake(m->kick_ws);
	else
		__pm_relax(m->kick_ws);
}

/* After every sample attempt; @s is NULL when the sample failed. */
static void mx_kick_supervise(struct mx_ro *m, struct mx_snap *s)
{
	u64 now = ktime_to_ms(ktime_get_boottime());
	const char *why;

	if (!m->kick_en || m->stopping)
		return;
	why = m->kick_dead ? m->kick_why : mx_kick_check(m, s, now);
	/* G-CHG-RESTART: an owed CHG-on, only now that 4.9 would charge (r5) */
	why = mx_chg_restart_gate(m, s, why);
	if (!why)
		why = mx_kick_send(m, s);

	if (!why) {
		m->kicks++;
		m->last_kick_ms = now;
		if (!m->kicking && m->kick_logs < KICK_LOG_MAX) {
			m->kick_logs++;
			dev_info(m->dev,
				 "charger wdt kick: %s (batt " DC_FMT "C chg " DC_FMT "C vcell %dmV cv %dmV cc %dmA chg_dtls %x %s)\n",
				 m->kicks == 1 ? "started" : "resumed",
				 DC_ARG(s->therm_dc[THERM_BATT]),
				 DC_ARG(s->therm_dc[THERM_CHG]), s->vcell_mv,
				 conv_float_mv(s->cnfg04), conv_chg_cc_ma(s->cnfg02),
				 DTLS01_CHG(s->dtls1), chg_dtls_name(DTLS01_CHG(s->dtls1)));
		}
		m->kicking = true;
		if (DTLS01_CHG(s->dtls1) == 0xb && !m->restart_en && !m->kick_expired_logged) {
			m->kick_expired_logged = true;
			dev_warn(m->dev,
				 "charger wdt kick: watchdog had already expired (chg_dtls b); a kick does not restart charging (4.9 restarts it: owner gate G-CHG-RESTART, closed)\n");
		}
		mx_chg_restart(m);
		mx_kick_ws(m, s);
		return;
	}

	if ((m->kicking || !m->kick_why) && m->kick_logs < KICK_LOG_MAX) {
		m->kick_logs++;
		if (s && s->valid)
			dev_warn(m->dev,
				 "charger wdt kick: %s: %s (batt %s" DC_FMT "C chg %s" DC_FMT "C vcell %dmV avg %dmV cnfg00 %02x cnfg02 %02x cnfg04 %02x); the charger watchdog ends charging within ~80 s\n",
				 m->kicking ? "stopped" : "not started", why,
				 s->therm_ok[THERM_BATT] ? "" : "?",
				 DC_ARG(s->therm_dc[THERM_BATT]),
				 s->therm_ok[THERM_CHG] ? "" : "?",
				 DC_ARG(s->therm_dc[THERM_CHG]), s->vcell_mv,
				 s->avgvcell_mv, s->cnfg00, s->cnfg02, s->cnfg04);
		else
			dev_warn(m->dev,
				 "charger wdt kick: %s: %s; the charger watchdog ends charging within ~80 s\n",
				 m->kicking ? "stopped" : "not started", why);
	}
	if (m->kicking)
		m->kick_stops++;
	m->kicking = false;
	m->kick_why = why;
	mx_kick_ws(m, s);
}

/*
 * chg-49 (G-CHG-CURRENT): 4.9's AICL, max77705_aicl_isr_work()
 * (max77705_charger.c:1993-2069) on a poll instead of the AICL interrupt:
 * while CHG_INT_OK.AICL_OK is clear on a wired input that is not HV, the
 * input limit goes down 100 mA (REDUCE_CURRENT_STEP) every 100 ms
 * (AICL_WORK_DELAY), not below 300 mA (MINIMUM_INPUT_CURRENT). The result is
 * 4.9's aicl_current: it replaces the table input until the type changes or
 * the input is removed. Every step is a guarded CNFG_09 write with read-back.
 * fix round 1 (Sol R1-S5): 4.9's worker does not need a valid input: it also
 * steps while the source sags (CHGIN_DTLS 01 with VBUS still detected); it
 * stops at an overvoltage, without VBUS (a detach) or on wireless.
 */
static void mx_aicl_work(struct work_struct *work)
{
	struct mx_ro *m = container_of(to_delayed_work(work), struct mx_ro, aicl);
	u8 ok, d0, c00, c09, bc, chgin;
	bool again = false, vbus, present;
	const char *why;
	int cur, nxt, i;

	mutex_lock(&m->lock);
	if (m->stopping || !m->c49_aicl_run || !mx_c49_live(m) || m->c49_unsafe)
		goto out;
	if (mx_read_u8(m, MX_ADDR_CHG, CHG_REG_INT_OK, &ok) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_DTLS_00, &d0) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_00, &c00) ||
	    mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_09, &c09))
		goto out;
	/*
	 * fix round 3 (Sol R3-S8): every other managed register verified in
	 * every run, as in the poll (the bits chg-49 owns): a change behind the
	 * driver falls back at once, not only at the next poll
	 */
	for (i = 0; i < ARRAY_SIZE(c49_regs); i++) {
		u8 r = c49_regs[i].reg, v;

		if (r == MX_C49_REG_CNFG_09)
			continue;		/* below, while the charger owns it */
		if (mx_read_u8(m, MX_ADDR_CHG, r, &v))
			goto out;
		if ((v ^ *mx_c49_exp(m, r)) & mx_c49_own(m, r)) {
			mx_chg49_fail(m, NULL, r, "register changed outside this driver");
			goto out;
		}
	}
	chgin = DTLS00_CHGIN(d0);
	vbus = !mx_read_u8(m, MX_ADDR_USBC, USBC_REG_BC_STATUS, &bc) && (bc & BC_VBUSDET);
	present = chgin == IN_DTLS_VALID || (chgin == IN_DTLS_UV && vbus);
	/* a wired input (valid or sagging) the charger limits, still the probe CNFG_00 */
	if (!present || (ok & INT_OK_WCIN) || DTLS00_WCIN(d0) == IN_DTLS_OV ||
	    !(d0 & DTLS00_AUTOIBUS) || (c00 & CNFG00_OTG_BOOST) || !mx_cnfg00_ok(m, c00) ||
	    m->c49_tgt.cons || m->c49_tgt.type == C49_HV)
		goto out;
	if (c09 != m->c49_exp09) {
		mx_chg49_fail(m, NULL, MX_C49_REG_CNFG_09, "register changed outside this driver");
		goto out;
	}
	if ((ok & INT_OK_AICL) && chgin == IN_DTLS_VALID)
		goto out;			/* AICL over: the limit stays */
	cur = conv_chgin_ilim(c09);
	if (cur <= C49_AICL_MIN)
		goto out;
	nxt = max(cur - C49_AICL_STEP, C49_AICL_MIN);
	why = mx_chg49_set(m, MX_C49_REG_CNFG_09, MX_C49_MASK_ILIM, c49_ilim_code(nxt),
			   &m->c49_exp09, &c09);
	if (why) {
		mx_chg49_fail(m, NULL, MX_C49_REG_CNFG_09, why);
		goto out;
	}
	m->aicl_steps++;
	m->c49_aicl_ma = conv_chgin_ilim(c09);
	/* 4.9 POWER_SUPPLY_EXT_PROP_AICL_CURRENT: max_charge_power = 5 V * aicl */
	m->c49_max_mw = 5 * m->c49_aicl_ma;
	if (m->aicl_steps <= KICK_LOG_MAX)
		dev_info(m->dev, "chg-49: AICL active%s: input limit %d -> %d mA (4.9 aicl)\n",
			 chgin == IN_DTLS_UV ? " (input sagging)" : "", cur, m->c49_aicl_ma);
	again = m->c49_aicl_ma > C49_AICL_MIN;
out:
	m->c49_aicl_run = again;
	mutex_unlock(&m->lock);
	if (again)
		queue_delayed_work(system_power_efficient_wq, &m->aicl,
				   msecs_to_jiffies(C49_AICL_MS));
}

/*
 * int13-fix r2 (Sol R2-S1): the battery registered before the 0x66 owner
 * published its PMIC ID; take it once it does (the owner's published cache,
 * no bus access). Caller holds m->lock.
 */
static void mx_pmic_id_refresh(struct mx_ro *m)
{
	u8 id, rev;
	int ret;

	if (!m->pmic_id_pending)
		return;
	ret = crownlte_max77705_pmic_id(&id, &rev);
	if (ret == -EPROBE_DEFER)
		return;
	m->pmic_id_pending = false;
	if (ret) {
		m->pmic_src = "owner, ID read failed (after the battery probe)";
		dev_warn(m->dev, "MAX77705 PMIC ID: the 0x%02x owner published its read error %d after the battery probe\n",
			 MX_ADDR_PMIC, ret);
		return;
	}
	m->pmic_id = id;
	m->pmic_rev = rev;
	m->pmic_src = "owner, published after the battery probe";
	dev_info(m->dev, "MAX77705 PMIC id %02x rev %02x (owner, published after the battery probe)\n",
		 id, rev);
}

/*
 * @kick: the regular monitor (charger watchdog kick supervised).
 * !@kick: the sensor hub's overheat refresh (R1-S1): "battery" always gets a
 * uevent after a good sample (the temperatures are not in @changed), "ac"
 * when its temperature (the charger NTC) changed.
 */
/*
 * int15 (Sol R3, closed-gate leftover): log once per boot when the charger
 * reports the VBUS boost on (CNFG_00 OTG|BOOST) while G-OTG is closed (the
 * USB-C owner decided so at its probe; armed or not yet decided: nothing
 * here, the USB-C driver owns the boost then). Read-only: @cnfg00 is the
 * value this poll's sample already read; nothing is written. With G-OTG
 * closed no driver may switch the boost off (4.9's own shutdown wrote
 * CNFG_00 = 0x04), so a boost left on by the boot firmware or a previous
 * kernel is reported for the owner.
 */
/*
 * int15 s4 (Sol R4-S13): once per boot, not per device instance: a rebind
 * allocates a new struct mx_ro, so the flag lives outside it. Only read and
 * set under the one instance's m->lock (one battery monitor per boot).
 */
static bool mx_otg_closed_warned;

static void mx_otg_closed_check(struct mx_ro *m, u8 cnfg00)
{
	if (mx_otg_closed_warned || !(cnfg00 & CNFG00_OTG_BOOST))
		return;
	if (exynos9810_max77705_otg_gate_state() != 0)
		return;
	mx_otg_closed_warned = true;
	dev_warn(m->dev, "G-OTG closed: VBUS boost found on (CNFG_00 %02x, OTG|BOOST %02x): left unchanged: gate closed\n",
		 cnfg00, (u8)(cnfg00 & CNFG00_OTG_BOOST));
}

static void mx_update(struct mx_ro *m, bool kick)
{
	struct mx_snap s = {};
	bool changed, ac_temp;
	int ret;

	mutex_lock(&m->lock);
	mx_pmic_id_refresh(m);
	ret = mx_sample(m, &s);
	if (kick)
		mx_kick_supervise(m, ret ? NULL : &s);
	if (ret) {
		mutex_unlock(&m->lock);
		dev_warn_ratelimited(m->dev, "sample failed: %d\n", ret);
		return;
	}
	mx_otg_closed_check(m, s.cnfg00);
	changed = !m->snap.valid || s.status != m->snap.status ||
		  s.cable != m->snap.cable || s.capacity != m->snap.capacity ||
		  s.health != m->snap.health || s.present != m->snap.present;
	ac_temp = s.therm_ok[THERM_CHG] != m->snap.therm_ok[THERM_CHG] ||
		  (s.therm_ok[THERM_CHG] &&
		   s.therm_dc[THERM_CHG] != m->snap.therm_dc[THERM_CHG]);
	m->snap = s;
	mutex_unlock(&m->lock);

	if (changed) {
		power_supply_changed(m->psy_bat);
		power_supply_changed(m->psy_ac);
		power_supply_changed(m->psy_usb);
		power_supply_changed(m->psy_wl);
	} else if (!kick) {
		power_supply_changed(m->psy_bat);
		if (ac_temp)
			power_supply_changed(m->psy_ac);
	}
}

/*
 * Sensor hub overheat notify (crownlte sensors S3, sensors-s3.md). 4.9's
 * SSP driver set POWER_SUPPLY_EXT_PROP_OVERHEAT_NOTIFY on "battery" for every
 * hub thermistor event, and sec_battery then ran its monitor at once
 * (sec_battery.c:4399-4404). Here the event refreshes the sample and the
 * power_supply uevent right away (at most once a second, coalesced), without
 * the charger watchdog kick, which stays on the regular monitor's period.
 * This driver changes no charging state on temperature (read-only), so the
 * refresh is what the notify can do: the health HAL and thermal see the new
 * battery temperature without waiting for the next poll.
 */
static DEFINE_SPINLOCK(mx_notify_lock);
static struct mx_ro *mx_notify_target;	/* NULL: not probed or stopping */

/*
 * R1-S7/R2-S2: the 1 s spacing runs from the END of the previous refresh.
 * mx_update() may wait for m->lock (a slow regular sample), so the next
 * permitted time is set under mx_notify_lock only after it completes. Any
 * queued run rechecks it first and requeues itself for the rest. The work
 * item never runs concurrently with itself (workqueue non-reentrancy), so a
 * run queued during a refresh sees the deadline that refresh set.
 */
static void mx_notify_work(struct work_struct *work)
{
	struct mx_ro *m = container_of(to_delayed_work(work), struct mx_ro,
				       notify);
	unsigned long flags, now = jiffies;
	bool run = true;

	spin_lock_irqsave(&mx_notify_lock, flags);
	if (time_before(now, m->notify_next)) {
		run = false;
		if (mx_notify_target == m)
			queue_delayed_work(system_power_efficient_wq, &m->notify,
					   m->notify_next - now);
	}
	spin_unlock_irqrestore(&mx_notify_lock, flags);
	if (!run)
		return;

	mx_update(m, false);

	spin_lock_irqsave(&mx_notify_lock, flags);
	m->notify_next = jiffies + HZ;
	spin_unlock_irqrestore(&mx_notify_lock, flags);
}

void max77705_ro_battery_overheat_notify(void)
{
	struct mx_ro *m;
	unsigned long flags, now, delay = 0;
	bool first = false;

	spin_lock_irqsave(&mx_notify_lock, flags);
	m = mx_notify_target;
	if (m && !delayed_work_pending(&m->notify)) {
		now = jiffies;
		if (time_before(now, m->notify_next))
			delay = m->notify_next - now;
		first = !m->notifies++;
		queue_delayed_work(system_power_efficient_wq, &m->notify, delay);
	}
	spin_unlock_irqrestore(&mx_notify_lock, flags);
	/* m is not used after the unlock (a removal may free it) */
	if (first)
		pr_info("max77705-ro-battery: overheat notify from the sensor hub: battery sample refreshed at once (later ones at most 1/s)\n");
}
EXPORT_SYMBOL_GPL(max77705_ro_battery_overheat_notify);

static void mx_monitor_work(struct work_struct *work)
{
	struct mx_ro *m = container_of(to_delayed_work(work), struct mx_ro,
				       monitor);
	bool stopping;
	u32 ms;

	mx_update(m, true);
	mutex_lock(&m->lock);
	ms = m->snap.cable != CABLE_NONE ? m->poll_chg_ms : m->poll_ms;
	stopping = m->stopping;
	mutex_unlock(&m->lock);
	if (stopping)
		return;
	if (m->kick_en)
		ms = KICK_PERIOD_MS;
	queue_delayed_work(system_power_efficient_wq, &m->monitor,
			   msecs_to_jiffies(ms));
}

/* --- power_supply ------------------------------------------------------- */

static enum power_supply_property mx_bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_VOLTAGE_OCV,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CURRENT_AVG,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
};

static int mx_bat_get(struct power_supply *psy, enum power_supply_property psp,
		      union power_supply_propval *val)
{
	struct mx_ro *m = power_supply_get_drvdata(psy);
	struct mx_snap s;

	mutex_lock(&m->lock);
	s = m->snap;
	mutex_unlock(&m->lock);
	if (!s.valid)
		return -ENODATA;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = s.status;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		val->intval = s.charge_type;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = s.health;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = s.present;
		break;
	case POWER_SUPPLY_PROP_ONLINE:		/* 4.9: sec_battery cable_type */
		val->intval = s.cable;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = m->technology;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = s.vcell_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_AVG:
		val->intval = s.avgvcell_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		val->intval = s.vfocv_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = m->current_ma ? s.inow_ma : s.inow_ua;
		break;
	case POWER_SUPPLY_PROP_CURRENT_AVG:
		val->intval = m->current_ma ? s.iavg_ma : s.iavg_ua;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:	/* FULLCAPREP, uAh */
		val->intval = (s.fullcaprep_mah > 0 ? s.fullcaprep_mah :
			       conv_cap_mah(m, m->design_cap)) * 1000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = conv_cap_mah(m, m->design_cap) * 1000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:	/* 4.9: Capacity * raw_capacity */
		val->intval = m->design_cap * s.raw_capacity;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:	/* 4.9: CYCLES / 100 */
		val->intval = s.cycles_reg / 100;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = s.capacity;
		break;
	case POWER_SUPPLY_PROP_TEMP:		/* 0.1 degC */
		val->intval = s.temp_dc;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static enum power_supply_property mx_src_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

/* 4.9 sec_ac_props: ONLINE, TEMP (chg_temp), VOLTAGE_MAX, CURRENT_MAX */
static enum power_supply_property mx_ac_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static enum power_supply_property mx_wl_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_VOLTAGE_MAX,
	POWER_SUPPLY_PROP_CURRENT_MAX,
};

static bool mx_src_online(enum power_supply_type type, int cable)
{
	switch (type) {
	case POWER_SUPPLY_TYPE_MAINS:
		return cable == CABLE_TA;
	case POWER_SUPPLY_TYPE_USB:
		return cable == CABLE_USB || cable == CABLE_USB_CDP;
	case POWER_SUPPLY_TYPE_WIRELESS:
		return cable == CABLE_WIRELESS;
	default:
		return false;
	}
}

static int mx_src_get(struct power_supply *psy, enum power_supply_property psp,
		      union power_supply_propval *val)
{
	struct mx_ro *m = power_supply_get_drvdata(psy);
	struct mx_snap s;
	bool on;

	mutex_lock(&m->lock);
	s = m->snap;
	mutex_unlock(&m->lock);
	if (!s.valid)
		return -ENODATA;
	on = mx_src_online(psy->desc->type, s.cable);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		/* sec_ac_get_property(): no "online" during OVP/UVLO */
		val->intval = on && s.health != POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = on;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = on ? s.vmax_uv : 0;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = on ? s.input_ma * 1000 : 0;
		break;
	case POWER_SUPPLY_PROP_TEMP:	/* 4.9: battery->chg_temp, 0.1 degC */
		if (!s.therm_ok[THERM_CHG])
			return -ENODATA;
		val->intval = s.therm_dc[THERM_CHG];
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc mx_bat_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = mx_bat_props,
	.num_properties = ARRAY_SIZE(mx_bat_props),
	.get_property = mx_bat_get,
};

static const struct power_supply_desc mx_ac_desc = {
	.name = "ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = mx_src_props,
	.num_properties = ARRAY_SIZE(mx_src_props),
	.get_property = mx_src_get,
};

/* "ac" with the charger thermistor: the core adds thermal zone "ac" */
static const struct power_supply_desc mx_ac_temp_desc = {
	.name = "ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = mx_ac_props,
	.num_properties = ARRAY_SIZE(mx_ac_props),
	.get_property = mx_src_get,
};

/*
 * 4.9 sec_battery_sysfs.c battery/{batt,chg,usb}_temp{,_adc}: last polled
 * values (0.1 degC and trimmed-mean ADC code). Read-only.
 */
static ssize_t mx_therm_show(struct device *dev, char *buf, int id, bool adc)
{
	struct mx_ro *m = power_supply_get_drvdata(to_power_supply(dev));
	struct mx_snap s;

	mutex_lock(&m->lock);
	s = m->snap;
	mutex_unlock(&m->lock);
	if (!s.valid)
		return -ENODATA;
	if (id == THERM_BATT && !adc)
		return sysfs_emit(buf, "%d\n", s.temp_dc);
	if (!s.therm_ok[id])
		return -ENODATA;
	return sysfs_emit(buf, "%d\n", adc ? s.therm_raw[id] : s.therm_dc[id]);
}

#define MX_THERM_ATTR(_name, _id, _adc)					\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	return mx_therm_show(dev, buf, _id, _adc);			\
}									\
static DEVICE_ATTR_RO(_name)

MX_THERM_ATTR(batt_temp, THERM_BATT, false);
MX_THERM_ATTR(batt_temp_adc, THERM_BATT, true);
MX_THERM_ATTR(chg_temp, THERM_CHG, false);
MX_THERM_ATTR(chg_temp_adc, THERM_CHG, true);
MX_THERM_ATTR(usb_temp, THERM_USB, false);
MX_THERM_ATTR(usb_temp_adc, THERM_USB, true);

/*
 * r4 (Sol R4-S5): battery/lcd is a read-only diagnostic of what the 4.9
 * safety timer uses (4.9's BATT_EVENT_LCD was written by the Samsung
 * framework; nothing writes it on Lineage): the display power state from
 * the sleep-2 notifier, "1", "0", or "1 unknown" (treated as on).
 */
static ssize_t lcd_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct mx_ro *m = power_supply_get_drvdata(to_power_supply(dev));
	s8 v;

	mutex_lock(&m->lock);
	v = m->t49_disp;
	mutex_unlock(&m->lock);
	return v < 0 ? sysfs_emit(buf, "1 unknown\n") : sysfs_emit(buf, "%d\n", v);
}
static DEVICE_ATTR_RO(lcd);

/*
 * chg-49: 4.9 battery/siop_level (sec_battery_sysfs.c:1305-1320): 0..100,
 * anything else is 100. Below 100: wired charging current <= 1800 mA, input
 * <= 1200 mA (9 V: 500 mA), no mix limit, and the safety timer stands still
 * while charging. It only lowers currents (G-CHG-CURRENT); it takes effect
 * at the next poll (<= 10 s). Nothing on Lineage writes it: default 100.
 */
static ssize_t siop_level_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct mx_ro *m = power_supply_get_drvdata(to_power_supply(dev));
	int v;

	mutex_lock(&m->lock);
	v = m->siop;
	mutex_unlock(&m->lock);
	return sysfs_emit(buf, "%d\n", v);
}

static ssize_t siop_level_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct mx_ro *m = power_supply_get_drvdata(to_power_supply(dev));
	int v, ret = kstrtoint(buf, 10, &v);

	if (ret)
		return ret;
	if (v < 0 || v > 100)
		v = 100;
	mutex_lock(&m->lock);
	/* only with G-CHG-CURRENT armed: a closed gate keeps int14's policy */
	if (!m->c49_cur_en) {
		mutex_unlock(&m->lock);
		return -EPERM;
	}
	if (m->siop != v)
		dev_info(m->dev, "siop_level %d -> %d%s\n", m->siop, v,
			 mx_c49_live(m) ? "" : " (G-CHG-CURRENT fell back: no current change)");
	m->siop = v;
	mutex_unlock(&m->lock);
	return count;
}
static DEVICE_ATTR_RW(siop_level);

static struct attribute *mx_bat_attrs[] = {
	&dev_attr_lcd.attr,
	&dev_attr_siop_level.attr,
	&dev_attr_batt_temp.attr,
	&dev_attr_batt_temp_adc.attr,
	&dev_attr_chg_temp.attr,
	&dev_attr_chg_temp_adc.attr,
	&dev_attr_usb_temp.attr,
	&dev_attr_usb_temp_adc.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mx_bat);

static const struct power_supply_desc mx_usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = mx_src_props,
	.num_properties = ARRAY_SIZE(mx_src_props),
	.get_property = mx_src_get,
};

static const struct power_supply_desc mx_wl_desc = {
	.name = "wireless",
	.type = POWER_SUPPLY_TYPE_WIRELESS,
	.properties = mx_wl_props,
	.num_properties = ARRAY_SIZE(mx_wl_props),
	.get_property = mx_src_get,
};

/* --- zero-write evidence and self-test ----------------------------------- */

static int mx_snapshot_cfg(struct mx_ro *m, u16 *fg_cfg, u16 *fg_learn,
			   u8 *chg_cfg)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(fg_cfg_regs); i++) {
		ret = mx_fg_word(m, fg_cfg_regs[i], &fg_cfg[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(fg_learn_regs); i++) {
		ret = mx_fg_word(m, fg_learn_regs[i], &fg_learn[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < CHG_NUM_CNFG; i++) {
		ret = mx_read_u8(m, MX_ADDR_CHG, CHG_REG_CNFG_FIRST + i,
				 &chg_cfg[i]);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * chg-49 trial self-test: the cable type as 4.9 would see it, the target,
 * the registers read back just now and the 4.9 policy state. PASS: no
 * fallback, and while kicking (4.9 charges) every armed field holds the
 * target (the conservative values for the types this driver does not program). Caller holds
 * m->lock; @cfg is the CNFG_00..14 snapshot just read.
 */
static bool mx_chg49_selftest(struct mx_ro *m, const u8 *cfg)
{
	const struct mx_c49 *t = &m->c49_appl;
	const struct mx_snap *s = &m->snap;
	u8 c02 = cfg[CHG_REG_CNFG_02 - CHG_REG_CNFG_FIRST];
	u8 c03 = cfg[CHG_REG_CNFG_03 - CHG_REG_CNFG_FIRST];
	u8 c04 = cfg[CHG_REG_CNFG_04 - CHG_REG_CNFG_FIRST];
	u8 c09 = cfg[CHG_REG_CNFG_09 - CHG_REG_CNFG_FIRST];
	bool ok = !m->c49_dead && !m->c49_unsafe, at = true;
	int type = clamp(t->type, 0, C49_NUM - 1);

	if (ok && m->kicking && s->valid) {
		if (m->c49_cur_en)
			at = (c02 & MX_C49_MASK_CC) == t->cc_code &&
			     (c03 & MX_C49_MASK_TO) == t->to_code &&
			     (!(s->dtls0 & DTLS00_AUTOIBUS) ||
			      (c09 & MX_C49_MASK_ILIM) == t->in_code);
		if (m->c49_cv_en)
			at = at && (c04 & MX_C49_MASK_CV) == t->cv_code;
		ok = at;
	}
	dev_info(m->dev,
		 "battery selftest: chg-49: G-CHG-CURRENT %s (9 V sub-switch %s, no HV negotiation in this build), G-CHG-CV %s; cable %s (bc %02x cc0 %02x pd1 %02x vbyp %d mV autoibus %d)%s; target in %d mA cc %d mA topoff %d mA cv %d mV%s\n",
		 m->c49_cur_en ? "armed" : "closed", m->c49_hv_en ? "armed" : "closed",
		 m->c49_cv_en ? "armed" : "closed", c49_type_name[type], s->bc & 0xff,
		 s->cc0 & 0xff, s->pd1 & 0xff, s->vbyp_mv, !!(s->dtls0 & DTLS00_AUTOIBUS),
		 t->rp ? " (4.9 Rp level applied)" : "", t->in_ma, t->cc_ma, t->to_ma, t->cv_mv,
		 t->cons ? " (conservative values)" : "");
	dev_info(m->dev,
		 "battery selftest: chg-49: read back CNFG_09 %02x (%d mA) CNFG_02 %02x (%d mA) CNFG_03 %02x (%d mA) CNFG_04 %02x (%d mV); 4.9 state health %u status %u swelling %d block %d events %02x cv_drop %d mix %d chg_limit %d siop %d aicl %d mA max_power %d mW; writes %lu fails %lu aicl_steps %lu recoveries %u%s%s%s%s -> %s\n",
		 c09, conv_chgin_ilim(c09), c02, conv_chg_cc_ma(c02), c03, conv_topoff_ma(c03),
		 c04, conv_float_mv(c04), m->t49_health, m->t49_status, m->t49_swell,
		 m->t49_block, m->t49_ev, m->t49_cv_drop, m->t49_mix, m->c49_chg_limit,
		 m->siop, m->c49_aicl_ma, m->c49_max_mw, m->c49_writes, m->c49_fails,
		 m->aicl_steps, m->c49_recovered, m->c49_dead ? ", FELL BACK (decreases only)" : "",
		 !m->c49_unsafe ? "" : !m->c49_latched ?
		 (m->c49_chg_off ? ", NO SAFE STATE (recovering, no kick, CHG cleared)" : ", NO SAFE STATE (recovering, no kick)") :
		 m->c49_chg_off ? ", NO SAFE STATE (no kick, CHG cleared)" : ", NO SAFE STATE (no kick)",
		 m->c49_why ? ", last: " : "", m->c49_why ?: "",
		 ok ? "PASS" : at ? "FAIL" : "FAIL (registers are not the target while charging)");
	return ok;
}

static void mx_selftest_work(struct work_struct *work)
{
	struct mx_ro *m = container_of(to_delayed_work(work), struct mx_ro,
				       selftest);
	u16 fg_cfg[ARRAY_SIZE(fg_cfg_regs)], fg_learn[ARRAY_SIZE(fg_learn_regs)];
	u8 chg_cfg[CHG_NUM_CNFG];
	int fg_diff = 0, learn_diff = 0, chg_diff = 0, muic_now, i, ret;
	bool sane, pass, c49_ok = true;
	struct mx_snap s;

	mx_update(m, true);

	mutex_lock(&m->lock);
	s = m->snap;
	ret = mx_snapshot_cfg(m, fg_cfg, fg_learn, chg_cfg);
	if (!ret) {
		for (i = 0; i < ARRAY_SIZE(fg_cfg_regs); i++) {
			if (fg_cfg[i] == m->fg_cfg0[i])
				continue;
			fg_diff++;
			dev_warn(m->dev,
				 "battery selftest: FG cfg reg 0x%02x changed %04x -> %04x\n",
				 fg_cfg_regs[i], m->fg_cfg0[i], fg_cfg[i]);
		}
		for (i = 0; i < ARRAY_SIZE(fg_learn_regs); i++) {
			if (fg_learn[i] == m->fg_learn0[i])
				continue;
			learn_diff++;
			dev_info(m->dev,
				 "battery selftest: FG learned reg 0x%02x %04x -> %04x (gauge-internal)\n",
				 fg_learn_regs[i], m->fg_learn0[i], fg_learn[i]);
		}
		for (i = 0; i < CHG_NUM_CNFG; i++) {
			u8 reg = CHG_REG_CNFG_FIRST + i;
			u8 mask = m->kick_en && reg == CHG_REG_CNFG_06 ?
				  (u8)~MX_KICK_MASK : mx_c49_own(m, reg);
			/* chg-49: its registers against its expected values (= probe when closed) */
			u8 ref = reg == MX_C49_REG_CNFG_02 || reg == MX_C49_REG_CNFG_03 ||
				 reg == MX_C49_REG_CNFG_04 || reg == MX_C49_REG_CNFG_09 ?
				 *mx_c49_exp(m, reg) : m->chg_cfg0[i];

			if (!((chg_cfg[i] ^ ref) & mask))
				continue;
			chg_diff++;
			dev_warn(m->dev,
				 "battery selftest: CHG CNFG reg 0x%02x changed %02x -> %02x\n",
				 reg, ref, chg_cfg[i]);
		}
		if (m->c49_cur_en || m->c49_cv_en)
			c49_ok = mx_chg49_selftest(m, chg_cfg);
	}
	mutex_unlock(&m->lock);

	muic_now = exynos9810_max77705_muic_write_count();

	dev_info(m->dev,
		 "battery selftest: soc=%d%% raw=%d.%d%% repsoc=%d.%d%% vfsoc=%d.%d%% cap_max=%d vcell=%dmV vavg=%dmV vocv=%dmV inow=%dmA iavg=%dmA\n",
		 s.capacity, s.raw_capacity / 10, s.raw_capacity % 10,
		 s.repsoc_dp / 10, s.repsoc_dp % 10, s.vfsoc_dp / 10,
		 s.vfsoc_dp % 10, m->capacity_max, s.vcell_mv, s.avgvcell_mv,
		 s.vfocv_mv, s.inow_ma, s.iavg_ma);
	dev_info(m->dev,
		 "battery selftest: temp=%d.%dC (%s) fg_temp=%d.%dC (CONFIG=%04x TEX=%d, %s since probe) present=%d health=%d cycles=%d fullcaprep=%dmAh fullcapnom=%dmAh repcap=%dmAh design=%dmAh\n",
		 s.temp_dc / 10, abs(s.temp_dc % 10),
		 s.therm_ok[THERM_BATT] ? "SoC ADC" : "FG TEMP",
		 s.fg_temp_dc / 10, abs(s.fg_temp_dc % 10), s.config,
		 !!(s.config & FG_CONFIG_TEX),
		 m->temp_changed ? "changed" : "UNCHANGED", s.present, s.health,
		 s.cycles_reg / 100, s.fullcaprep_mah, s.fullcapnom_mah,
		 s.repcap_mah, conv_cap_mah(m, m->design_cap));
	dev_info(m->dev,
		 "battery selftest: charger int_ok=%02x dtls=%02x/%02x/%02x (chg=%x %s bat=%x chgin=%x wcin=%x autoibus=%d) cnfg00=%02x(mode=%x wdten=%d) cc=%dmA cv=%dmV ilim=%dmA vbyp=%dmV bc=%d\n",
		 s.int_ok, s.dtls0, s.dtls1, s.dtls2, DTLS01_CHG(s.dtls1),
		 chg_dtls_name(DTLS01_CHG(s.dtls1)), DTLS01_BAT(s.dtls1),
		 DTLS00_CHGIN(s.dtls0), DTLS00_WCIN(s.dtls0),
		 !!(s.dtls0 & DTLS00_AUTOIBUS), s.cnfg00, CNFG00_MODE(s.cnfg00),
		 !!(s.cnfg00 & CNFG00_WDTEN), conv_chg_cc_ma(s.cnfg02),
		 conv_float_mv(s.cnfg04), s.input_ma, s.vbyp_mv, s.bc);
	dev_info(m->dev,
		 "battery selftest: online cable=%d ac=%d usb=%d wireless=%d status=%d\n",
		 s.cable, mx_src_online(POWER_SUPPLY_TYPE_MAINS, s.cable),
		 mx_src_online(POWER_SUPPLY_TYPE_USB, s.cable),
		 mx_src_online(POWER_SUPPLY_TYPE_WIRELESS, s.cable), s.status);

	mutex_lock(&m->lock);
	if (m->kick_en)
		dev_info(m->dev,
			 "battery selftest: charger wdt kick on: %s, kicks=%lu stops=%lu restarts=%lu/%lu (G-CHG-RESTART %s) last kick %lld ms ago%s%s\n",
			 m->kicking ? "kicking" : "NOT kicking", m->kicks,
			 m->kick_stops, m->restarts, m->restart_fails,
			 m->restart_en ? "open" : "closed",
			 m->kicks ? (s64)(ktime_to_ms(ktime_get_boottime()) -
					  m->last_kick_ms) : -1LL,
			 m->kick_why && !m->kicking ? ", reason: " : "",
			 m->kick_why && !m->kicking ? m->kick_why : "");
	else
		dev_info(m->dev, "battery selftest: charger wdt kick off (no samsung,charger-wdt-kick)\n");
	mutex_unlock(&m->lock);

	sane = s.present && s.vcell_mv >= 3000 && s.vcell_mv <= 4500 &&
	       s.capacity >= 0 && s.capacity <= 100 &&
	       s.temp_dc > -200 && s.temp_dc < 800;
	pass = !ret && sane && (m->kick_en || m->writes == 0) && fg_diff == 0 &&
	       chg_diff == 0 && c49_ok;
	dev_info(m->dev,
		 "battery selftest: i2c reads=%lu read_errors=%lu writes=%lu (%s%s) fg_cfg_changed=%d chg_cnfg_changed=%d learned_changed=%d muic_opcode_writes=%d (at probe %d) sane=%d -> %s\n",
		 m->reads, m->read_errors, m->writes,
		 !m->kick_en ? "no write enabled" : m->restart_en ?
		 "CNFG_06 WDTCLR kicks and G-CHG-RESTART CNFG_00 CHG off/on" :
		 "CNFG_06 WDTCLR kicks",
		 !m->kick_en ? "" : m->c49_cur_en || m->c49_cv_en ?
		 ", chg-49 CNFG_02/03/04/09 fields" : " only",
		 fg_diff, chg_diff, learn_diff, muic_now, m->muic_writes_at_probe,
		 sane, pass ? "PASS" : "FAIL");
}

/*
 * DT-gated ADC thermistor self-test (samsung,adc-selftest-ms): fresh 4.9
 * sampling of each wired thermistor with every raw code shown, comparison
 * with the FG TEMP register, and the "battery"/"ac" thermal zones read
 * through the thermal core.
 */
static int mx_zone_temp(struct power_supply *psy, const char **type)
{
	int mc = INT_MIN;

	*type = "-";
#ifdef CONFIG_THERMAL
	if (!IS_ERR_OR_NULL(psy->tzd)) {
		*type = thermal_zone_device_type(psy->tzd);
		if (thermal_zone_get_temp(psy->tzd, &mc))
			mc = INT_MIN;
	}
#endif
	return mc;
}

static void mx_adc_selftest_work(struct work_struct *work)
{
	struct mx_ro *m = container_of(to_delayed_work(work), struct mx_ro,
				       adc_selftest);
	int samples[MX_ADC_MAX_COUNT], count, i, j, raw, dc, ret, n_ok = 0;
	int n_wired = 0, bat_dc = INT_MIN, fg_dc, bat_mc, ac_mc;
	const char *bat_type, *ac_type;
	u16 fg_temp = 0, fg_cfg = 0;
	bool pass = true;
	char line[128];

	count = clamp_t(int, m->adc_check_count, 3, MX_ADC_MAX_COUNT);
	for (i = 0; i < THERM_NUM; i++) {
		struct mx_therm *t = &m->therm[i];
		int len = 0;
		bool in_range;

		if (!t->ch) {
			dev_info(m->dev, "adc selftest: %s thermistor not wired (no %s)\n",
				 mx_therm_dt[i].label, mx_therm_dt[i].chan);
			continue;
		}
		n_wired++;
		mutex_lock(&m->lock);
		ret = mx_adc_avg(m, t, samples, &raw);
		mutex_unlock(&m->lock);
		if (ret) {
			pass = false;
			dev_warn(m->dev, "adc selftest: %s ch%d read failed: %d\n",
				 mx_therm_dt[i].label, mx_therm_chan(t), ret);
			continue;
		}
		dc = mx_adc_to_temp(t, raw);
		if (i == THERM_BATT)
			bat_dc = dc;
		for (j = 0; j < count; j++)
			len += scnprintf(line + len, sizeof(line) - len, " %d",
					 samples[j]);
		/* outside the table = clamped: open or shorted NTC */
		in_range = raw > t->adc[0] && raw < t->adc[t->n - 1];
		if (in_range && dc > -200 && dc < 800)
			n_ok++;
		else
			pass = false;
		dev_info(m->dev,
			 "adc selftest: %s ch%d raw%s -> avg %d -> " DC_FMT "C (table %d..%d = " DC_FMT ".." DC_FMT "C%s) reads=%lu errors=%lu\n",
			 mx_therm_dt[i].label, mx_therm_chan(t), line, raw,
			 DC_ARG(dc), t->adc[0], t->adc[t->n - 1],
			 DC_ARG(t->temp[0]),
			 DC_ARG(t->temp[t->n - 1]),
			 in_range ? "" : ", OUT OF TABLE", t->reads, t->errors);
	}

	mutex_lock(&m->lock);
	ret = mx_fg_word(m, FG_TEMP, &fg_temp) ?: mx_fg_word(m, FG_CONFIG, &fg_cfg);
	mutex_unlock(&m->lock);
	fg_dc = conv_temp(fg_temp);
	if (ret)
		dev_warn(m->dev, "adc selftest: FG TEMP read failed: %d\n", ret);
	else if (bat_dc != INT_MIN)
		dev_info(m->dev,
			 "adc selftest: batt ADC " DC_FMT "C vs FG TEMP " DC_FMT "C (reg %04x, CONFIG.TEX=%d: %s, %s since probe) diff " DC_FMT "C; FG TEMP is never written by 6.12\n",
			 DC_ARG(bat_dc), DC_ARG(fg_dc),
			 fg_temp, !!(fg_cfg & FG_CONFIG_TEX),
			 (fg_cfg & FG_CONFIG_TEX) ? "host-written, stale" : "gauge-measured",
			 fg_temp != m->temp_first ? "changed" : "UNCHANGED",
			 DC_ARG(bat_dc - fg_dc));

	bat_mc = mx_zone_temp(m->psy_bat, &bat_type);
	ac_mc = mx_zone_temp(m->psy_ac, &ac_type);
	dev_info(m->dev,
		 "adc selftest: thermal zones \"%s\"=%d mC \"%s\"=%d mC (power_supply TEMP x100, tripless)\n",
		 bat_type, bat_mc, ac_type, ac_mc);
	if (m->therm[THERM_BATT].ch && (bat_mc == INT_MIN || strcmp(bat_type, "battery")))
		pass = false;
	if (m->therm[THERM_CHG].ch && (ac_mc == INT_MIN || strcmp(ac_type, "ac")))
		pass = false;

	dev_info(m->dev,
		 "adc selftest: thermistors wired=%d ok=%d max77705_writes=%lu%s -> %s\n",
		 n_wired, n_ok, m->writes,
		 m->kick_en ? " (charger wdt kicks)" : "",
		 pass && n_wired && (m->kick_en || m->writes == 0) ? "PASS" : "FAIL");
}

/* --- probe ------------------------------------------------------------- */

static void mx_parse_dt(struct mx_ro *m)
{
	struct device_node *np = m->dev->of_node;

#define RD(prop, field, def) \
	do { if (of_property_read_u32(np, prop, &m->field)) m->field = def; } while (0)
	RD("maxim,fg-resistor", fg_resistor, 2);
	RD("maxim,design-capacity", design_cap, 3753);
	RD("maxim,capacity-max", cap_max_dt, 1000);
	RD("maxim,capacity-max-margin", cap_max_margin, 300);
	RD("maxim,capacity-min", cap_min, 0);
	RD("maxim,capacity-calculation-type", cap_calc_type, 28);
	RD("samsung,full-check-current-1st", full_check_1st, 400);
	RD("samsung,technology", technology, POWER_SUPPLY_TECHNOLOGY_LION);
	RD("samsung,poll-ms", poll_ms, 30000);
	RD("samsung,poll-charging-ms", poll_chg_ms, 10000);
	RD("samsung,selftest-ms", selftest_ms, 0);
	RD("samsung,adc-selftest-ms", adc_selftest_ms, 0);
	RD("samsung,adc-check-count", adc_check_count, 5);
#undef RD
	if (of_property_read_s32(np, "samsung,temp-high-threshold", &m->t_high))
		m->t_high = 500;
	if (of_property_read_s32(np, "samsung,temp-high-recovery", &m->t_high_rec))
		m->t_high_rec = 450;
	if (of_property_read_s32(np, "samsung,temp-low-threshold", &m->t_low))
		m->t_low = 0;
	if (of_property_read_s32(np, "samsung,temp-low-recovery", &m->t_low_rec))
		m->t_low_rec = 50;
	m->current_ma = of_property_read_bool(np, "samsung,legacy-current-ma");
	m->kick_en = of_property_read_bool(np, "samsung,charger-wdt-kick");
	/* int13-fix r2: owner gate G-CHG-RESTART, only together with the kick */
	m->restart_en = m->kick_en && of_property_read_bool(np, "samsung,charger-wdt-restart");
	/*
	 * chg-49 owner gates, only together with the kick (the kick's policy
	 * step decides every write): G-CHG-CURRENT, its 9 V sub-switch, G-CHG-CV
	 */
	m->c49_cur_en = m->kick_en && of_property_read_bool(np, "samsung,chg-current");
	m->c49_hv_en = m->c49_cur_en && of_property_read_bool(np, "samsung,chg-hv-input");
	m->c49_cv_en = m->kick_en && of_property_read_bool(np, "samsung,chg-cv");
	m->siop = 100;
	m->c49_last_type = -1;
	m->t49_expired_ms = T49_EXPIRED_MS;	/* 4.9 parse: battery->expired_time */
	m->t49_disp = -1;			/* r4: display state unknown */

	if (!m->fg_resistor)
		m->fg_resistor = 1;
	if (m->cap_max_margin >= m->cap_max_dt)
		m->cap_max_margin = m->cap_max_dt / 2;
	if (m->cap_min >= m->cap_max_dt - m->cap_max_margin)
		m->cap_min = 0;
	m->poll_ms = clamp(m->poll_ms, 1000U, 600000U);
	m->poll_chg_ms = clamp(m->poll_chg_ms, 1000U, 600000U);
}

/*
 * r4 (Sol R4-S5): the display power state (sleep-2 notifier, as the
 * touchscreen and 4.9's FB blank / LCD event): the 4.9 safety timer stands
 * still while the screen is on. The registration delivers the current
 * state when the display power control exists.
 */
static int mx_disp_event(struct notifier_block *nb, unsigned long ev, void *data)
{
	struct mx_ro *m = container_of(nb, struct mx_ro, disp_nb);

	if (ev != EXYNOS9810_DISPLAY_ON && ev != EXYNOS9810_DISPLAY_OFF)
		return NOTIFY_DONE;
	mutex_lock(&m->lock);
	m->t49_disp = ev == EXYNOS9810_DISPLAY_ON;
	mutex_unlock(&m->lock);
	return NOTIFY_OK;
}

static void mx_disp_unhook(void *data)
{
	struct mx_ro *m = data;

	exynos9810_display_unregister_notifier(&m->disp_nb);
}

static void mx_ws_unregister(void *data)
{
	struct mx_ro *m = data;

	wakeup_source_unregister(m->kick_ws);
}

/*
 * chg-49 at probe: the expected values are the probe values; the first
 * target (and the fallback ceiling until the first poll) the conservative
 * values. fix round 1 (Sol R1-S2): the probe currents are never written
 * back as such (only as the ceiling of the conservative values), so they do
 * not limit the arming; G-CHG-CV is armed only with CV 4350 mV at probe
 * (4.9's chg_float_voltage: every CV write is 4350 or 4150 mV, never a
 * raise above the probe value). Otherwise it stays closed (int14
 * behaviour), with a log line.
 */
static void mx_chg49_arm(struct mx_ro *m)
{
	const u8 *p = m->chg_cfg0;
	u8 c02 = p[CHG_REG_CNFG_02 - CHG_REG_CNFG_FIRST], c03 = p[CHG_REG_CNFG_03 - CHG_REG_CNFG_FIRST];
	u8 c04 = p[CHG_REG_CNFG_04 - CHG_REG_CNFG_FIRST], c09 = p[CHG_REG_CNFG_09 - CHG_REG_CNFG_FIRST];

	m->c49_exp02 = c02;
	m->c49_exp03 = c03;
	m->c49_exp04 = c04;
	m->c49_exp09 = c09;
	memset(m->c49_try, 0xff, sizeof(m->c49_try));	/* -1: no write pending */
	m->c49_last_rp = -1;
	m->c49_tgt.type = -1;
	mx_c49_cons(m, &m->c49_tgt);
	mx_c49_cv(m, &m->c49_tgt);
	if (m->c49_cv_en && (c04 & MX_C49_MASK_CV) != MX_C49_CV_4350) {
		dev_err(m->dev, "chg-49: probe-time CNFG_04 %02x is not CV 4350 mV: G-CHG-CV stays closed\n",
			c04);
		m->c49_cv_en = false;
	}
	if (m->c49_cur_en || m->c49_cv_en)
		dev_info(m->dev, "chg-49: G-CHG-CURRENT %s (9 V sub-switch %s; no HV negotiation in this build), G-CHG-CV %s; probe CNFG_09 %02x (%d mA) CNFG_02 %02x (%d mA) CNFG_03 %02x (%d mA) CNFG_04 %02x (%d mV)\n",
			 m->c49_cur_en ? "ARMED" : "closed", m->c49_hv_en ? "armed" : "closed",
			 m->c49_cv_en ? "ARMED" : "closed", c09, conv_chgin_ilim(c09), c02,
			 conv_chg_cc_ma(c02), c03, conv_topoff_ma(c03), c04, conv_float_mv(c04));
}

/*
 * chg-49 at unbind/shutdown (no further poll): the input limit and charging
 * current down to the conservative values (never up); topoff and CV as they
 * are (a CV never goes up here: 4150 mV in swelling stays). SBoot programs
 * the charger again at the next boot. fix round 2: as the fallback, from
 * whatever the field holds (a value changed behind this driver included),
 * the bits outside the field still the probe values (CNFG_02 OTG_ILIM the
 * boost's); the read tried up to 3 times; every failure logged; CNFG_09 not
 * while the USB-C firmware owns it (AUTOIBUS clear in the last sample, as
 * the poll). Caller holds m->lock.
 */
static void mx_chg49_unbind(struct mx_ro *m)
{
	struct mx_c49 cons;
	int i, n;

	if (!m->c49_cur_en || m->c49_unsafe)
		return;
	mx_c49_cons(m, &cons);
	for (i = 0; i < ARRAY_SIZE(c49_regs); i++) {
		u8 r = c49_regs[i].reg, mask = c49_regs[i].mask, own = mx_c49_own(m, r);
		u8 probe = m->chg_cfg0[r - CHG_REG_CNFG_FIRST], cap, v = 0, rb;
		const char *why = NULL;

		if (r != MX_C49_REG_CNFG_09 && r != MX_C49_REG_CNFG_02)
			continue;
		if (r == MX_C49_REG_CNFG_09 && m->snap.valid && !(m->snap.dtls0 & DTLS00_AUTOIBUS))
			continue;
		cap = mx_c49_code(&cons, r);
		for (n = 0; n < 3; n++) {	/* a read that failed: nothing written yet */
			why = NULL;
			if (mx_read_u8(m, MX_ADDR_CHG, r, &v))
				why = c49_e_rd2;
			else if ((v ^ probe) & own & ~mask)
				why = "the register holds bits this driver never wrote: not touched";
			else if ((v & mask) > cap)
				why = mx_chg49_set(m, r, mask, cap, &v, &rb);
			if (why != c49_e_rd2 && why != c49_e_rd)
				break;
		}
		if (!why)
			*mx_c49_exp(m, r) = v;
		else
			dev_err(m->dev, "chg-49: %s down to %02x at unbind/shutdown: %s\n",
				c49_regs[i].name, cap, why);
	}
}

static void mx_cancel(void *data)
{
	struct mx_ro *m = data;
	unsigned long flags;

	/* S3: no hub notify queues after this; the queued one is cancelled */
	spin_lock_irqsave(&mx_notify_lock, flags);
	if (mx_notify_target == m)
		mx_notify_target = NULL;
	spin_unlock_irqrestore(&mx_notify_lock, flags);
	mutex_lock(&m->lock);
	m->stopping = true;
	mx_chg_restart_unbind(m);	/* an owed CHG-on: authorized last poll only (r6) */
	mx_chg49_unbind(m);		/* chg-49: down to the conservative values */
	if (m->kick_ws)
		__pm_relax(m->kick_ws);
	mutex_unlock(&m->lock);
	cancel_delayed_work_sync(&m->notify);
	cancel_delayed_work_sync(&m->adc_selftest);
	cancel_delayed_work_sync(&m->selftest);
	cancel_delayed_work_sync(&m->monitor);
	cancel_delayed_work_sync(&m->aicl);
}

/*
 * Shutdown does not release devres, so mx_cancel() would not run: stop the
 * kicks and all works here, through mx_cancel(), which also writes the
 * charger (each write read back):
 * - G-CHG-RESTART (mx_chg_restart_unbind()): CNFG_00 CHG set again when a
 *   restart left it cleared (owed) only if the last poll's kick check let
 *   4.9 charge, with no permanent kick fault and no chg-49 safety stop;
 *   otherwise CHG stays cleared, as 4.9 leaves it (chg-49 fix round 6).
 *   4.9's whole shutdown value (CNFG_00 0x04, the mode bits) is
 *   G-CHG-MODE's, closed: not written.
 * - chg-49 with G-CHG-CURRENT armed (mx_chg49_unbind()): the input limit
 *   (CNFG_09, not while the USB-C firmware owns it) and the charging current
 *   (CNFG_02 CHG_CC, under the shared CHG_CNFG lock) down to the
 *   conservative values, never up; topoff and CV as they are; nothing after a
 *   chg-49 safety stop.
 * With CHG set, the charger watchdog ends charging by itself if the system
 * stays up.
 */
static void mx_shutdown(struct i2c_client *client)
{
	struct mx_ro *m = i2c_get_clientdata(client);

	if (m)
		mx_cancel(m);
}

static int mx_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct power_supply_config cfg = {}, bat_cfg = {};
	struct mx_ro *m;
	u16 designcap, w;
	int ret, raw, i;

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_READ_BYTE_DATA |
				     I2C_FUNC_SMBUS_READ_WORD_DATA))
		return dev_err_probe(dev, -ENODEV, "adapter lacks SMBus reads\n");

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->dev = dev;
	m->fg = client;
	m->adap = client->adapter;
	mutex_init(&m->lock);
	INIT_DELAYED_WORK(&m->monitor, mx_monitor_work);
	INIT_DELAYED_WORK(&m->notify, mx_notify_work);
	INIT_DELAYED_WORK(&m->selftest, mx_selftest_work);
	INIT_DELAYED_WORK(&m->adc_selftest, mx_adc_selftest_work);
	INIT_DELAYED_WORK(&m->aicl, mx_aicl_work);
	i2c_set_clientdata(client, m);
	mx_parse_dt(m);

	if (client->addr != MX_ADDR_FG)
		return dev_err_probe(dev, -EINVAL, "expected FG at 0x%02x\n",
				     MX_ADDR_FG);

	/* Reserve the charger and PMIC addresses; the USB-C address belongs
	 * to the MUIC driver and is only read through the adapter.
	 */
	m->chg = devm_i2c_new_dummy_device(dev, m->adap, MX_ADDR_CHG);
	if (IS_ERR(m->chg))
		return dev_err_probe(dev, PTR_ERR(m->chg), "charger 0x%02x busy\n",
				     MX_ADDR_CHG);
	/*
	 * int13-fix B1: 0x66. With the owner in the DT, its cached ID/REV
	 * (defer only until the owner's first reads; its later probe steps
	 * do not matter here). Without it, the old reservation, so no other
	 * driver gets the address; a busy address is not fatal either.
	 */
	if (crownlte_max77705_pmic_present()) {
		ret = crownlte_max77705_pmic_id(&m->pmic_id, &m->pmic_rev);
		/*
		 * int13-fix r1 (Sol R1-S1): the wait is bounded. The owner
		 * publishes its early errors (allocation, ID read). While it
		 * has published nothing, the driver core ends the wait once
		 * the initcalls are done (no modules) or after
		 * deferred_probe_timeout (modules). That condition is global,
		 * not about the owner (r2, Sol R2-S1): the owner may still
		 * publish later. The battery then registers without the
		 * informational PMIC ID and the monitor takes it as soon as
		 * the owner publishes it (mx_pmic_id_refresh()).
		 */
		if (ret == -EPROBE_DEFER) {
			ret = driver_deferred_probe_check_state(dev);
			if (ret == -EPROBE_DEFER)
				return dev_err_probe(dev, ret,
						     "waiting for the MAX77705 PMIC owner (0x%02x)\n",
						     MX_ADDR_PMIC);
			m->pmic_src = "owner ID unavailable at battery probe";
			m->pmic_id_pending = true;
		} else {
			m->pmic_src = ret ? "owner, ID read failed" : "owner";
		}
		if (ret)
			dev_warn(dev, "PMIC ID not available from the 0x%02x owner (%d): registering without it\n",
				 MX_ADDR_PMIC, ret);
	} else {
		/* i2c-client-check: only-without samsung,crownlte-max77705-pmic */
		m->pmic = devm_i2c_new_dummy_device(dev, m->adap, MX_ADDR_PMIC);
		if (IS_ERR(m->pmic)) {
			dev_warn(dev, "PMIC 0x%02x has another user (%ld) and no owner node: ID not read, continuing\n",
				 MX_ADDR_PMIC, PTR_ERR(m->pmic));
			m->pmic = NULL;
			m->pmic_src = "busy, not read";
		} else {
			ret = mx_read_u8(m, MX_ADDR_PMIC, PMIC_REG_PMICID1, &m->pmic_id) ?:
			      mx_read_u8(m, MX_ADDR_PMIC, PMIC_REG_PMICREV, &m->pmic_rev);
			m->pmic_src = ret ? "reserved, read failed" : "reserved";
			if (ret)
				dev_warn(dev, "PMIC 0x%02x ID read failed (%d): continuing\n",
					 MX_ADDR_PMIC, ret);
		}
	}

	/* SoC ADC thermistors (may defer until the ADC has probed) */
	ret = mx_therm_init(m);
	if (ret)
		return ret;

	ret = mx_fg_word(m, FG_DESIGNCAP, &designcap) ?:
	      mx_fg_word(m, FG_TEMP, &m->temp_first);
	if (ret)
		return dev_err_probe(dev, ret, "MAX77705 fuel gauge does not answer\n");

	ret = mx_snapshot_cfg(m, m->fg_cfg0, m->fg_learn0, m->chg_cfg0);
	if (ret)
		return dev_err_probe(dev, ret, "config snapshot failed\n");
	m->muic_writes_at_probe = exynos9810_max77705_muic_write_count();
	mx_c00_ref_init(m);	/* fix round 3: a boost on at probe */
	mx_chg49_arm(m);

	/* 4.9 probe: capacity_max from DT, dynamic scale if raw > max */
	m->capacity_max = m->cap_max_dt;
	m->initial_update = true;
	m->temp_health = POWER_SUPPLY_HEALTH_GOOD;
	ret = mx_fg_word(m, FG_REPSOC, &w);
	if (ret)
		return ret;
	raw = conv_soc_cp(w) / 10;
	if (raw > m->capacity_max)
		mx_dynamic_scale(m, 100, conv_soc_cp(w));

	mutex_lock(&m->lock);
	{
		struct mx_snap first = {};

		ret = mx_sample(m, &first);
		if (!ret)
			m->snap = first;
	}
	mutex_unlock(&m->lock);
	if (ret)
		return dev_err_probe(dev, ret, "first sample failed\n");

	dev_info(dev,
		 "MAX77705 PMIC id %02x rev %02x (%s); FG DesignCap %04x (DT %04x%s), CONFIG %04x (TEX=%d: temperature %s), fg_resistor %u, capacity max %d min %u type 0x%x; %s\n",
		 m->pmic_id, m->pmic_rev, m->pmic_src, designcap, m->design_cap,
		 designcap == m->design_cap ? ", model present" : ", MISMATCH",
		 m->snap.config, !!(m->snap.config & FG_CONFIG_TEX),
		 (m->snap.config & FG_CONFIG_TEX) ? "is host-written (stale until a host writes it)" :
						    "measured by the gauge",
		 m->fg_resistor, m->capacity_max, m->cap_min, m->cap_calc_type,
		 m->kick_en ? "only write: charger CNFG_06 WDTCLR kick while supervised" :
			      "read-only, no writes");
	dev_info(dev,
		 "first sample: soc %d%% (repsoc %d.%d%%) vcell %dmV inow %dmA temp %d.%dC cable %d status %d chg_dtls %x(%s) cnfg00 %02x\n",
		 m->snap.capacity, m->snap.repsoc_dp / 10, m->snap.repsoc_dp % 10,
		 m->snap.vcell_mv, m->snap.inow_ma, m->snap.temp_dc / 10,
		 abs(m->snap.temp_dc % 10), m->snap.cable, m->snap.status,
		 DTLS01_CHG(m->snap.dtls1), chg_dtls_name(DTLS01_CHG(m->snap.dtls1)),
		 m->snap.cnfg00);
	for (i = 0; i < THERM_NUM; i++) {
		if (!m->therm[i].ch)
			continue;
		dev_info(dev,
			 "SoC ADC thermistor %s: ch%d (%s), %d-point 4.9 table, %u samples per read; first %s raw %d -> " DC_FMT "C\n",
			 mx_therm_dt[i].label, mx_therm_chan(&m->therm[i]),
			 mx_therm_dt[i].chan, m->therm[i].n, m->adc_check_count,
			 m->snap.therm_ok[i] ? "read" : "read FAILED",
			 m->snap.therm_raw[i], DC_ARG(m->snap.therm_dc[i]));
	}
	dev_info(dev, "battery temperature source: %s; ac temperature: %s; FG TEMP is not written\n",
		 m->therm[THERM_BATT].ch ? "SoC ADC battery NTC" : "FG TEMP register",
		 m->therm[THERM_CHG].ch ? "SoC ADC charger NTC (thermal zone \"ac\")" :
					  "none (no \"ac\" thermal zone)");

	cfg.drv_data = m;
	bat_cfg.drv_data = m;
	bat_cfg.attr_grp = mx_bat_groups;
	m->psy_bat = devm_power_supply_register(dev, &mx_bat_desc, &bat_cfg);
	if (IS_ERR(m->psy_bat))
		return dev_err_probe(dev, PTR_ERR(m->psy_bat), "battery psy\n");
	m->psy_ac = devm_power_supply_register(dev, m->therm[THERM_CHG].ch ?
					       &mx_ac_temp_desc : &mx_ac_desc, &cfg);
	if (IS_ERR(m->psy_ac))
		return dev_err_probe(dev, PTR_ERR(m->psy_ac), "ac psy\n");
	m->psy_usb = devm_power_supply_register(dev, &mx_usb_desc, &cfg);
	if (IS_ERR(m->psy_usb))
		return dev_err_probe(dev, PTR_ERR(m->psy_usb), "usb psy\n");
	m->psy_wl = devm_power_supply_register(dev, &mx_wl_desc, &cfg);
	if (IS_ERR(m->psy_wl))
		return dev_err_probe(dev, PTR_ERR(m->psy_wl), "wireless psy\n");

	if (m->kick_en) {
		m->disp_nb.notifier_call = mx_disp_event;
		ret = exynos9810_display_register_notifier(&m->disp_nb);
		if (!ret)
			ret = devm_add_action_or_reset(dev, mx_disp_unhook, m);
		if (ret)
			dev_warn(dev, "charger wdt kick: no display notifier (%d): the 4.9 safety timer counts only with a known screen-off state\n",
				 ret);
		/*
		 * int16 unattended sleep test, trial DTBs only, never the
		 * daily: no wakeup source, so mx_kick_ws() holds nothing and
		 * the system may sleep while charging. The charger watchdog
		 * then ends charging ~80 s into a sleep; the first poll after
		 * the wake kicks again and G-CHG-RESTART (when open) restarts
		 * it. Nothing else changes.
		 */
		if (of_property_read_bool(dev->of_node, "samsung,trial-suspend-on-charger"))
			dev_warn(dev, "charger wdt kick: TRIAL ONLY (samsung,trial-suspend-on-charger): no wakeup hold while charging; a sleep longer than ~80 s ends the charge until the next poll after the wake\n");
		else if (!(m->kick_ws = wakeup_source_register(dev, "max77705-chg-wdt")))
			dev_err(dev, "charger wdt kick: no wakeup source: a suspend longer than ~80 s while charging ends the charge\n");
		else {
			ret = devm_add_action_or_reset(dev, mx_ws_unregister, m);
			if (ret)
				return ret;
		}
	}

	/* devm unwinds in reverse: stop the works before the supplies go */
	ret = devm_add_action_or_reset(dev, mx_cancel, m);
	if (ret)
		return ret;

	if (m->kick_en)
		dev_info(dev,
			 "charger wdt kick enabled: CNFG_06 %02x at probe, every %d ms while 4.9 would charge (off: batt >= 50.0 C until <= 45.0 C, <= 0.0 C until >= 5.0 C, USB NTC >= 80.0 C until <= 75.0 C, swelling >= 41.0 C / <= 5.0 C until 39.0..10.0 C, safety timer; no charger-NTC stop), %d..%d mV, CV <= %d mV, CC <= %d mA; awake while kicking; charger restart (G-CHG-RESTART) %s\n",
			 m->chg_cfg0[CHG_REG_CNFG_06 - CHG_REG_CNFG_FIRST],
			 KICK_PERIOD_MS, KICK_VCELL_MIN_MV, KICK_VCELL_MAX_MV,
			 KICK_CV_MAX_MV, KICK_CC_MAX_MA,
			 m->restart_en ? "OPEN" : "closed");
	/* with the kick, the first poll (and kick) runs right away */
	queue_delayed_work(system_power_efficient_wq, &m->monitor,
			   m->kick_en ? 0 : msecs_to_jiffies(m->poll_chg_ms));

	/* S3: the sensor hub's overheat notify may refresh from now on */
	{
		unsigned long flags;

		spin_lock_irqsave(&mx_notify_lock, flags);
		if (!mx_notify_target) {
			m->notify_next = jiffies;
			mx_notify_target = m;
		}
		spin_unlock_irqrestore(&mx_notify_lock, flags);
	}

	if (m->selftest_ms) {
		u64 now = ktime_to_ms(ktime_get_boottime());
		u64 delay = now < m->selftest_ms ? m->selftest_ms - now : 0;

		dev_info(dev, "battery selftest armed for %u ms after boot\n",
			 m->selftest_ms);
		queue_delayed_work(system_power_efficient_wq, &m->selftest,
				   msecs_to_jiffies(delay));
	}
	if (m->adc_selftest_ms) {
		u64 now = ktime_to_ms(ktime_get_boottime());
		u64 delay = now < m->adc_selftest_ms ? m->adc_selftest_ms - now : 0;

		dev_info(dev, "adc selftest armed for %u ms after boot\n",
			 m->adc_selftest_ms);
		queue_delayed_work(system_power_efficient_wq, &m->adc_selftest,
				   msecs_to_jiffies(delay));
	}
	return 0;
}

static const struct of_device_id mx_of_match[] = {
	{ .compatible = "samsung,exynos9810-max77705-battery-ro" },
	{ }
};
MODULE_DEVICE_TABLE(of, mx_of_match);

static struct i2c_driver mx_driver = {
	.driver = {
		.name = "max77705-ro-battery",
		.of_match_table = mx_of_match,
	},
	.probe = mx_probe,
	.shutdown = mx_shutdown,
};
module_i2c_driver(mx_driver);

MODULE_DESCRIPTION("MAX77705 battery monitor, read-only plus optional charger WDT kick (Exynos9810 Note9)");
MODULE_LICENSE("GPL");
