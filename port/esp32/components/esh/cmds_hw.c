/*
 * esh - hardware commands, on what espux has on the platform (I2C and
 * PWM where UX_HAVE_I2C and UX_HAVE_PWM, SPI where UX_HAVE_SPI, the ADC
 * everywhere):
 *
 *   i2c pins sda scl [hz] | scan | read addr n [byte...] | write addr byte...
 *   spi pins mosi miso sck | xfer cs [-f hz] [-m mode] byte...
 *   adc read pin | mv pin
 *   pwm pin freq duty[%|us] | pwm pin off | pwm pin
 *   pwm fade [-q] pin ms duty[%|us]
 *   rtc [-s | -w]                 DS1307 / DS3231 clock on the I2C bus
 *   clcd i2c|gpio|595 ... | print x y text | clear | cursor | light |
 *        glyph | close         HD44780 character LCD
 *
 * Bytes read are printed in hex on one line ("0x12 0x34"), which "set --
 * $(...)" splits and arithmetic reads back. All of them go through espux
 * (espux_hw.h, espux_spi.h), shared with ebasic, which refuses the pins
 * the board uses and lets several shells use them at once.
 */
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "espux_hw.h"
#include "espux_spi.h"
#include "espux_rtc.h"
#include "espux_hd44780.h"
#include "espux_sys.h"
#include <time.h>
#include "esh.h"
#include "esh_priv.h"
#include "sh_port.h"

#define MAX_BYTES 64

#if UX_HAVE_I2C || UX_HAVE_SPI

/* argv[i..argc-1] as bytes into buf, their number, -1 on error */
static int get_bytes(struct esh_ctx *c, const char *cmd, int argc, char **argv, int i, uint8_t *buf)
{
	esh_int v;
	int n = 0;

	for (; i < argc; i++) {
		if (n == MAX_BYTES) {
			esh_eprintf(c, "%s: %d bytes at most\n", cmd, MAX_BYTES);
			return -1;
		}
		if (esh_arg_int(c, argv[i], &v))
			return -1;
		if (v < 0 || v > 255) {
			esh_eprintf(c, "%s: not a byte: %s\n", cmd, argv[i]);
			return -1;
		}
		buf[n++] = v;
	}
	return n;
}

static void put_bytes(struct esh_ctx *c, const uint8_t *buf, int n)
{
	int i;

	for (i = 0; i < n; i++)
		esh_printf(c, "%s0x%02x", i ? " " : "", buf[i]);
	esh_puts(c, "\n");
}

#endif

static int pin_arg(struct esh_ctx *c, const char *s, int *pin)
{
	esh_int v;

	if (esh_arg_int(c, s, &v))
		return -1;
	if (!ux_pin_ok(v)) {
		esh_eprintf(c, "invalid or reserved pin %s\n", s);
		return -1;
	}
	*pin = v;
	return 0;
}

/* ---- I2C ---- */

/* the bus, set up with the default pins the first time */
#if UX_HAVE_I2C
static int i2c_ready(struct esh_ctx *c)
{
	int sda, scl;
	long hz;

	if (ux_i2c_info(&sda, &scl, &hz))
		return 0;
	if (CONFIG_ESH_I2C_SDA < 0 || CONFIG_ESH_I2C_SCL < 0) {
		esh_eprintf(c, "i2c: no pins, see \"i2c pins sda scl\"\n");
		return -1;
	}
	if (ux_i2c_open(CONFIG_ESH_I2C_SDA, CONFIG_ESH_I2C_SCL, 100000) != UX_OK) {
		esh_eprintf(c, "i2c: cannot use pins %d and %d\n", CONFIG_ESH_I2C_SDA, CONFIG_ESH_I2C_SCL);
		return -1;
	}
	return 0;
}

static int i2c_addr(struct esh_ctx *c, const char *s, int *addr)
{
	esh_int v;

	if (esh_arg_int(c, s, &v))
		return -1;
	if (v < 0 || v > 0x7f) {
		esh_eprintf(c, "i2c: address 0 to 0x7f: %s\n", s);
		return -1;
	}
	*addr = v;
	return 0;
}

