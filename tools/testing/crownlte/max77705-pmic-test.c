// SPDX-License-Identifier: GPL-2.0
/*
 * Host test of the pure 4.9 maths in drivers/soc/samsung/crownlte-max77705-pmic.c
 * (the HOSTTEST-BEGIN/END region, extracted by max77705-pmic-test.sh into
 * pmic-maths.h) against oracles transcribed from the 4.9 sources:
 *   leds-max77705-rgb.c:63-71   LEDBLNK_ON/OFF
 *   leds-max77705-rgb.c:285-316 max77705_rgb_ramp()
 *   leds-max77705-rgb.c:198-231 max77705_rgb_set_state() brightness
 *   leds-max77705-rgb.c:682-735 store_max77705_rgb_blink() colour maths
 *   sec_haptic.c:48-71          sec_haptic_set_intensity() duty
 *   sec_haptic.c:388-442        haptic_engine_store() parser
 * Deliberate differences checked as such: brightness clamped to 0xff (4.9
 * truncated to u8), negative packet intensities with signed maths (4.9's
 * u32 maths gave a duty above the period).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;

#define BIT(n)		(1U << (n))
#define max(a, b)	({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define min(a, b)	({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a < _b ? _a : _b; })
#define max3(a, b, c)	max(max(a, b), c)

#include "pmic-maths.h"

static int checks, failures;
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; \
	printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

/* ---- 4.9 oracles ---- */

#define LEDBLNK_ON(time)	((time < 100) ? 0 :			\
				(time < 500) ? time/100-1 :		\
				(time < 3250) ? (time-500)/250+4 : 15)

#define LEDBLNK_OFF(time)	((time < 1) ? 0x00 :			\
				(time < 500) ? 0x01 :			\
				(time < 5000) ? time/500 :		\
				(time < 8000) ? (time-5000)/1000+10 :	 \
				(time < 12000) ? (time-8000)/2000+13 : 15)

static u8 o_blnk(unsigned int delay_on, unsigned int delay_off)
{
	int value = (LEDBLNK_ON(delay_on) << 4) | LEDBLNK_OFF(delay_off);

	return (u8)value;
}

static u8 o_ramp(int ramp_up, int ramp_down)
{
	int value;

	if (ramp_up <= 800) {
		ramp_up /= 100;
	} else {
		ramp_up = (ramp_up - 800) * 2 + 800;
		ramp_up /= 100;
	}
	if (ramp_down <= 800) {
		ramp_down /= 100;
	} else {
		ramp_down = (ramp_down - 800) * 2 + 800;
		ramp_down /= 100;
	}
	value = (ramp_down) | (ramp_up << 4);
	return (u8)value;		/* max77705_write_reg(u8) */
}

/* set_state brightness before max77705_write_reg (u8 truncation there) */
static unsigned int o_ratio_br(unsigned int brightness, unsigned int ratio)
{
	if (brightness != 0) {
		brightness = brightness * ratio / 100;
		if (brightness == 0)
			brightness = 1;
	}
	return brightness;
}

