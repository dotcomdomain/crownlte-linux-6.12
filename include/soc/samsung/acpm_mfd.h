#ifndef __ACPM_MFD_H__
#define __ACPM_MFD_H__
#include <linux/types.h>
#include <linux/errno.h>

/* Define shift */
#define SHIFT_BYTE			(8)
#define SHIFT_REG			(0)
#define SHIFT_TYPE			(8)
#define SHIFT_FUNC			(0)
#define SHIFT_DEST			(8)
#define SHIFT_CNT			(8)
#define SHIFT_WRITE_VAL			(8)
#define SHIFT_UPDATE_VAL		(8)
#define SHIFT_UPDATE_MASK		(16)
#define SHIFT_RETURN			(24)
#define SHIFT_BULK_VAL   		SHIFT_BYTE

/* Define mask */
#define MASK_BYTE			(0xFF)
#define MASK_REG			MASK_BYTE
#define MASK_TYPE			(0xF)
#define MASK_FUNC       		MASK_BYTE
#define MASK_DEST			MASK_BYTE
#define MASK_CNT			MASK_BYTE
#define MASK_WRITE_VAL			MASK_BYTE
#define MASK_UPDATE_VAL			MASK_BYTE
#define MASK_UPDATE_MASK		MASK_BYTE
#define MASK_RETURN			MASK_BYTE
#define MASK_BULK_VAL 			MASK_BYTE

/* Command */
#define set_protocol(data, protocol)	        	((data & MASK_##protocol) << SHIFT_##protocol)
#define set_bulk_protocol(data, protocol, n)	        ((data & MASK_##protocol) << (SHIFT_##protocol * (n)))
#define read_protocol(data, protocol)	        	((data >> SHIFT_##protocol) & MASK_##protocol)
#define read_bulk_protocol(data, protocol, n)	        ((data >> (SHIFT_##protocol * (n))) & MASK_##protocol)

#define ACPM_MFD_PREFIX		"ACPM-MFD: "

#ifndef pr_fmt
#define pr_fmt(fmt) fmt
#endif

#ifdef ACPM_MFD_DEBUG
#define ACPM_MFD_PRINT(fmt, ...) printk(ACPM_MFD_PREFIX pr_fmt(fmt), ##__VA_ARGS__)
#else
#define ACPM_MFD_PRINT(fmt, ...)
#endif

enum mfd_func {
        FUNC_READ,
        FUNC_WRITE,
        FUNC_UPDATE,
        FUNC_BULK_READ,
        FUNC_BULK_WRITE,
};

/*
 * S2MPS18 slave "types" carried in cmd[0] bits 11:8. 4.9 passed the dummy
 * I2C client address (s2mps18_core.c I2C_ADDR_TOP/PMIC/RTC/DEBUG).
 */
#define ACPM_MFD_TYPE_TOP		0x0
#define ACPM_MFD_TYPE_PMIC		0x1
#define ACPM_MFD_TYPE_RTC		0x2

/*
 * G3D rail request (4.9 cal-if.c cal_pd_control(), pd index 8): FUNC_UPDATE
 * of "type 3, reg 0x2a" with mask 0xc0. Type 3 is no SPEEDY slave. The APM
 * firmware MFD update handler (sboot copy, APM address 0x5064) intercepts
 * address 0x32a with mask 0xc0 before its generic SPEEDY read-modify-write
 * and calls its G3D rail routine (APM 0x4e4c) with the value:
 *   0xc0: PMU 0x14064678 = 1, wait 0x1406467c bit 0 set (<= 1999 polls),
 *         then S2MPS18 PMIC B6CTRL (0x12a) bits 3:2 = 0b10;
 *   0x00: B6CTRL bits 3:2 = 0b00, PMU 0x14064678 = 0, wait bit 0 clear;
 *   other: nothing.
 * A poll timeout is only logged ("g3d_cnt"): the reply still says success.
 */
#define ACPM_MFD_TYPE_G3D_RAIL		0x3
#define ACPM_MFD_G3D_RAIL_REG		0x2a
#define ACPM_MFD_G3D_RAIL_MASK		0xc0
#define ACPM_MFD_G3D_RAIL_ON		0xc0
#define ACPM_MFD_G3D_RAIL_OFF		0x00