static int i2c_c_pins(struct esh_ctx *c, int argc, char **argv)
{
	int sda, scl;
	esh_int hz = 100000;

	if (argc < 3 || argc > 4)
		return esh_usage(c, "i2c");
	if (pin_arg(c, argv[1], &sda) || pin_arg(c, argv[2], &scl) ||
	    (argc == 4 && esh_arg_int(c, argv[3], &hz)))
		return 1;
	if (hz < 1000 || hz > 1000000) {
		esh_eprintf(c, "i2c: speed 1000 to 1000000 Hz\n");
		return 1;
	}
	if (ux_i2c_open(sda, scl, hz) != UX_OK) {
		esh_eprintf(c, "i2c: cannot use pins %d and %d\n", sda, scl);
		return 1;
	}
	return 0;
}

static int i2c_c_scan(struct esh_ctx *c, int argc, char **argv)
{
	int a, found = 0;

	if (argc != 1)
		return esh_usage(c, "i2c");
	if (i2c_ready(c))
		return 1;
	for (a = 0x08; a < 0x78 && !esh_break(c); a++) {
		if (ux_i2c_probe(a) == UX_OK) {
			esh_printf(c, "%s0x%02x", found ? " " : "", a);
			found++;
		}
	}
	if (found)
		esh_puts(c, "\n");
	return !found;
}

/* a transfer with the device at addr: writes wn bytes, then reads rn */
static int i2c_xfer(struct esh_ctx *c, int addr, const uint8_t *w, int wn, uint8_t *r, int rn)
{
	if (i2c_ready(c))
		return -1;
	if (ux_i2c_xfer(addr, w, wn, r, rn) != UX_OK) {
		esh_eprintf(c, "i2c: no answer from 0x%02x\n", addr);
		return -1;
	}
	return 0;
}

static int i2c_c_read(struct esh_ctx *c, int argc, char **argv)
{
	uint8_t w[MAX_BYTES], r[MAX_BYTES];
	int addr, wn, e;
	esh_int n;

	if (argc < 3)
		return esh_usage(c, "i2c");
	if (i2c_addr(c, argv[1], &addr) || esh_arg_int(c, argv[2], &n))
		return 1;
	if (n < 1 || n > MAX_BYTES) {
		esh_eprintf(c, "i2c: 1 to %d bytes\n", MAX_BYTES);
		return 1;
	}
	wn = get_bytes(c, "i2c", argc, argv, 3, w);
	if (wn < 0)
		return 1;
	e = i2c_xfer(c, addr, w, wn, r, n);
	if (e)
		return 1;
	put_bytes(c, r, n);
	return 0;
}

static int i2c_c_write(struct esh_ctx *c, int argc, char **argv)
{
	uint8_t w[MAX_BYTES];
	int addr, wn, e;

	if (argc < 3)
		return esh_usage(c, "i2c");
	if (i2c_addr(c, argv[1], &addr))
		return 1;
	wn = get_bytes(c, "i2c", argc, argv, 2, w);
	if (wn < 0)
		return 1;
	e = i2c_xfer(c, addr, w, wn, NULL, 0);
	return e ? 1 : 0;
}

static const struct esh_subcmd i2c_sub[] = {
	{ "pins",  i2c_c_pins,  "pins sda scl [hz] - the bus pins (internal pull-ups) and speed" },
	{ "scan",  i2c_c_scan,  "scan - the addresses of the devices which answer" },
	{ "read",  i2c_c_read,  "read addr n [byte...] - writes the bytes (e.g. a register) then reads n" },
	{ "write", i2c_c_write, "write addr byte... - writes bytes" },
};

