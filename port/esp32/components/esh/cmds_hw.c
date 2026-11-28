/*
 * esh - hardware commands of the ESP32 family (not the ESP8266):
 *
 *   i2c pins sda scl [hz] | scan | read addr n [byte...] | write addr byte...
 *   spi pins mosi miso sck | xfer cs [-f hz] [-m mode] byte...
 *   adc read pin | mv pin
 *   pwm pin freq duty[%|us] | pwm pin off
 *
 * Bytes read are printed in hex on one line ("0x12 0x34"), which "set --
 * $(...)" splits and arithmetic reads back. Like the other commands, they
 * take the hardware over from the application, which should not use the
 * same peripherals meanwhile.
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
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "soc/soc_caps.h"
#include "esp_log.h"
#include "esh.h"
#include "esh_priv.h"

#define MAX_BYTES 64

/* the shells may use these commands at once */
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
	if (v < 0 || v >= GPIO_NUM_MAX || !GPIO_IS_VALID_GPIO(v)) {
		sh_eprintf(c, "invalid pin %s\n", s);
		return -1;
	}
	*pin = v;
	return 0;
}

/* ---- I2C ---- */

static i2c_master_bus_handle_t i2c_bus;
static int i2c_hz = 100000;

static int i2c_setup(struct sh_ctx *c, int sda, int scl)
{
	i2c_master_bus_config_t bc = {
		.i2c_port = -1,
		.sda_io_num = sda,
		.scl_io_num = scl,
		.clk_source = I2C_CLK_SRC_DEFAULT,
		.glitch_ignore_cnt = 7,
		.flags.enable_internal_pullup = true,
	};

	/* a device which does not answer is reported once, by the commands */
	esp_log_level_set("i2c.master", ESP_LOG_NONE);
	if (i2c_bus) {
		i2c_del_master_bus(i2c_bus);
		i2c_bus = NULL;
	}
	if (i2c_new_master_bus(&bc, &i2c_bus) != ESP_OK) {
		i2c_bus = NULL;
		sh_eprintf(c, "i2c: cannot use pins %d and %d\n", sda, scl);
		return -1;
	}
	return 0;
}

/* the bus, set up with the default pins the first time */
static int i2c_ready(struct sh_ctx *c)
{
	if (i2c_bus)
		return 0;
	if (CONFIG_ESH_I2C_SDA < 0 || CONFIG_ESH_I2C_SCL < 0) {
		sh_eprintf(c, "i2c: no pins, see \"i2c pins sda scl\"\n");
		return -1;
	}
	return i2c_setup(c, CONFIG_ESH_I2C_SDA, CONFIG_ESH_I2C_SCL);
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
	int sda, scl, r;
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
	hw_take();
	i2c_hz = hz;
	r = i2c_setup(c, sda, scl);
	hw_give();
	return r ? 1 : 0;
}

static int i2c_c_scan(struct sh_ctx *c, int argc, char **argv)
{
	int a, found = 0;

	if (argc != 1)
		return sh_usage(c, "i2c");
	hw_take();
	if (i2c_ready(c)) {
		hw_give();
		return 1;
	}
	for (a = 0x08; a < 0x78 && !sh_break(c); a++) {
		if (i2c_master_probe(i2c_bus, a, 50) == ESP_OK) {
			sh_printf(c, "%s0x%02x", found ? " " : "", a);
			found++;
		}
	}
	hw_give();
	if (found)
		sh_puts(c, "\n");
	return !found;
}