/*
 * Touch IC rails (4.9 s2mps18.c s2m_enable() for the sec_ts consumers
 * tsp_io/tsp_avdd): FUNC_UPDATE type 1 (PMIC), mask 0xc0 = the enable/mode
 * field. The APM firmware treats every update other than 0x32a/0xc0 as a
 * SPEEDY read-modify-write (rd & ~mask) | (val & mask), so only bits 7:6
 * of the register can change; the voltage field (bits 5:0) is never sent.
 *   LDO35 L35CTRL 0x6c, vsel 0x2c (1.8 V): on 0x80 (mode 0b10, 4.9
 *         SEC_OPMODE_MIF) -> 0xac, off 0x00 -> 0x2c
 *   LDO43 L43CTRL 0x74, vsel 0x30 (3.0 V): on 0xc0 (mode 0b11, always on)
 *         -> 0xf0, off 0x00 -> 0x30
 * Before sending, the transport reads the PMIC and also refuses:
 *   - LDO35 on unless 0x6c reads vsel 0x2c with mode 0b00 or 0b10;
 *   - LDO43 on unless 0x6c reads exactly 0xac (LDO35 on) and 0x74 reads
 *     vsel 0x30 with mode 0b00 or 0b11;
 *   - LDO35 off unless 0x74 reads mode 0b00 (LDO43 goes off first);
 *   - the third and later "on" request per rail and boot.
 */
#define ACPM_MFD_TOUCH_RAIL_MASK	0xc0
#define ACPM_MFD_TOUCH_VSEL_MASK	0x3f
#define ACPM_MFD_TOUCH_L35_REG		0x6c
#define ACPM_MFD_TOUCH_L35_VSEL		0x2c
#define ACPM_MFD_TOUCH_L35_ON		0x80
#define ACPM_MFD_TOUCH_L43_REG		0x74
#define ACPM_MFD_TOUCH_L43_VSEL		0x30
#define ACPM_MFD_TOUCH_L43_ON		0xc0
#define ACPM_MFD_TOUCH_RAIL_OFF		0x00
#define ACPM_MFD_TOUCH_MAX_ON		2

/*
 * Codec DCVDD rail (audio stage A3, owner gate G1): Cirrus CS47L93 DCVDD
 * and CPVDD2 = S2MPS18 LDO34 "vdd_codec_1p2" (4.9 DT LDO34 node, min = max
 * 1200000 uV, no regulator-always-on, no regulator-initial-mode).
 * 4.9 s2mps18.c: LDO34 is _LDO(_MIN1) 700000 uV + _LDO(_STEP1) 12500 uV
 * per code, so 1.2 V = vsel 0x28 (bits 5:0); L34CTRL is register 0x6b
 * (s2mps18-private.h S2MPS18_PMIC_REG_L34CTRL); without an initial mode
 * opmode[LDO34] = enable_mask = 0xc0 (s2mps18.c regulator probe), and
 * s2m_enable() / s2m_disable_regmap() send update(0x6b, 0xc0 / 0x00,
 * mask 0xc0). So only bits 7:6 change:
 *   LDO34 L34CTRL 0x6b: on 0xc0 -> 0xe8, off 0x00 -> 0x28
 * The codec I/O and analogue rail (AVDD, DBVDD1, CPVDD1) is LDO33
 * "vdd_pmic_codec_1p8", L33CTRL 0x6a, always-on/boot-on, initial mode 3:
 * 0xec (vsel 0x2c = 700000 + 44 * 25000 uV = 1.8 V, mode 0b11); audio A1
 * read L33 = 0xec and L34 = 0x28 on 6.12. Same FUNC_UPDATE type 1, mask
 * 0xc0 firmware RMW as the touch rails. Before sending, the transport
 * reads 0x6a and 0x6b and refuses unless the 0x6b vsel field is 0x28 and
 * its mode is 0b00 or 0b11; an "on" also needs 0x6a to read exactly 0xec
 * (codec I/O rail up first, as 4.9 madera enables AVDD/DBVDD1 before
 * DCVDD). "On" requests are rate-limited (integration-8, the scheme of the
 * S2 LDO37 rail below): at most ACPM_MFD_CODEC_ON_BURST per
 * ACPM_MFD_CODEC_ON_WINDOW_MS, then -EBUSY with nothing sent for a backoff
 * of 10 s doubling up to 5 min (crownlte_backoff.h); never a per-boot
 * limit (madera runtime-resumes the codec for every use after its 100 ms
 * autosuspend). After sending, it reads 0x6b back and returns -EIO unless
 * the register is exactly vsel | requested mode.
 *
 * Off is always established, not just requested (audio A3 fix round 1):
 *  - an "on" whose request was sent (firmware may have applied it) but
 *    whose reply or read-back failed is followed, under the same lock, by
 *    the off sequence below; the "on" still returns its error;
 *  - every off request (and that recovery) is up to ACPM_MFD_CODEC_OFF_TRIES
 *    rounds of: read 0x6a/0x6b with the vsel/mode check, done if 0x6b
 *    already reads 0x28, else send update(0x6b, 0x00, 0xc0) and read back
 *    0x28. Off rounds never count against the "on" rate limit and never
 *    send anything but value 0x00.
 * If no round confirms 0x6b == 0x28 (or the vsel/mode check fails, so the
 * register is not what the policy expects and nothing is sent), the rail
 * state is latched "unconfirmed" for the boot: every later "on" is refused,
 * off requests keep trying, and exynos_acpm_mfd_codec_rail_unsafe()
 * returns true so the caller can end the trial (A3: watchdog final stop).
 *
 * Off-to-on interval (audio A3 fix round 2): the transport records the
 * time of every confirmed off (including the recovery off after a failed
 * "on", which the regulator core never sees) and makes the next "on"
 * wait, under the same mutex, until ACPM_MFD_CODEC_OFF_ON_US have passed
 * (4.9 madera_dcvdd_notify(): 20 ms after DCVDD off). The regulator
 * core's off_on_delay stays as a second, independent guard.
 */