static int c_i2c(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

/* ---- SPI, espux's bus (shared with the display and the SD card) ---- */

#endif

#if UX_HAVE_SPI
static int spi_c_pins(struct esh_ctx *c, int argc, char **argv)
{
	struct ux_spi_cfg bc;
	int r;

	if (argc != 4)
		return esh_usage(c, "spi");
	if (pin_arg(c, argv[1], &bc.mosi) || pin_arg(c, argv[2], &bc.miso) ||
	    pin_arg(c, argv[3], &bc.sck))
		return 1;
	r = ux_spi_bus(&bc);
	if (r == UX_EBUSY) {
		esh_eprintf(c, "spi: the bus is already set up on other pins (e.g. for the SD card)\n");
		return 1;
	}
	return r < 0;
}

static int spi_c_xfer(struct esh_ctx *c, int argc, char **argv)
{
	uint8_t tx[MAX_BYTES] __attribute__((aligned(4)));
	uint8_t rx[MAX_BYTES] __attribute__((aligned(4)));
	struct esh_getopt g = ESH_GETOPT_INIT;
	long hz = 1000000;
	int n, cs, mode = 0, o;
	ux_err_t e;
	esh_int v;

	if (argc < 3)
		return esh_usage(c, "spi");
	if (esh_arg_int(c, argv[1], &v))
		return 1;
	if (v >= 0 && (v > 63 || !ux_pin_out_ok(v))) {
		esh_eprintf(c, "spi: invalid chip select %s (-1: none)\n", argv[1]);
		return 1;
	}
	cs = v < 0 ? -1 : v;
	/* the options after the chip select */
	g.ind = 2;
	while ((o = esh_getopt(c, &g, argc, argv, "f:m:")) != -1) {
		if (o == '?')
			return esh_usage(c, "spi");
		if (esh_arg_int(c, g.arg, &v))
			return 1;
		if (o == 'f' && v >= 1000 && v <= 80000000)
			hz = v;
		else if (o == 'm' && v >= 0 && v <= 3)
			mode = v;
		else
			return esh_usage(c, "spi");
	}
	n = get_bytes(c, "spi", argc, argv, g.ind, tx);
	if (n <= 0)
		return n ? 1 : esh_usage(c, "spi");
	e = ux_spi_xfer(cs, hz, mode, tx, rx, n);
	if (e == UX_EBUSY) {
		esh_eprintf(c, "spi: no bus, see \"spi pins mosi miso sck\"\n");
		return 1;
	}
	if (e != UX_OK) {
		esh_eprintf(c, "spi: transfer failed\n");
		return 1;
	}
	put_bytes(c, rx, n);
	return 0;
}

static const struct esh_subcmd spi_sub[] = {
	{ "pins", spi_c_pins, "pins mosi miso sck - sets the bus up, unless already done" },
	{ "xfer", spi_c_xfer, "xfer cs [-f hz] [-m mode] byte... - sends bytes, prints those received" },
};

static int c_spi(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

#endif

/* ---- ADC (one-shot reads, 0 to about 3.1 V) ---- */

/* the reading of pin, raw or in millivolts; -1 on error, reported */
static int adc_get(struct esh_ctx *c, const char *arg, int mv)
{
	ux_err_t e;
	int pin, v;

	if (pin_arg(c, arg, &pin))
		return -1;
	e = mv ? ux_adc(pin, &v) : ux_adc_raw(pin, &v);
	if (e == UX_EINVAL) {
		esh_eprintf(c, "adc: pin %d has no ADC\n", pin);
		return -1;
	}
	if (e != UX_OK) {
		/* on the ESP32, Wi-Fi uses ADC2 */
		esh_eprintf(c, "adc: cannot read pin %d (on the ESP32, ADC2 is busy with Wi-Fi)\n", pin);
		return -1;
	}
	return v;
}

/* "adc range": a pin's raw readings mapped to min..max, 0 giving min and
 * the full scale max, rising or falling (an NTC: the higher the
 * temperature, the lower the reading). For every shell, until a restart.
 */
#if UX_ESP8266
#define ADC_FULL 1023
#else
#define ADC_FULL 4095
#endif
#define ADC_RANGES 8

static struct { int pin, min, max; } adc_ranges[ADC_RANGES];
static int adc_nranges;

/* raw mapped to pin's range, rounded to the nearest either way */
static int adc_map(int pin, int raw)
{
	long long n;
	int i;

	for (i = 0; i < adc_nranges && adc_ranges[i].pin != pin; i++)
		;
	if (i == adc_nranges)
		return raw;
	n = (long long)(adc_ranges[i].max - adc_ranges[i].min) * raw;
	n = n >= 0 ? (n + ADC_FULL / 2) / ADC_FULL : -((-n + ADC_FULL / 2) / ADC_FULL);
	return adc_ranges[i].min + (int)n;
}

static int adc_c_read(struct esh_ctx *c, int argc, char **argv)
{
	int v, pin;

	if (argc != 2)
		return esh_usage(c, "adc");
	v = adc_get(c, argv[1], 0);
	if (v < 0 || pin_arg(c, argv[1], &pin))
		return 1;
	esh_printf(c, "%d\n", adc_map(pin, v));
	return 0;
}

/* adc range [pin min max | reset [pin]]: alone, the ranges set */
static int adc_c_range(struct esh_ctx *c, int argc, char **argv)
{
	esh_int lo, hi;
	int pin = -1, i;

	if (argc == 1) {
		for (i = 0; i < adc_nranges; i++)
			esh_printf(c, "%d %d %d\n", adc_ranges[i].pin, adc_ranges[i].min, adc_ranges[i].max);
		if (!adc_nranges)
			esh_printf(c, "none: raw readings, 0 to %d\n", ADC_FULL);
		return 0;
	}
	if (!strcmp(argv[1], "reset")) {
		if (argc > 3 || (argc == 3 && pin_arg(c, argv[2], &pin)))
			return argc > 3 ? esh_usage(c, "adc") : 1;
		for (i = 0; i < adc_nranges; )
			if (pin < 0 || adc_ranges[i].pin == pin)
				adc_ranges[i] = adc_ranges[--adc_nranges];
			else
				i++;
		return 0;
	}
	if (argc != 4)
		return esh_usage(c, "adc");
	if (pin_arg(c, argv[1], &pin) || esh_arg_int(c, argv[2], &lo) || esh_arg_int(c, argv[3], &hi))
		return 1;
	if (lo < -1000000 || lo > 1000000 || hi < -1000000 || hi > 1000000) {
		esh_eprintf(c, "adc: min and max from -1000000 to 1000000\n");
		return 1;
	}
	for (i = 0; i < adc_nranges && adc_ranges[i].pin != pin; i++)
		;
	if (i == ADC_RANGES) {
		esh_eprintf(c, "adc: %d pins have a range already\n", ADC_RANGES);
		return 1;
	}
	if (i == adc_nranges)
		adc_nranges++;
	adc_ranges[i].pin = pin;
	adc_ranges[i].min = lo;
	adc_ranges[i].max = hi;
	return 0;
}

static int adc_c_mv(struct esh_ctx *c, int argc, char **argv)
{
	int v;

	if (argc != 2)
		return esh_usage(c, "adc");
	v = adc_get(c, argv[1], 1);
	if (v < 0)
		return 1;
	esh_printf(c, "%d\n", v);
	return 0;
}

static const struct esh_subcmd adc_sub[] = {
	{ "read", adc_c_read, "read pin - raw value (0 to 4095 on the ESP32), or in its range" },
	{ "range", adc_c_range, "range [pin min max | reset [pin]] - read's values for 0 and full scale" },
	{ "mv",   adc_c_mv,   "mv pin - millivolts, calibrated when the chip allows (0 to about 3100)" },
};

static int c_adc(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

/* ---- PWM, and fades in the background ---- */

#if UX_HAVE_PWM
#include "espux_rtos.h"
#include "espux_sys.h"

#define PWM_PINS 8
#define FADE_MS  20             /* between two steps of a fade */

/* no fades on the Wio: its ux_pwm() restarts the timer at each call
 * and blocks, and FreeRTOS's timer task has 80 words of stack there
 */
#ifdef __SAMD51__
#define PWM_FADE 0
#else
#define PWM_FADE 1
#endif

/* the pins set by "pwm", and their fades, stepped by a FreeRTOS timer
 * so that a script goes on meanwhile
 */
static struct pwm_pin {
	int pin;                /* -1: free */
	unsigned long freq;
	float duty;             /* now, % */
	float from, to;         /* the fade, % */
	unsigned long t0, ms;   /* its start (ux_ms()) and length, 0: none */
	int square;             /* along a square law (light) */
} pwms[PWM_PINS] = { [0 ... PWM_PINS - 1] = { .pin = -1 } };

static SemaphoreHandle_t pwm_lock;
#if PWM_FADE
static TimerHandle_t fade_timer;
#endif

static struct pwm_pin *pwm_find(int pin)
{
	int i;

	for (i = 0; i < PWM_PINS; i++)
		if (pwms[i].pin == pin)
			return &pwms[i];
	return NULL;
}

#if PWM_FADE
/* the timer: one step of each fade, never blocking (a step is skipped
 * while a shell holds the lock)
 */
static void fade_step(TimerHandle_t t)
{
	unsigned long now = ux_ms(), dt;
	struct pwm_pin *p;
	int i, busy = 0;
	float k, a, b;

	(void)t;
	if (xSemaphoreTake(pwm_lock, 0) != pdTRUE)
		return;
	for (i = 0; i < PWM_PINS; i++) {
		p = &pwms[i];
		if (p->pin < 0 || !p->ms)
			continue;
		dt = now - p->t0;
		k = dt >= p->ms ? 1 : (float)dt / p->ms;
		if (p->square) {
			/* evenly in the square root of the duty: what the eye
			 * sees of a light grows like it
			 */
			a = sqrtf(p->from);
			b = sqrtf(p->to);
			a = a + (b - a) * k;
			p->duty = a * a > 100 ? 100 : a * a;
		} else
			p->duty = p->from + (p->to - p->from) * k;
		if (k >= 1) {
			p->duty = p->to;
			p->ms = 0;
		} else
			busy = 1;
		ux_pwm(p->pin, p->freq, p->duty);
	}
	xSemaphoreGive(pwm_lock);
	if (!busy)
		xTimerStop(fade_timer, 0);
}

#endif

static int pwm_ready(void)
{
	if (!pwm_lock)
		pwm_lock = xSemaphoreCreateMutex();
#if PWM_FADE
	if (pwm_lock && !fade_timer) {
		TickType_t t = pdMS_TO_TICKS(FADE_MS);

		fade_timer = xTimerCreate("esh-fade", t ? t : 1, pdTRUE, NULL, fade_step);
	}
	return pwm_lock && fade_timer ? 0 : -1;
#else
	return pwm_lock ? 0 : -1;
#endif
}

/* a duty: "50" or "50%" of the period, or "1500us" at freq; -1 if bad */
static float pwm_duty(struct esh_ctx *c, const char *s, unsigned long freq)
{
	char *unit;
	float d;
	esh_int v;

	v = strtol(s, &unit, 10);
	if (unit == s || *s == '-' || *s == '+' ||
	    (*unit && strcmp(unit, "%") && strcmp(unit, "us"))) {
		esh_eprintf(c, "pwm: duty in %% (0 to 100) or in us, e.g. 1500us\n");
		return -1;
	}
	d = !strcmp(unit, "us") ? (float)v * freq / 10000 : v;
	if (d > 100) {
		esh_eprintf(c, "pwm: duty above the period\n");
		return -1;
	}
	return d;
}

#if PWM_FADE
/* pwm fade [-q] pin ms duty: from the current duty to this one in ms,
 * in the background; -q along a square law
 */
static int pwm_fade(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_getopt g = ESH_GETOPT_INIT;
	struct pwm_pin *p;
	int pin, sq = 0, a, o;
	esh_int ms;
	float d;

	/* "pwm fade [-q] ...": the options after "fade" */
	g.ind = 2;
	while ((o = esh_getopt(c, &g, argc, argv, "q")) != -1) {
		if (o == '?')
			return esh_usage(c, argv[0]);
		sq = 1;
	}
	a = g.ind;
	if (argc != a + 3)
		return esh_usage(c, argv[0]);
	if (pin_arg(c, argv[a], &pin) || esh_arg_int(c, argv[a + 1], &ms))
		return 1;
	if (ms < 0 || ms > 86400000) {
		esh_eprintf(c, "pwm: fade of 0 to 86400000 ms\n");
		return 1;
	}
	xSemaphoreTake(pwm_lock, portMAX_DELAY);
	p = pwm_find(pin);
	if (!p) {
		xSemaphoreGive(pwm_lock);
		esh_eprintf(c, "pwm: start pin %d first (pwm %d freq duty)\n", pin, pin);
		return 1;
	}
	d = pwm_duty(c, argv[a + 2], p->freq);
	if (d >= 0) {
		p->from = p->duty;
		p->to = d;
		p->square = sq;
		p->t0 = ux_ms();
		p->ms = ms ? ms : 1;
		xTimerStart(fade_timer, 0);
	}
	xSemaphoreGive(pwm_lock);
	return d < 0;
}
#endif

static int c_pwm(struct esh_ctx *c, int argc, char **argv)
{
	struct pwm_pin *p;
	esh_int freq;
	float duty;
	ux_err_t e;
	int pin;

	if (pwm_ready()) {
		esh_eprintf(c, "pwm: out of memory\n");
		return 1;
	}
	if (argc >= 2 && !strcmp(argv[1], "fade")) {
#if PWM_FADE
		return pwm_fade(c, argc, argv);
#else
		esh_eprintf(c, "pwm: no fades on this board\n");
		return 1;
#endif
	}
	if (argc < 2 || argc > 4)
		return esh_usage(c, argv[0]);
	if (pin_arg(c, argv[1], &pin))
		return 1;
	xSemaphoreTake(pwm_lock, portMAX_DELAY);
	p = pwm_find(pin);
	if (argc == 2) {
		/* the state of the pin, the duty a fade has reached */
		if (p)
			esh_printf(c, "%lu Hz, %d.%d%%%s\n", p->freq, (int)p->duty,
			          (int)(p->duty * 10) % 10, p->ms ? ", fading" : "");
		xSemaphoreGive(pwm_lock);
		if (!p)
			esh_printf(c, "off\n");
		return !p;
	}
	if (argc == 3) {
		xSemaphoreGive(pwm_lock);
		if (strcmp(argv[2], "off"))
			return esh_usage(c, argv[0]);
		xSemaphoreTake(pwm_lock, portMAX_DELAY);
		if (p)
			p->pin = -1;
		/* back to a GPIO input, not left on the LEDC driving it low */
		ux_pwm(pin, 0, 0);
		xSemaphoreGive(pwm_lock);
		return 0;
	}
	xSemaphoreGive(pwm_lock);
	if (esh_arg_int(c, argv[2], &freq))
		return 1;
	if (freq < 1 || freq > 40000000) {
		esh_eprintf(c, "pwm: frequency 1 to 40000000 Hz\n");
		return 1;
	}
	duty = pwm_duty(c, argv[3], freq);
	if (duty < 0)
		return 1;
	xSemaphoreTake(pwm_lock, portMAX_DELAY);
	e = ux_pwm(pin, freq, duty);
	p = pwm_find(pin);
	if (e == UX_OK && !p)
		p = pwm_find(-1);
	if (e == UX_OK && p) {
		/* a fade going on stops there */
		p->pin = pin;
		p->freq = freq;
		p->duty = duty;
		p->ms = 0;
	}
	xSemaphoreGive(pwm_lock);
	if (e == UX_EBUSY) {
		esh_eprintf(c, "pwm: no channel or timer left (one per frequency)\n");
		return 1;
	}
	if (e != UX_OK) {
		esh_eprintf(c, "pwm: cannot use pin %d\n", pin);
		return 1;
	}
	return 0;
}

#endif

#if UX_HAVE_I2C && ESH_CLOCK
/* rtc [-s | -w]: shows the time of a DS1307 / DS3231 on the I2C bus
 * (opened by "i2c pins"), in UTC and in $RTC (seconds since 1970); -s
 * sets the clock from it, -w writes the clock to it
 */
static int c_rtc(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_getopt g = ESH_GETOPT_INIT;
	long long t;
	ux_err_t e;
	int opt = 0, o;

	while ((o = esh_getopt(c, &g, argc, argv, "sw")) != -1) {
		if (o == '?' || opt)
			return esh_usage(c, argv[0]);
		opt = o;
	}
	if (g.ind != argc)
		return esh_usage(c, argv[0]);
	if (opt == 'w') {
		t = esh_port_time();
		if (!ux_clock_valid(t)) {
			esh_eprintf(c, "rtc: the clock is not set (ntp, or date -s)\n");
			return 1;
		}
		e = ux_rtc_write(NULL, t);
	} else
		e = ux_rtc_read(NULL, &t);
	if (e == UX_ENOENT) {
		esh_eprintf(c, "rtc: its time is not set or was lost: rtc -w once the clock is\n");
		return 1;
	}
	if (e == UX_EBUSY || e == UX_ENOTSUP) {
		esh_eprintf(c, "rtc: no I2C bus: i2c pins sda scl\n");
		return 1;
	}
	if (e != UX_OK) {
		esh_eprintf(c, "rtc: no clock chip answers at 0x68\n");
		return 1;
	}
	if (opt == 's' && esh_port_settime(t)) {
		esh_eprintf(c, "rtc: cannot set the clock\n");
		return 1;
	}
	if (!opt) {
		time_t tt = (time_t)t;
		struct tm tm;

		gmtime_r(&tt, &tm);
		esh_setvar_int(c, "RTC", t);
		esh_printf(c, "%04d-%02d-%02d %02d:%02d:%02d UTC\n", tm.tm_year + 1900, tm.tm_mon + 1,
		          tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
	}
	return 0;
}
#define RTC_CMD { "rtc", c_rtc, "rtc [-s|-w] - DS1307/DS3231 clock on the I2C bus: shows it (and $RTC), "\
                        "-s sets the clock from it, -w writes the clock to it" },
#else
#define RTC_CMD
#endif

/* ---- clcd: HD44780 character LCDs (espux_hd44780.h) ---- */

static int clcd_err(struct esh_ctx *c, ux_err_t e)
{
	switch (e) {
	case UX_OK:
		return 0;
	case UX_EBUSY:
		esh_eprintf(c, "clcd: no display: clcd i2c|gpio|595 ...\n");
		break;
	case UX_EIO:
		esh_eprintf(c, "clcd: no answer from the display\n");
		break;
	case UX_ENOTSUP:
		esh_eprintf(c, "clcd: not available here\n");
		break;
	default:
		esh_eprintf(c, "clcd: invalid argument\n");
	}
	return 1;
}

/* "16x2" */
static int clcd_size(struct esh_ctx *c, const char *s, struct ux_hd_cfg *cfg)
{
	char *e;

	cfg->cols = strtol(s, &e, 10);
	if (*e != 'x' || (cfg->rows = strtol(e + 1, &e, 10), *e)) {
		esh_eprintf(c, "clcd: size as COLSxROWS, e.g. 16x2\n");
		return -1;
	}
	return 0;
}

/* clcd i2c|gpio|595 [-m map] COLSxROWS args... */
static int clcd_open(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_getopt g = ESH_GETOPT_INIT;
	struct ux_hd_cfg cfg;
	ux_err_t e;
	esh_int v;
	int i, n, o;

	memset(&cfg, 0, sizeof(cfg));
	cfg.pins[2] = -1;
	cfg.bus = argv[0][0] == 'i' ? UX_HD_I2C : argv[0][0] == 'g' ? UX_HD_GPIO : UX_HD_595;
	while ((o = esh_getopt(c, &g, argc, argv, "m:")) != -1) {
		if (o == '?')
			return esh_usage(c, "clcd");
		cfg.map = g.arg;
	}
	/* argv[1] the size, as without options */
	argc -= g.ind - 1, argv += g.ind - 1;
	n = argc - 2;
	if (argc < 2 || clcd_size(c, argv[1], &cfg))
		return argc < 2 ? esh_usage(c, "clcd") : 1;
	if ((cfg.bus == UX_HD_I2C && n > 1) || (cfg.bus == UX_HD_GPIO && n != 6) ||
	    (cfg.bus == UX_HD_595 && n != 2 && n != 3) || (cfg.bus == UX_HD_GPIO && cfg.map))
		return esh_usage(c, "clcd");
	if (cfg.bus == UX_HD_I2C) {
		if (n && esh_arg_int(c, argv[2], &v))
			return 1;
		cfg.addr = n ? v : 0;
	} else
		for (i = 0; i < n; i++)
			if (pin_arg(c, argv[2 + i], &cfg.pins[i]))
				return 1;
	e = ux_hd_open(&cfg);
	if (e == UX_EBUSY) {
		esh_eprintf(c, "clcd: no I2C bus: i2c pins sda scl\n");
		return 1;
	}
	return clcd_err(c, e);
}

/* clcd print x y text... */
static int clcd_print(struct esh_ctx *c, int argc, char **argv)
{
	char buf[81];
	esh_int x, y;
	int i, n = 0, l;

	if (argc < 3)
		return esh_usage(c, "clcd");
	if (esh_arg_int(c, argv[1], &x) || esh_arg_int(c, argv[2], &y))
		return 1;
	for (i = 3; i < argc; i++) {
		l = strlen(argv[i]);
		if (n + l + (i > 3) > (int)sizeof(buf) - 1)
			l = sizeof(buf) - 1 - n - (i > 3);
		if (l < 0)
			break;
		if (i > 3)
			buf[n++] = ' ';
		memcpy(buf + n, argv[i], l);
		n += l;
	}
	return clcd_err(c, ux_hd_print(x, y, buf, n));
}

static int clcd_clear(struct esh_ctx *c, int argc, char **argv)
{
	if (argc != 1)
		return esh_usage(c, "clcd");
	return clcd_err(c, ux_hd_clear());
}

/* clcd cursor x y [off|line|block] */
static int clcd_cursor(struct esh_ctx *c, int argc, char **argv)
{
	static const char *const modes[] = { "off", "line", "block" };
	esh_int x, y;
	int m = 1;

	if (argc != 3 && argc != 4)
		return esh_usage(c, "clcd");
	if (esh_arg_int(c, argv[1], &x) || esh_arg_int(c, argv[2], &y))
		return 1;
	if (argc == 4) {
		for (m = 0; m < 3 && strcmp(argv[3], modes[m]); m++)
			;
		if (m == 3)
			return esh_usage(c, "clcd");
	}
	return clcd_err(c, ux_hd_cursor(x, y, m));
}

static int clcd_light(struct esh_ctx *c, int argc, char **argv)
{
	if (argc != 2 || (strcmp(argv[1], "on") && strcmp(argv[1], "off")))
		return esh_usage(c, "clcd");
	return clcd_err(c, ux_hd_backlight(argv[1][1] == 'n'));
}

/* clcd glyph n row*8: the glyph shown for byte n (0-7) */
static int clcd_glyph(struct esh_ctx *c, int argc, char **argv)
{
	uint8_t rows[8];
	esh_int v, n;
	int i;

	if (argc != 10)
		return esh_usage(c, "clcd");
	if (esh_arg_int(c, argv[1], &n))
		return 1;
	for (i = 0; i < 8; i++) {
		if (esh_arg_int(c, argv[2 + i], &v))
			return 1;
		if (v < 0 || v > 31) {
			esh_eprintf(c, "clcd: rows of 5 bits, 0 to 31\n");
			return 1;
		}
		rows[i] = v;
	}
	return clcd_err(c, ux_hd_glyph(n, rows));
}

static int clcd_close(struct esh_ctx *c, int argc, char **argv)
{
	if (argc != 1)
		return esh_usage(c, "clcd");
	ux_hd_close();
	return 0;
}

static const struct esh_subcmd clcd_sub[] = {
	{ "i2c",    clcd_open,   "i2c [-m map] COLSxROWS [addr] - a PCF8574 backpack on the I2C bus "
	                         "(i2c pins first), at 0x27 by default" },
	{ "gpio",   clcd_open,   "gpio COLSxROWS rs e d4 d5 d6 d7 - wired in 4 bits" },
	{ "595",    clcd_open,   "595 [-m map] COLSxROWS data clock [latch] - through a 74HC595, "
	                         "2 wires without latch" },
	{ "print",  clcd_print,  "print x y text... - text at column x of line y (from 0)" },
	{ "clear",  clcd_clear,  "clear - clears the display" },
	{ "cursor", clcd_cursor, "cursor x y [off|line|block] - the cursor there" },
	{ "light",  clcd_light,  "light on|off - the backlight" },
	{ "glyph",  clcd_glyph,  "glyph n row*8 - the glyph of byte n (0-7), 8 rows of 5 bits" },
	{ "close",  clcd_close,  "close - forgets the display" },
};

/* clcd alone: the display set up */
static int c_clcd(struct esh_ctx *c, int argc, char **argv)
{
	static const char *const bus[] = { "i2c", "gpio", "595" };
	struct ux_hd_cfg cfg;
	int i, n;

	if (argc > 1)
		return esh_subcmd(c, argc, argv);
	if (!ux_hd_info(&cfg)) {
		esh_puts(c, "none\n");
		return 0;
	}
	/* as typed to set it up */
	esh_printf(c, "%s", bus[cfg.bus]);
	if (cfg.map)
		esh_printf(c, " -m %s", cfg.map);
	esh_printf(c, " %dx%d", cfg.cols, cfg.rows);
	if (cfg.bus == UX_HD_I2C)
		esh_printf(c, " 0x%02x", cfg.addr);
	n = cfg.bus == UX_HD_GPIO ? 6 : cfg.pins[2] >= 0 ? 3 : 2;
	for (i = 0; cfg.bus != UX_HD_I2C && i < n; i++)
		esh_printf(c, " %d", cfg.pins[i]);
	esh_puts(c, "\n");
	return 0;
}

/* the commands of what the platform has (no #if inside the macro) */
#if UX_HAVE_I2C
#define I2C_CMD { "i2c", c_i2c, "i2c pins|scan|read|write ... - I2C bus", ESH_SUB(i2c_sub) },
#else
#define I2C_CMD
#endif
#if UX_HAVE_SPI
#define SPI_CMD { "spi", c_spi, "spi pins|xfer ... - SPI bus", ESH_SUB(spi_sub) },
#else
#define SPI_CMD
#endif
#if UX_HAVE_PWM
#define PWM_CMD { "pwm", c_pwm, "pwm pin freq duty[%|us] | pin off | pin | fade [-q] pin ms duty - "\
                        "square wave, e.g. pwm 2 1000 25; fade: to that duty in the background "\
                        "(-q: square law, for a light)" },
#else
#define PWM_CMD
#endif

ESH_CMD_TABLE(esh_hw_cmds,
	I2C_CMD
	SPI_CMD
	{ "adc", c_adc, "adc read|mv pin | range [pin min max | reset [pin]] - analog input",
	  ESH_SUB(adc_sub) },
	PWM_CMD
	RTC_CMD
	{ "clcd", c_clcd, "clcd [i2c|gpio|595|print|clear|cursor|light|glyph|close ...] - "
	                  "HD44780 character LCD; alone: shows it", ESH_SUB(clcd_sub) },
);
