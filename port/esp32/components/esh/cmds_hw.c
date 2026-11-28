/*
 * esh - hardware commands of the ESP32 family (not the ESP8266):
 *
 *   i2c pins sda scl [hz] | scan | read addr n [byte...] | write addr byte...
 *   spi pins mosi miso sck | xfer cs [-f hz] [-m mode] byte...
 *   adc read pin | mv pin
 *   pwm pin freq duty[%|us] | pwm pin off
 *
 * Bytes read are printed in hex on one line ("0x12 0x34"), which "set --
 * $(...)" splits and arithmetic reads back. I2C, ADC and PWM go through
 * espux's hardware layer (espux_hw.h), shared with ebasic, which refuses
 * the pins the board uses and lets several shells use them at once.
 */
#include "sdkconfig.h"

#if !CONFIG_IDF_TARGET_ESP8266
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "driver/gpio.h"
#include "soc/soc_caps.h"
#include "espux_hw.h"
#include "esh.h"
#include "esh_priv.h"

#define MAX_BYTES 64

/* the shells may use the SPI commands at once (espux locks the others) */
static SemaphoreHandle_t hw_lock;

static void hw_take(void)
{
	xSemaphoreTake(hw_lock, portMAX_DELAY);
}

static void hw_give(void)
{
	xSemaphoreGive(hw_lock);
}

/* argv[i..argc-1] as bytes into buf, their number, -1 on error */
static int get_bytes(struct sh_ctx *c, const char *cmd, int argc, char **argv, int i, uint8_t *buf)
{
	sh_int v;
	int n = 0;

	for (; i < argc; i++) {
		if (n == MAX_BYTES) {
			sh_eprintf(c, "%s: %d bytes at most\n", cmd, MAX_BYTES);
			return -1;
		}
		if (sh_arg_int(c, argv[i], &v))
			return -1;
		if (v < 0 || v > 255) {
			sh_eprintf(c, "%s: not a byte: %s\n", cmd, argv[i]);
			return -1;
		}
		buf[n++] = v;
	}
	return n;
}

static void put_bytes(struct sh_ctx *c, const uint8_t *buf, int n)
{
	int i;

	for (i = 0; i < n; i++)
		sh_printf(c, "%s0x%02x", i ? " " : "", buf[i]);
	sh_puts(c, "\n");
}

static int pin_arg(struct sh_ctx *c, const char *s, int *pin)
{
	sh_int v;

	if (sh_arg_int(c, s, &v))
		return -1;
	if (!ux_pin_ok(v)) {
		sh_eprintf(c, "invalid or reserved pin %s\n", s);
		return -1;
	}
	*pin = v;
	return 0;
}

/* ---- I2C ---- */

/* the bus, set up with the default pins the first time */
static int i2c_ready(struct sh_ctx *c)
{
	int sda, scl;
	long hz;

	if (ux_i2c_info(&sda, &scl, &hz))
		return 0;
	if (CONFIG_ESH_I2C_SDA < 0 || CONFIG_ESH_I2C_SCL < 0) {
		sh_eprintf(c, "i2c: no pins, see \"i2c pins sda scl\"\n");
		return -1;
	}
	if (ux_i2c_open(CONFIG_ESH_I2C_SDA, CONFIG_ESH_I2C_SCL, 100000) != UX_OK) {
		sh_eprintf(c, "i2c: cannot use pins %d and %d\n", CONFIG_ESH_I2C_SDA, CONFIG_ESH_I2C_SCL);
		return -1;
	}
	return 0;
}

static int i2c_addr(struct sh_ctx *c, const char *s, int *addr)
{
	sh_int v;

	if (sh_arg_int(c, s, &v))
		return -1;
	if (v < 0 || v > 0x7f) {
		sh_eprintf(c, "i2c: address 0 to 0x7f: %s\n", s);
		return -1;
	}
	*addr = v;
	return 0;
}

static int i2c_c_pins(struct sh_ctx *c, int argc, char **argv)
{
	int sda, scl;
	sh_int hz = 100000;

	if (argc < 3 || argc > 4)
		return sh_usage(c, "i2c");
	if (pin_arg(c, argv[1], &sda) || pin_arg(c, argv[2], &scl) ||
	    (argc == 4 && sh_arg_int(c, argv[3], &hz)))
		return 1;
	if (hz < 1000 || hz > 1000000) {
		sh_eprintf(c, "i2c: speed 1000 to 1000000 Hz\n");
		return 1;
	}
	if (ux_i2c_open(sda, scl, hz) != UX_OK) {
		sh_eprintf(c, "i2c: cannot use pins %d and %d\n", sda, scl);
		return 1;
	}
	return 0;
}

static int i2c_c_scan(struct sh_ctx *c, int argc, char **argv)
{
	int a, found = 0;

	if (argc != 1)
		return sh_usage(c, "i2c");
	if (i2c_ready(c))
		return 1;
	for (a = 0x08; a < 0x78 && !sh_break(c); a++) {
		if (ux_i2c_probe(a) == UX_OK) {
			sh_printf(c, "%s0x%02x", found ? " " : "", a);
			found++;
		}
	}
	if (found)
		sh_puts(c, "\n");
	return !found;
}