#define ACPM_MFD_CODEC_RAIL_MASK	0xc0
#define ACPM_MFD_CODEC_VSEL_MASK	0x3f
#define ACPM_MFD_CODEC_L33_REG		0x6a
#define ACPM_MFD_CODEC_L33_ON		0xec
#define ACPM_MFD_CODEC_L34_REG		0x6b
#define ACPM_MFD_CODEC_L34_VSEL		0x28
#define ACPM_MFD_CODEC_L34_ON		0xc0
#define ACPM_MFD_CODEC_RAIL_OFF		0x00
/*
 * "On" rate limit (integration-8; replaces the A3 limit of 4 per boot, the
 * owner's daily-driver rule: no limit may end a function for the rest of
 * the boot). The A3 trial boot needs 3 (madera probe: power-on reset + ID,
 * then a runtime resume while it registers its children, seen on hardware
 * 2026-11-14; the A3 self-test resume). With madera's 100 ms autosuspend
 * every use after a pause is one "on", so the burst leaves room for normal
 * use and only stops a runaway resume/suspend loop (at most one LDO34
 * cycle per second on average). Each on keeps the precheck, read-back,
 * off-to-on interval and the verified off; offs never count.
 */
#define ACPM_MFD_CODEC_ON_BURST		60
#define ACPM_MFD_CODEC_ON_WINDOW_MS	60000
#define ACPM_MFD_CODEC_ON_BACKOFF_MS	10000
#define ACPM_MFD_CODEC_ON_BACKOFF_MAX_MS	300000
#define ACPM_MFD_CODEC_OFF_TRIES	3
#define ACPM_MFD_CODEC_OFF_ON_US	20000

/*
 * BCM47752 sensor hub I/O rail "vdd_mcu_1p8" (4.9 ssp_dev.c, switched by
 * lhd through /sys/class/sec/sensorhub/mcu_power, ssp_sysfs.c): S2MPS18
 * LDO37, L37CTRL 0x6e, vsel 0x2c (1.8 V, 4.9 DT min = max = 1800000 uV).
 * 4.9 DT regulator-initial-mode = <3> is SEC_OPMODE_ON in the s2mps18.h
 * enum (OFF 0, SUSPEND 1, LOWPOWER 2, ON 3) that s2mps18.c uses;
 * s2mps18_of_map_mode(3) = 0x3, s2m_set_mode() stores 0x3 << 6, and
 * s2m_enable() writes it with mask 0xc0. The same mapping gives the
 * hardware-proven touch LDO43 value 0xc0 (initial-mode 3) above.
 *   LDO37 L37CTRL 0x6e: on 0xc0 (mode 0b11) -> 0xec, off 0x00 -> 0x2c
 * 0x2c is the state the boot firmware leaves under 6.12 (PMIC dump of the
 * wifi-adb2 run). Same FUNC_UPDATE type 1, mask 0xc0 firmware RMW as the
 * touch rails, so only bits 7:6 can change. Before sending, the transport
 * reads 0x6e and refuses unless the vsel field is 0x2c and the mode is 0b00
 * or 0b11. "On" requests are rate-limited (R13 F4): at most
 * ACPM_MFD_SHUB_ON_BURST per ACPM_MFD_SHUB_ON_WINDOW_MS, then a backoff of
 * 30 s doubling up to 5 min (crownlte_backoff.h); never a per-boot limit.
 * After sending, it reads 0x6e back and returns -EIO unless the register
 * is exactly vsel | requested mode.
 */