static void o_blink_colors(int led_brightness, u8 led_dynamic_current,
			   u8 normal_powermode_current, unsigned int brightness_ratio_r,
			   unsigned int brightness_ratio_g, unsigned int brightness_ratio_b,
			   u8 *r, u8 *g, u8 *b)
{
	u8 led_r_brightness, led_g_brightness, led_b_brightness;
	unsigned int led_total_br = 0, led_max_br = 0;

	led_r_brightness = (led_brightness & 0x00FF0000) >> 16;
	led_g_brightness = (led_brightness & 0x0000FF00) >> 8;
	led_b_brightness = led_brightness & 0x000000FF;
	if (led_r_brightness != 0) {
		led_r_brightness = (led_r_brightness * led_dynamic_current) / 0xFF;
		if (led_r_brightness == 0)
			led_r_brightness = 1;
	}
	if (led_g_brightness != 0) {
		led_g_brightness = (led_g_brightness * led_dynamic_current) / 0xFF;
		if (led_g_brightness == 0)
			led_g_brightness = 1;
	}
	if (led_b_brightness != 0) {
		led_b_brightness = (led_b_brightness * led_dynamic_current) / 0xFF;
		if (led_b_brightness == 0)
			led_b_brightness = 1;
	}
	led_total_br += led_r_brightness * brightness_ratio_r / 100;
	led_total_br += led_g_brightness * brightness_ratio_g / 100;
	led_total_br += led_b_brightness * brightness_ratio_b / 100;
	if (brightness_ratio_r >= brightness_ratio_g &&
		brightness_ratio_r >= brightness_ratio_b) {
		led_max_br = normal_powermode_current * brightness_ratio_r / 100;
	} else if (brightness_ratio_g >= brightness_ratio_r &&
		brightness_ratio_g >= brightness_ratio_b) {
		led_max_br = normal_powermode_current * brightness_ratio_g / 100;
	} else if (brightness_ratio_b >= brightness_ratio_r &&
		brightness_ratio_b >= brightness_ratio_g) {
		led_max_br = normal_powermode_current * brightness_ratio_b / 100;
	}
	if (led_total_br > led_max_br) {
		if (led_r_brightness != 0) {
			led_r_brightness = led_r_brightness * led_max_br / led_total_br;
			if (led_r_brightness == 0)
				led_r_brightness = 1;
		}
		if (led_g_brightness != 0) {
			led_g_brightness = led_g_brightness * led_max_br / led_total_br;
			if (led_g_brightness == 0)
				led_g_brightness = 1;
		}
		if (led_b_brightness != 0) {
			led_b_brightness = led_b_brightness * led_max_br / led_total_br;
			if (led_b_brightness == 0)
				led_b_brightness = 1;
		}
	}
	*r = led_r_brightness;
	*g = led_g_brightness;
	*b = led_b_brightness;
}

/* sec_haptic_set_intensity() duty; 0 = the "duty unchanged, period/2 to the PWM" path */
static int o_duty(u32 period, u32 max_duty, int intensity, u32 *out)
{
	int duty = period >> 1;

	if (intensity < -(10000) || 10000 < intensity)
		return -EINVAL;
	if (intensity == 10000)
		duty = max_duty;
	else if (intensity == -(10000))
		duty = period - max_duty;
	else if (intensity != 0)
		duty += (max_duty - duty) * intensity / 10000;
	*out = duty;
	return 0;
}

struct o_state { struct mx_pac pac[MX_PACKET_MAX]; int packet_size, packet_cnt; bool f_packet_en; };

static void o_engine_store(struct o_state *d, const char *buf)
{
	int i = 0, _data = 0, tmp = 0;

	if (sscanf(buf, "%6d", &_data) != 1)
		return;
	if (_data > MX_PACKET_MAX * MX_PACKET_FIELDS)
		return;
	d->packet_size = _data / MX_PACKET_FIELDS;
	d->packet_cnt = 0;
	d->f_packet_en = true;
	buf = strstr(buf, " ");
	for (i = 0; i < d->packet_size; i++) {
		for (tmp = 0; tmp < MX_PACKET_FIELDS; tmp++) {
			if (buf == NULL) {
				d->f_packet_en = false;
				return;
			}
			if (sscanf(buf++, "%6d", &_data) != 1) {
				d->f_packet_en = false;
				return;
			}
			switch (tmp) {
			case 0: d->pac[i].time = _data; break;
			case 1: d->pac[i].intensity = _data; break;
			case 2: d->pac[i].freq = _data; break;
			case 3: d->pac[i].overdrive = _data; break;
			}
			buf = strstr(buf, " ");
		}
	}
}

/* the driver's haptic_engine_store() around mx_pac_parse() */
static void n_engine_store(struct o_state *d, const char *buf)
{
	int size = 0, ret = mx_pac_parse(buf, d->pac, &size);

	if (ret) {
		d->packet_size = size;
		d->packet_cnt = 0;
		d->f_packet_en = ret > 0;
	}
}