/* a transfer with the device at addr: writes wn bytes, then reads rn */
static int i2c_xfer(struct sh_ctx *c, int addr, const uint8_t *w, int wn, uint8_t *r, int rn)
{
	i2c_device_config_t dc = {
		.dev_addr_length = I2C_ADDR_BIT_LEN_7,
		.device_address = addr,
		.scl_speed_hz = i2c_hz,
	};
	i2c_master_dev_handle_t dev;
	esp_err_t e;

	if (i2c_ready(c))
		return -1;
	if (i2c_master_bus_add_device(i2c_bus, &dc, &dev) != ESP_OK)
		return -1;
	if (wn && rn)
		e = i2c_master_transmit_receive(dev, w, wn, r, rn, 200);
	else if (rn)
		e = i2c_master_receive(dev, r, rn, 200);
	else
		e = i2c_master_transmit(dev, w, wn, 200);
	i2c_master_bus_rm_device(dev);
	if (e != ESP_OK) {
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
	hw_take();
	e = i2c_xfer(c, addr, w, wn, r, n);
	hw_give();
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
	hw_take();
	e = i2c_xfer(c, addr, w, wn, NULL, 0);
	hw_give();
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
	if (v >= 0 && (v >= GPIO_NUM_MAX || !GPIO_IS_VALID_OUTPUT_GPIO(v))) {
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

static adc_oneshot_unit_handle_t adc_unit[SOC_ADC_PERIPH_NUM];
static adc_cali_handle_t adc_cali[SOC_ADC_PERIPH_NUM];
static int adc_cali_tried[SOC_ADC_PERIPH_NUM];

/* raw value of pin, -1 on error; *unit for the calibration */
static int adc_raw(struct sh_ctx *c, int pin, int *unitp)
{
	adc_oneshot_chan_cfg_t cc = {
		.atten = ADC_ATTEN_DB_12,
		.bitwidth = ADC_BITWIDTH_DEFAULT,
	};
	adc_unit_t unit;
	adc_channel_t ch;
	esp_err_t e;
	int raw;

	if (adc_oneshot_io_to_channel(pin, &unit, &ch) != ESP_OK) {
		sh_eprintf(c, "adc: pin %d has no ADC\n", pin);
		return -1;
	}
	if (!adc_unit[unit]) {
		adc_oneshot_unit_init_cfg_t uc = { .unit_id = unit };

		if (adc_oneshot_new_unit(&uc, &adc_unit[unit]) != ESP_OK) {
			adc_unit[unit] = NULL;
			sh_eprintf(c, "adc: ADC%d not available\n", unit + 1);
			return -1;
		}
	}
	adc_oneshot_config_channel(adc_unit[unit], ch, &cc);
	e = adc_oneshot_read(adc_unit[unit], ch, &raw);
	if (e != ESP_OK) {
		/* on the ESP32, Wi-Fi uses ADC2 */
		sh_eprintf(c, "adc: cannot read pin %d%s\n", pin, e == ESP_ERR_TIMEOUT ? " (ADC2 is busy with Wi-Fi)" : "");
		return -1;
	}
	*unitp = unit;
	return raw;
}

static int adc_c_read(struct sh_ctx *c, int argc, char **argv)
{
	int pin, unit, raw;

	if (argc != 2)
		return sh_usage(c, "adc");
	if (pin_arg(c, argv[1], &pin))
		return 1;
	hw_take();
	raw = adc_raw(c, pin, &unit);
	hw_give();
	if (raw < 0)
		return 1;
	sh_printf(c, "%d\n", raw);
	return 0;
}

static int adc_c_mv(struct sh_ctx *c, int argc, char **argv)
{
	int pin, unit, raw, mv = -1;

	if (argc != 2)
		return sh_usage(c, "adc");
	if (pin_arg(c, argv[1], &pin))
		return 1;
	hw_take();
	raw = adc_raw(c, pin, &unit);
	if (raw >= 0 && !adc_cali_tried[unit]) {
		adc_cali_tried[unit] = 1;
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
		adc_cali_curve_fitting_config_t cf = {
			.unit_id = unit, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
		};
		if (adc_cali_create_scheme_curve_fitting(&cf, &adc_cali[unit]) != ESP_OK)
			adc_cali[unit] = NULL;
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
		adc_cali_line_fitting_config_t lf = {
			.unit_id = unit, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
		};
		if (adc_cali_create_scheme_line_fitting(&lf, &adc_cali[unit]) != ESP_OK)
			adc_cali[unit] = NULL;
#endif
	}
	if (raw >= 0 && (!adc_cali[unit] || adc_cali_raw_to_voltage(adc_cali[unit], raw, &mv) != ESP_OK))
		mv = raw * 3100 / ((1 << SOC_ADC_RTC_MAX_BITWIDTH) - 1);	/* uncalibrated */
	hw_give();
	if (raw < 0)
		return 1;
	sh_printf(c, "%d\n", mv);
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

#define PWM_CH  SOC_LEDC_CHANNEL_NUM
#define PWM_TIM 4                       /* LEDC timers on all chips */

static struct {
	int pin;                        /* -1: free */
	int timer;
} pwm_ch[PWM_CH];
static struct {
	unsigned long freq;
	int res, users;
} pwm_tim[PWM_TIM];
static int pwm_init;

/* a timer running at freq, set up if needed; -1 if all are used */
static int pwm_timer(unsigned long freq)
{
	ledc_timer_config_t tc = {
		.speed_mode = LEDC_LOW_SPEED_MODE,
		.clk_cfg = LEDC_AUTO_CLK,
	};
	int i, res;

	for (i = 0; i < PWM_TIM; i++)
		if (pwm_tim[i].users && pwm_tim[i].freq == freq)
			return i;
	for (i = 0; i < PWM_TIM && pwm_tim[i].users; i++)
		;
	if (i == PWM_TIM)
		return -1;
	/* the finest duty resolution the 80 MHz clock allows */
	for (res = 1; res < 13 && (freq << (res + 1)) <= 80000000UL; res++)
		;
	tc.timer_num = i;
	tc.freq_hz = freq;
	tc.duty_resolution = res;
	if (ledc_timer_config(&tc) != ESP_OK)
		return -1;
	pwm_tim[i].freq = freq;
	pwm_tim[i].res = res;
	return i;
}

static int c_pwm(struct sh_ctx *c, int argc, char **argv)
{
	ledc_channel_config_t cc = {
		.speed_mode = LEDC_LOW_SPEED_MODE,
		.intr_type = LEDC_INTR_DISABLE,
	};
	sh_int freq, d;
	unsigned long duty, full;
	char *unit, *s;
	int pin, ch, free_ch = -1, t, i, r = 1;

	if (argc != 3 && argc != 4)
		return sh_usage(c, argv[0]);
	if (pin_arg(c, argv[1], &pin))
		return 1;
	if (argc == 3 && strcmp(argv[2], "off"))
		return sh_usage(c, argv[0]);
	hw_take();
	if (!pwm_init) {
		for (i = 0; i < PWM_CH; i++)
			pwm_ch[i].pin = -1;
		pwm_init = 1;
	}
	for (ch = 0; ch < PWM_CH && pwm_ch[ch].pin != pin; ch++)
		if (pwm_ch[ch].pin < 0 && free_ch < 0)
			free_ch = ch;
	if (ch < PWM_CH) {
		/* the pin's channel and timer are given back, then taken again */
		ledc_stop(LEDC_LOW_SPEED_MODE, ch, 0);
		pwm_tim[pwm_ch[ch].timer].users--;
		pwm_ch[ch].pin = -1;
		free_ch = ch;
	}
	if (argc == 3) {
		/* the pin is given back as a GPIO input, not left on the LEDC
		 * which would keep driving it low
		 */
		gpio_reset_pin(pin);
		r = 0;
		goto out;
	}
	/* duty: "50" or "50%" of the period, or "1500us" */
	s = argv[3];
	d = strtol(s, &unit, 10);
	if (unit == s || *s == '-' || *s == '+' ||
	    (*unit && strcmp(unit, "%") && strcmp(unit, "us"))) {
		sh_eprintf(c, "pwm: duty in %% (0 to 100) or in us, e.g. 1500us\n");
		goto out;
	}
	i = !strcmp(unit, "us");
	if (sh_arg_int(c, argv[2], &freq))
		goto out;
	if (freq < 1 || freq > 40000000) {
		sh_eprintf(c, "pwm: frequency 1 to 40000000 Hz\n");
		goto out;
	}
	if (free_ch < 0) {
		sh_eprintf(c, "pwm: all %d channels are used\n", PWM_CH);
		goto out;
	}
	t = pwm_timer(freq);
	if (t < 0) {
		sh_eprintf(c, "pwm: %d frequencies at most at once\n", PWM_TIM);
		goto out;
	}
	full = 1UL << pwm_tim[t].res;
	duty = i ? (unsigned long)((uint64_t)d * freq * full / 1000000) : (unsigned long)d * full / 100;
	if ((!i && d > 100) || duty > full) {
		sh_eprintf(c, "pwm: duty above the period\n");
		goto out;
	}
	cc.gpio_num = pin;
	cc.channel = free_ch;
	cc.timer_sel = t;
	cc.duty = duty;
	if (ledc_channel_config(&cc) != ESP_OK) {
		sh_eprintf(c, "pwm: cannot use pin %d\n", pin);
		goto out;
	}
	pwm_tim[t].users++;
	pwm_ch[free_ch].pin = pin;
	pwm_ch[free_ch].timer = t;
	r = 0;
out:
	hw_give();
	return r;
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