#define ACPM_MFD_SHUB_RAIL_MASK		0xc0
#define ACPM_MFD_SHUB_VSEL_MASK		0x3f
#define ACPM_MFD_SHUB_L37_REG		0x6e
#define ACPM_MFD_SHUB_L37_VSEL		0x2c
#define ACPM_MFD_SHUB_L37_ON		0xc0
#define ACPM_MFD_SHUB_RAIL_OFF		0x00
#define ACPM_MFD_SHUB_ON_BURST		4
#define ACPM_MFD_SHUB_ON_WINDOW_MS	60000
#define ACPM_MFD_SHUB_ON_BACKOFF_MS	30000
#define ACPM_MFD_SHUB_ON_BACKOFF_MAX_MS	300000

/*
 * microSD card rails, owner gate G-SD (crownlte hw3, hardware-3.md). 4.9:
 * dw_mmc gets "vmmc" and "vqmmc" by regulator name (regulator_dev_lookup()
 * falls back to regulator_lookup_by_name()): S2MPS18 LDO31 "vmmc" 2.8 V
 * (min = max) and LDO2 "vqmmc" 1.7-3.3 V; s2mps18.c LDO_DESC: vsel_reg =
 * enable_reg = L31CTRL 0x68 / L2CTRL1 0x4A, vsel 1.8 V + 25 mV steps (bits
 * 5:0), enable bits 7:6 = 0b11 (opmode = enable_mask, no initial-mode).
 *   LDO31 0x68: vsel 0x28 (2.8 V); on 0xc0 -> 0xe8, off 0x00 -> 0x28
 *   LDO2  0x4A: vsel 0x3c (3.3 V) or 0x00 (1.8 V, UHS signalling);
 *               on 0xc0 / off 0x00 (mask 0xc0); vsel 0x3c <-> 0x00 (mask 0x3f)
 * Same FUNC_UPDATE, read-check before and exact read-back after as the
 * other rails; "on" requests rate-limited (burst, then backoff, never a
 * per-boot end). Allowed only with policy @sd_rails (DT
 * samsung,sd-rail-update on the S2MPS18 node = gate G-SD, absent in hw3).
 * Every change is reversible by the opposite request.
 */
#define ACPM_MFD_SD_RAIL_MASK		0xc0
#define ACPM_MFD_SD_VSEL_MASK		0x3f
#define ACPM_MFD_SD_RAIL_ON		0xc0
#define ACPM_MFD_SD_RAIL_OFF		0x00
#define ACPM_MFD_SD_L31_REG		0x68
#define ACPM_MFD_SD_L31_VSEL		0x28	/* 2.8 V */
#define ACPM_MFD_SD_L2_REG		0x4a
#define ACPM_MFD_SD_L2_VSEL_3V3		0x3c	/* 3.3 V */
#define ACPM_MFD_SD_L2_VSEL_1V8		0x00	/* 1.8 V */
#define ACPM_MFD_SD_ON_BURST		20
#define ACPM_MFD_SD_ON_WINDOW_MS	60000
#define ACPM_MFD_SD_ON_BACKOFF_MS	10000
#define ACPM_MFD_SD_ON_BACKOFF_MAX_MS	300000

/*
 * Write policy of the ACPM PMIC transport. Until a policy is sealed every
 * write/bulk-write/update request is refused with -EPERM. A sealed policy
 * can only open registers 0..31 of the RTC slave (type 2); writes to TOP,
 * PMIC (regulators, IRQ masks, power control) and any other type are always
 * refused. A write to @update_reg must not set any bit in @update_forbidden.
 * FUNC_UPDATE is refused, except, if @g3d_rail is set, the two exact G3D
 * rail requests above (type 3, reg 0x2a, mask 0xc0, value 0xc0 or 0x00),
 * if @touch_rails is set, the four exact touch rail requests above
 * with their read-back preconditions, if @codec_rail is set, the two
 * exact LDO34 requests above (reg 0x6b, mask 0xc0, value 0xc0 or 0x00)
 * with their read-back pre- and postconditions, and, if @shub_rail is
 * set, the two exact LDO37 requests above (reg 0x6e, mask 0xc0, value
 * 0xc0 or 0x00) with their read-back pre- and postconditions. FUNC_WRITE/FUNC_BULK_WRITE
 * to the PMIC stay refused in every case. The policy can be sealed once
 * per boot.
 */