static const u32 periods[7] = { 48828, 65104, 52083, 39062, 43402, 39062, 39062 };
static const u32 duties[7] = { 40527, 54036, 43228, 32421, 36023, 37108, 37108 };

int main(void)
{
	static const unsigned int times[] = { 0, 1, 2, 99, 100, 101, 199, 200, 499, 500, 501,
		749, 750, 1000, 3249, 3250, 3251, 4999, 5000, 5001, 7999, 8000, 9999,
		11999, 12000, 12001, 65535, 99999, 0x7fffffff, 0x80000000u,
		(unsigned int)-1, (unsigned int)-500, (unsigned int)-99999 };
	static const unsigned int ratios[] = { 0, 1, 10, 15, 20, 25, 50, 60, 70, 90, 99,
		100, 150, 550, 820, 1000 };
	static const u32 crown_ratio[][4] = {
		{ 0, 550, 60, 90 }, { 0, 820, 70, 150 }, { 0, 70, 10, 10 },
		{ 0, 90, 15, 25 }, { 0, 100, 100, 100 }, { 0, 20, 20, 20 } };
	static const u8 currents[] = { 0, 1, 5, 10, 20, 0x14, 100, 255 };
	unsigned int i, j, k;
	u32 d6, d9;
	int it;

	/* LEDBLNK: every time code, on and off */
	for (i = 0; i < 20000; i++)
		for (j = 0; j < 2; j++) {
			unsigned int t = j ? i : times[i % (sizeof(times) / sizeof(times[0]))];

			CHECK(((mx_blnk_on(t) << 4) | mx_blnk_off(t)) == o_blnk(t, t),
			      "t=%u", t);
		}
	for (i = 0; i < sizeof(times) / sizeof(times[0]); i++)
		for (j = 0; j < sizeof(times) / sizeof(times[0]); j++)
			CHECK(((mx_blnk_on(times[i]) << 4) | mx_blnk_off(times[j])) ==
			      o_blnk(times[i], times[j]), "on=%u off=%u", times[i], times[j]);
	/* the light HAL's signed "%d" times: a negative is used as unsigned */
	CHECK(mx_blnk_on((unsigned int)-1) == 15 && mx_blnk_off((unsigned int)-1) == 15, "neg");

	/* LEDRMP */
	for (it = 0; it <= 4000; it += 50)
		for (k = 0; k <= 4000; k += 50)
			CHECK(mx_led_ramp_val(it, k) == o_ramp(it, k), "up=%d down=%u", it, k);
	CHECK(mx_led_ramp_val(800, 800) == 0x88 && mx_led_ramp_val(0, 0) == 0, "patterns");

	/* set_state brightness: equal to 4.9 up to 0xff, then the deliberate clamp */
	for (i = 0; i < 70000; i++)
		for (j = 0; j < sizeof(ratios) / sizeof(ratios[0]); j++) {
			unsigned int o = o_ratio_br(i, ratios[j]);
			u8 n = mx_led_ratio_br(i, ratios[j]);

			if (o <= 0xff)
				CHECK(n == o, "br=%u ratio=%u 4.9=%u got=%u", i, ratios[j], o, n);
			else
				CHECK(n == 0xff, "br=%u ratio=%u 4.9=%u (u8 0x%02x) got=%u", i,
				      ratios[j], o, (u8)o, n);
		}
	/* led_r 300 with ratio 50: 4.9 wrote 150 (the ratio before any clamp) */
	CHECK(mx_led_ratio_br(300, 50) == 150, "led_r 300 @50%%");

	/* led_blink colour maths, every colour byte x currents x the crownlte tunings */
	srand(1);
	for (k = 0; k < sizeof(crown_ratio) / sizeof(crown_ratio[0]); k++)
		for (i = 0; i < sizeof(currents); i++)
			for (j = 0; j < 20000; j++) {
				u32 color = j < 256 ? j * 0x010101u : j < 512 ? (j - 256) << 16 :
					(u32)rand() & 0xffffffu;
				u8 normal = currents[(i + j) % sizeof(currents)], c[4], r, g, b;

				mx_led_blink_colors(color, currents[i], normal, crown_ratio[k], c);
				o_blink_colors(color, currents[i], normal, crown_ratio[k][1],
					       crown_ratio[k][2], crown_ratio[k][3], &r, &g, &b);
				CHECK(c[1] == r && c[2] == g && c[3] == b && c[0] == 0,
				      "color=%06x cur=%u normal=%u tune=%u: %u/%u/%u vs %u/%u/%u",
				      color, currents[i], normal, k, c[1], c[2], c[3], r, g, b);
			}

	/* haptic duty: 0..10000 and -10000 as 4.9; other negatives deliberate */
	for (k = 0; k < 7; k++)
		for (it = -10001; it <= 10001; it++) {
			int rn = mx_haptic_duty_calc(periods[k], duties[k], it, &d6);
			int ro = o_duty(periods[k], duties[k], it, &d9);

			CHECK(rn == ro, "ret period=%u it=%d", periods[k], it);
			if (rn)
				continue;
			if (it >= 0 || it == -10000) {
				CHECK(d6 == d9, "period=%u it=%d 4.9=%u got=%u", periods[k], it, d9, d6);
			} else {
				CHECK(d6 >= periods[k] - duties[k] && d6 <= periods[k] / 2,
				      "period=%u it=%d got=%u", periods[k], it, d6);
				/* mirror of the positive side: period - duty(-it), within one ns */
				mx_haptic_duty_calc(periods[k], duties[k], -it, &d9);
				CHECK(d6 + d9 == periods[k] || d6 + d9 + 1 == periods[k] ||
				      d6 + d9 == periods[k] + 1,
				      "mirror period=%u it=%d got=%u+%u", periods[k], it, d6, d9);
			}
		}
	/* the 4.9 wrap this avoids */
	o_duty(48828, 40527, -5000, &d9);
	CHECK(d9 > 48828, "4.9 -5000 duty %u should exceed the period (u32 wrap)", d9);
	mx_haptic_duty_calc(48828, 40527, -5000, &d6);
	CHECK(d6 == 24414 - 8056, "-5000 -> %u", d6);
	mx_haptic_duty_calc(48828, 40527, 0, &d6);
	CHECK(d6 == 24414, "0 -> %u", d6);

	/* haptic_engine parser vs 4.9 */
	{
		static const char *const in[] = {
			"8 100 5000 0 0 200 -10000 1 1",
			"4 30 10000 2000 1",
			"4 30 10000 2000",		/* missing field */
			"4 30 x 2000 1",		/* bad field */
			"",
			"abc",
			"4001 1 1 1 1",		/* too large */
			"4000",			/* 1000 packets, none given */
			"-4 1 2 3 4",		/* negative size */
			"7 1 2 3 4 5 6 7",		/* 1 packet, rest ignored */
			"4 1234567 2 3 4",		/* %6d: 123456, then 7 skipped? */
			"4  1 2 3 4",			/* double space */
			"4 1 2 3 4\n",
			"12 10 9000 0 0 20 0 0 0 30 -9000 3000 1",
			"999999 1",
		};
		struct o_state *a = calloc(1, sizeof(*a)), *b = calloc(1, sizeof(*b));

		for (i = 0; i < sizeof(in) / sizeof(in[0]); i++) {
			/* same prior state: an old sequence */
			memset(a, 0, sizeof(*a));
			a->pac[0].time = 77;
			a->packet_size = 3;
			a->packet_cnt = 2;
			a->f_packet_en = true;
			memcpy(b, a, sizeof(*a));
			o_engine_store(a, in[i]);
			n_engine_store(b, in[i]);
			CHECK(!memcmp(a, b, sizeof(*a)), "input \"%s\": en %d/%d size %d/%d cnt %d/%d",
			      in[i], a->f_packet_en, b->f_packet_en, a->packet_size,
			      b->packet_size, a->packet_cnt, b->packet_cnt);
		}
		free(a);
		free(b);
	}

	printf("max77705-pmic maths: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