/* a transfer with the device at addr: writes wn bytes, then reads rn */
static int i2c_xfer(struct sh_ctx *c, int addr, const uint8_t *w, int wn, uint8_t *r, int rn)
{
	if (i2c_ready(c))
		return -1;
	if (ux_i2c_xfer(addr, w, wn, r, rn) != UX_OK) {
		sh_eprintf(c, "i2c: no answer from 0x%02x\n", addr);
		return -1;
	}
	return 0;
}

static int i2c_c_read(struct sh_ctx *c, int argc, char **argv)
{
	uint8_t w[MAX_BYTES], r[MAX_BYTES];
	int addr, wn, e;
	sh_int n;

	if (argc < 3)
		return sh_usage(c, "i2c");
	if (i2c_addr(c, argv[1], &addr) || sh_arg_int(c, argv[2], &n))
		return 1;
	if (n < 1 || n > MAX_BYTES) {
		sh_eprintf(c, "i2c: 1 to %d bytes\n", MAX_BYTES);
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

static int i2c_c_write(struct sh_ctx *c, int argc, char **argv)
{
	uint8_t w[MAX_BYTES];
	int addr, wn, e;

	if (argc < 3)
		return sh_usage(c, "i2c");
	if (i2c_addr(c, argv[1], &addr))
		return 1;
	wn = get_bytes(c, "i2c", argc, argv, 2, w);
	if (wn < 0)
		return 1;
	e = i2c_xfer(c, addr, w, wn, NULL, 0);
	return e ? 1 : 0;
}

static const struct sh_cmd i2c_sub[] = {
	{ "pins",  i2c_c_pins,  "pins sda scl [hz] - the bus pins (internal pull-ups) and speed" },
	{ "scan",  i2c_c_scan,  "scan - the addresses of the devices which answer" },
	{ "read",  i2c_c_read,  "read addr n [byte...] - writes the bytes (e.g. a register) then reads n" },
	{ "write", i2c_c_write, "write addr byte... - writes bytes" },
};

static int c_i2c(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, i2c_sub, sizeof(i2c_sub) / sizeof(i2c_sub[0]));
}

/* ---- SPI, on SPI2 (shared with the SD card on SPI) ---- */

#define SPI_HOST_ESH SPI2_HOST

static int spi_c_pins(struct sh_ctx *c, int argc, char **argv)
{
	spi_bus_config_t bc = {
		.quadwp_io_num = -1,
		.quadhd_io_num = -1,
		.max_transfer_sz = 4096,
	};
	esp_err_t e;

	if (argc != 4)
		return sh_usage(c, "spi");
	if (pin_arg(c, argv[1], &bc.mosi_io_num) || pin_arg(c, argv[2], &bc.miso_io_num) ||
	    pin_arg(c, argv[3], &bc.sclk_io_num))
		return 1;
	hw_take();
	e = spi_bus_initialize(SPI_HOST_ESH, &bc, SPI_DMA_CH_AUTO);
	hw_give();
	if (e == ESP_ERR_INVALID_STATE) {
		sh_eprintf(c, "spi: the bus is already set up (e.g. for the SD card)\n");
		return 1;
	}
	return e == ESP_OK ? 0 : 1;
}

static int spi_c_xfer(struct sh_ctx *c, int argc, char **argv)
{
	spi_device_interface_config_t dc = {
		.clock_speed_hz = 1000000,
		.queue_size = 1,
	};
	uint8_t tx[MAX_BYTES] __attribute__((aligned(4)));
	uint8_t rx[MAX_BYTES] __attribute__((aligned(4)));
	spi_transaction_t t = { 0 };
	spi_device_handle_t dev;
	sh_int v;
	esp_err_t e;
	int i = 2, n;

	if (argc < 3)
		return sh_usage(c, "spi");
	if (sh_arg_int(c, argv[1], &v))
		return 1;
	if (v >= 0 && (v > 63 || !ux_pin_out_ok(v))) {
		sh_eprintf(c, "spi: invalid chip select %s (-1: none)\n", argv[1]);
		return 1;
	}
	dc.spics_io_num = v < 0 ? -1 : v;
	for (; i + 1 < argc && argv[i][0] == '-' && argv[i][1] && !argv[i][2]; i += 2) {
		if (sh_arg_int(c, argv[i + 1], &v))
			return 1;
		if (argv[i][1] == 'f' && v >= 1000 && v <= 80000000)
			dc.clock_speed_hz = v;
		else if (argv[i][1] == 'm' && v >= 0 && v <= 3)
			dc.mode = v;
		else
			return sh_usage(c, "spi");
	}
	n = get_bytes(c, "spi", argc, argv, i, tx);
	if (n <= 0)
		return n ? 1 : sh_usage(c, "spi");
	t.length = n * 8;
	t.tx_buffer = tx;
	t.rx_buffer = rx;
	hw_take();
	e = spi_bus_add_device(SPI_HOST_ESH, &dc, &dev);
	if (e == ESP_OK) {
		e = spi_device_polling_transmit(dev, &t);
		spi_bus_remove_device(dev);
	}
	hw_give();
	if (e == ESP_ERR_INVALID_STATE) {
		sh_eprintf(c, "spi: no bus, see \"spi pins mosi miso sck\"\n");
		return 1;
	}
	if (e != ESP_OK) {
		sh_eprintf(c, "spi: transfer failed\n");
		return 1;
	}
	put_bytes(c, rx, n);
	return 0;
}

static const struct sh_cmd spi_sub[] = {
	{ "pins", spi_c_pins, "pins mosi miso sck - sets the bus up, unless already done" },
	{ "xfer", spi_c_xfer, "xfer cs [-f hz] [-m mode] byte... - sends bytes, prints those received" },
};

static int c_spi(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, spi_sub, sizeof(spi_sub) / sizeof(spi_sub[0]));
}