struct acpm_mfd_write_policy {
	u32 rtc_reg_mask;
	u8 update_reg;
	u8 update_forbidden;
	bool g3d_rail;
	bool touch_rails;
	bool codec_rail;
	bool shub_rail;
	/*
	 * crownlte sleep-1, OWNER GATE S-RTC (Documentation/crownlte/
	 * sleep-1.md section 7). update_exact: every write of update_reg must
	 * be exactly update_base plus strobes from update_strobes (the WAKE
	 * bit and every other static bit stay as read at probe). irq_masks:
	 * the S2MPS18 interrupt-mask writes of acpm_mfd_irq_mask_write_ok()
	 * (exact register/value pairs, single-register writes only).
	 */
	bool update_exact;
	u8 update_base;
	u8 update_strobes;
	bool irq_masks;
	bool sd_rails;		/* hw-3 gate G-SD, see above */
	bool nfc_rail;		/* hw-5 gate G-NFC-PWR, see below */
};

/*
 * hw5 NFC rail (gate G-NFC-PWR): S2MPS18 LDO38 "VDD_NFC_1P8", L38CTRL 0x6F
 * (4.9 s2mps18.c LDO_DESC _REG(_L38CTRL): vsel_reg = enable_reg, 0.7 V +
 * 25 mV steps, 0x2c = 1.8 V; enable bits 7:6). 4.9 sec_nfc enabled it at
 * probe (DT sec-nfc,ldo_control, "VDD_NFC_1P8") with the regulator's DT
 * regulator-initial-mode <2> = SEC_OPMODE_MIF, which s2m_set_mode() turned
 * into the enable value 0b10 << 6 (on while PWREN_MIF): L38CTRL 0x2c ->
 * 0xac. 4.9 never disabled it (the HRM sensor uses it as its I2C pull-up).
 * One exact request, read-checked and read back like the other rails:
 *   on  mask 0xc0 value 0x80, only from mode 0b00 with vsel 0x2c.
 * There is no "off" request (hw5 r1 S6): the rail is shared (HRM I2C
 * pull-up) and stays on once on, as in 4.9.
 * Allowed only with policy @nfc_rail (DT samsung,nfc-rail-update on the
 * S2MPS18 node = gate G-NFC-PWR, absent in hw5). "On" requests are rate
 * limited (burst, then backoff).
 */
#define ACPM_MFD_NFC_L38_REG		0x6f
#define ACPM_MFD_NFC_RAIL_MASK		0xc0
#define ACPM_MFD_NFC_RAIL_ON		0x80
#define ACPM_MFD_NFC_RAIL_OFF		0x00	/* the only mode "on" starts from */
#define ACPM_MFD_NFC_VSEL_MASK		0x3f
#define ACPM_MFD_NFC_L38_VSEL		0x2c	/* 1.8 V */
#define ACPM_MFD_NFC_ON_BURST		4
#define ACPM_MFD_NFC_ON_WINDOW_MS	60000
#define ACPM_MFD_NFC_ON_BACKOFF_MS	10000
#define ACPM_MFD_NFC_ON_BACKOFF_MAX_MS	300000

/*
 * S2MPS18 interrupt masks (4.9 s2mps18_irq.c), 1 = masked:
 *   TOP  0x02 INTSRC_MASK  0xff all sources masked, 0xfe PMIC source
 *                          unmasked (the 4.9 value after s2mps18_irq_init)
 *   PMIC 0x08 INT2M        0xff all masked, 0xfb only RTCA0 (alarm 0)
 *   PMIC 0x07, 0x09..0x0d  INT1M, INT3M..INT7M: 0xff only
 * No other TOP or PMIC register is ever allowed by this list.
 */
#define ACPM_MFD_S2MPS18_INTSRC_MASK	0x02
#define ACPM_MFD_S2MPS18_INTSRC_PMIC	0x01
#define ACPM_MFD_S2MPS18_INT1M		0x07
#define ACPM_MFD_S2MPS18_INT2M		0x08
#define ACPM_MFD_S2MPS18_INT7M		0x0d
#define ACPM_MFD_S2MPS18_INT2_RTCA0	0x04

static inline bool acpm_mfd_irq_mask_write_ok(u16 type, u8 reg, u8 val)
{
	if (type == ACPM_MFD_TYPE_TOP && reg == ACPM_MFD_S2MPS18_INTSRC_MASK)
		return val == 0xff ||
		       val == (u8)~ACPM_MFD_S2MPS18_INTSRC_PMIC;
	if (type != ACPM_MFD_TYPE_PMIC || reg < ACPM_MFD_S2MPS18_INT1M ||
	    reg > ACPM_MFD_S2MPS18_INT7M)
		return false;
	if (reg == ACPM_MFD_S2MPS18_INT2M)
		return val == 0xff || val == (u8)~ACPM_MFD_S2MPS18_INT2_RTCA0;
	return val == 0xff;
}

#include <soc/samsung/acpm_mfd_rail.h>

#ifdef CONFIG_EXYNOS_ACPM
bool exynos_acpm_mfd_is_ready(void);
int exynos_acpm_mfd_seal_write_policy(const struct acpm_mfd_write_policy *policy);
int exynos_acpm_mfd_touch_rails_policy(void);
int exynos_acpm_mfd_codec_rail_policy(void);
unsigned int exynos_acpm_mfd_codec_rail_on_count(void);
bool exynos_acpm_mfd_codec_rail_unsafe(void);
void exynos_acpm_mfd_codec_rail_close(void);
int exynos_acpm_mfd_shub_rail_policy(void);
int exynos_acpm_mfd_sd_rails_policy(void);
int exynos_acpm_mfd_nfc_rail_policy(void);
ssize_t exynos_acpm_mfd_rail_stats(char *buf);
/*
 * integration-8 r2 (Sol R1-S1): exynos_acpm_update_reg() plus what happened
 * to the request (acpm_mfd_rail.h); the LDO34/LDO37 callers decide on *out,
 * never on the errno alone (-EBUSY is both the backoff and a transport
 * failure). *out is always set.
 */
int exynos_acpm_mfd_rail_update(u16 type, u8 reg, u8 value, u8 mask,
				enum acpm_mfd_rail_outcome *out);
extern int exynos_acpm_read_reg(u16 type, u8 reg, u8 *dest);
extern int exynos_acpm_bulk_read(u16 type, u8 reg, int count, u8 *buf);
extern int exynos_acpm_write_reg(u16 type, u8 reg, u8 value);
extern int exynos_acpm_bulk_write(u16 type, u8 reg, int count, u8 *buf);
extern int exynos_acpm_update_reg(u16 type, u8 reg, u8 value, u8 mask);
#else
static inline bool exynos_acpm_mfd_is_ready(void) { return false; }
static inline int
exynos_acpm_mfd_seal_write_policy(const struct acpm_mfd_write_policy *policy)
{
	return -ENODEV;
}
static inline int exynos_acpm_mfd_touch_rails_policy(void)
{
	return -ENODEV;
}
static inline int exynos_acpm_mfd_codec_rail_policy(void)
{
	return -ENODEV;
}
static inline unsigned int exynos_acpm_mfd_codec_rail_on_count(void)
{
	return 0;
}
static inline bool exynos_acpm_mfd_codec_rail_unsafe(void)
{
	return false;
}
static inline void exynos_acpm_mfd_codec_rail_close(void)
{
}
static inline int exynos_acpm_mfd_sd_rails_policy(void)
{
	return -ENODEV;
}
static inline int exynos_acpm_mfd_nfc_rail_policy(void)
{
	return -ENODEV;
}
static inline int exynos_acpm_mfd_shub_rail_policy(void)
{
	return -ENODEV;
}
static inline ssize_t exynos_acpm_mfd_rail_stats(char *buf)
{
	return -ENODEV;
}
static inline int exynos_acpm_mfd_rail_update(u16 type, u8 reg, u8 value, u8 mask,
					      enum acpm_mfd_rail_outcome *out)
{
	*out = ACPM_MFD_RAIL_REFUSED;
	return -ENODEV;
}
static inline int exynos_acpm_read_reg(u16 type, u8 reg, u8 *dest)
{
	return -ENODEV;
}
static inline int exynos_acpm_bulk_read(u16 type, u8 reg, int count, u8 *buf)
{
	return -ENODEV;
}
static inline int exynos_acpm_write_reg(u16 type, u8 reg, u8 value)
{
	return -ENODEV;
}
static inline int exynos_acpm_bulk_write(u16 type, u8 reg, int count, u8 *buf)
{
	return -ENODEV;
}
static inline int exynos_acpm_update_reg(u16 type, u8 reg, u8 value, u8 mask)
{
	return -ENODEV;
}
#endif
#endif /* __ACPM_MFD_H__ */