/* ---- ADC (one-shot reads, 0 to about 3.1 V) ---- */

/* the reading of pin, raw or in millivolts; -1 on error, reported */
static int adc_get(struct sh_ctx *c, const char *arg, int mv)
{
	ux_err_t e;
	int pin, v;

	if (pin_arg(c, arg, &pin))
		return -1;
	e = mv ? ux_adc(pin, &v) : ux_adc_raw(pin, &v);
	if (e == UX_EINVAL) {
		sh_eprintf(c, "adc: pin %d has no ADC\n", pin);
		return -1;
	}
	if (e != UX_OK) {
		/* on the ESP32, Wi-Fi uses ADC2 */
		sh_eprintf(c, "adc: cannot read pin %d (on the ESP32, ADC2 is busy with Wi-Fi)\n", pin);
		return -1;
	}
	return v;
}

static int adc_c_read(struct sh_ctx *c, int argc, char **argv)
{
	int v;

	if (argc != 2)
		return sh_usage(c, "adc");
	v = adc_get(c, argv[1], 0);
	if (v < 0)
		return 1;
	sh_printf(c, "%d\n", v);
	return 0;
}

static int adc_c_mv(struct sh_ctx *c, int argc, char **argv)
{
	int v;

	if (argc != 2)
		return sh_usage(c, "adc");
	v = adc_get(c, argv[1], 1);
	if (v < 0)
		return 1;
	sh_printf(c, "%d\n", v);
	return 0;
}

static const struct sh_cmd adc_sub[] = {
	{ "read", adc_c_read, "read pin - raw value (0 to 4095 on the ESP32)" },
	{ "mv",   adc_c_mv,   "mv pin - millivolts, calibrated when the chip allows (0 to about 3100)" },
};

static int c_adc(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, adc_sub, sizeof(adc_sub) / sizeof(adc_sub[0]));
}

/* ---- PWM (LEDC, low speed mode) ---- */

static int c_pwm(struct sh_ctx *c, int argc, char **argv)
{
	sh_int freq, d;
	char *unit, *s;
	float duty;
	ux_err_t e;
	int pin;

	if (argc != 3 && argc != 4)
		return sh_usage(c, argv[0]);
	if (pin_arg(c, argv[1], &pin))
		return 1;
	if (argc == 3) {
		if (strcmp(argv[2], "off"))
			return sh_usage(c, argv[0]);
		/* back to a GPIO input, not left on the LEDC driving it low */
		ux_pwm(pin, 0, 0);
		return 0;
	}
	/* duty: "50" or "50%" of the period, or "1500us" */
	s = argv[3];
	d = strtol(s, &unit, 10);
	if (unit == s || *s == '-' || *s == '+' ||
	    (*unit && strcmp(unit, "%") && strcmp(unit, "us"))) {
		sh_eprintf(c, "pwm: duty in %% (0 to 100) or in us, e.g. 1500us\n");
		return 1;
	}
	if (sh_arg_int(c, argv[2], &freq))
		return 1;
	if (freq < 1 || freq > 40000000) {
		sh_eprintf(c, "pwm: frequency 1 to 40000000 Hz\n");
		return 1;
	}
	duty = !strcmp(unit, "us") ? (float)d * freq / 10000 : d;
	if (duty > 100) {
		sh_eprintf(c, "pwm: duty above the period\n");
		return 1;
	}
	e = ux_pwm(pin, freq, duty);
	if (e == UX_EBUSY) {
		sh_eprintf(c, "pwm: no channel or timer left (one per frequency)\n");
		return 1;
	}
	if (e != UX_OK) {
		sh_eprintf(c, "pwm: cannot use pin %d\n", pin);
		return 1;
	}
	return 0;
}

SH_CMD_TABLE(hw_cmds,
	{ "i2c", c_i2c, "i2c pins|scan|read|write ... - I2C bus" },
	{ "spi", c_spi, "spi pins|xfer ... - SPI bus" },
	{ "adc", c_adc, "adc read|mv pin - analog input" },
	{ "pwm", c_pwm, "pwm pin freq duty[%|us] | pwm pin off - square wave, e.g. pwm 2 1000 25" },
);

void esh_hw_register(void)
{
	hw_lock = xSemaphoreCreateMutex();
	sh_register(&hw_cmds);
}

#else

void esh_hw_register(void)
{
}

#endif
