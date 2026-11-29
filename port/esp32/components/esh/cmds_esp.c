/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK commands, acting on what the
 * application set up:
 *
 *   wifi connect ssid [password] | status | scan | off
 *   ip, ntp [server | off]
 *   passwd [-r | password]
 *   gpio read n | write n v | mode n in|out|od|up|down|float
 *   gpio wait n[,n...] rise|fall|any|0|1 [ms]
 *   pulse pin 0|1 [timeout_ms], count pin ms [rise|fall|any]
 *   dht pin [11|22]
 *   deepsleep seconds [pin level], bootreason
 *   mem read addr [width] | write addr value [width] | dump addr [len]
 *   peek addr, poke addr value
 *   heap, reboot
 *
 * "wifi" takes over the station of the application, through espux (which
 * may have started it or not): the network given to "wifi connect"
 * replaces the one it joined (and is kept for the next boots if the
 * application lets the Wi-Fi driver save its settings, which is the
 * default), and is joined again after a disconnection. Starting Wi-Fi
 * at all is up to the application.
 */
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "freertos/semphr.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#if !CONFIG_IDF_TARGET_ESP8266
#include "soc/soc_caps.h"
#endif
#if CONFIG_IDF_TARGET_ESP8266
#include "rom/ets_sys.h"
#else
#include "esp_rom_sys.h"
#endif
#if CONFIG_IDF_TARGET_ESP8266
#include "tcpip_adapter.h"
#include "esp8266/eagle_soc.h"
#else
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "soc/soc.h"
#endif
#if !CONFIG_IDF_TARGET_ESP8266
#include "soc/uart_pins.h"
#endif
#include "espux_hw.h"
#include "espux_net.h"
#include "esh.h"
#include "esh_priv.h"
#include "sh_port.h"

/* ---- network ---- */

/* the break of the waiting espux calls: ^C in the shell */
static int brk(void *arg)
{
	return sh_break(arg);
}

/* ip: the address, also in $IP; status 1 without */
static int c_ip(struct sh_ctx *c, int argc, char **argv)
{
	uint32_t a = ux_net_ip(0);
	char ip[16];

	ux_ip_str(ip, a);
	sh_setvar(c, "IP", a ? ip : "");
	if (a)
		sh_printf(c, "%s\n", ip);
	return !a;
}

#if CONFIG_ESH_CMD_WIFI

static int w_connect(struct sh_ctx *c, int argc, char **argv)
{
	char ip[16];
	ux_err_t e;

	if (argc < 2 || argc > 3)
		return sh_usage(c, "wifi");
	e = ux_wifi_join(argv[1], argc == 3 ? argv[2] : NULL);
	if (e == UX_EBUSY) {
		sh_eprintf(c, "wifi: not started by the application\n");
		return 1;
	}
	if (e != UX_OK) {
		sh_eprintf(c, "wifi: invalid settings\n");
		return 1;
	}
	if (ux_net_wait(20000, brk, c) != UX_OK || !ux_net_ip(1)) {
		sh_eprintf(c, "wifi: no address yet\n");
		return 1;
	}
	ux_ip_str(ip, ux_net_ip(1));
	sh_printf(c, "connected, ip %s\n", ip);
	sh_setvar(c, "WIFI_IP", ip);
	return 0;
}

static int w_status(struct sh_ctx *c, int argc, char **argv)
{
	uint32_t a = ux_net_ip(1);
	struct ux_wifi_info i;
	char ip[16];

	ux_ip_str(ip, a);
	if (ux_wifi_info(&i) != UX_OK || !i.ssid[0])
		sh_printf(c, "no network\n");
	else if (i.connected)
		sh_printf(c, "connected to %s, channel %d, rssi %d dBm, ip %s\n",
		          i.ssid, i.channel, i.rssi, ip);
	else
		sh_printf(c, "joining %s\n", i.ssid);
	sh_setvar(c, "WIFI_IP", a ? ip : "");
	return a ? 0 : 1;
}

static int w_scan(struct sh_ctx *c, int argc, char **argv)
{
	struct ux_wifi_ap *ap = calloc(32, sizeof(*ap));
	int n, i;

	if (!ap)
		return 1;
	n = ux_wifi_scan(ap, 32);
	if (n < 0)
		sh_eprintf(c, "wifi: scan failed (no station started?)\n");
	for (i = 0; i < n; i++)
		sh_printf(c, "%4d dBm  ch %2d  %-9s  %s\n", ap[i].rssi, ap[i].channel,
		          ap[i].auth, ap[i].ssid);
	free(ap);
	return n < 0;
}

/* leaves the network and forgets it */
static int w_off(struct sh_ctx *c, int argc, char **argv)
{
	ux_wifi_leave(1);
	return 0;
}

static const struct sh_cmd wifi_sub[] = {
	{ "connect", w_connect, "connect ssid [password] - join a network, kept for the next boots" },
	{ "status",  w_status,  "status - shows the connection, sets $WIFI_IP" },
	{ "scan",    w_scan,    "scan - lists the networks around" },
	{ "off",     w_off,     "off - leaves the network and forgets it" },
};

static int c_wifi(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, wifi_sub, sizeof(wifi_sub) / sizeof(wifi_sub[0]));
}
#endif

/* ---- NTP ---- */

/* ntp [server | off]: starting waits up to 15 s for the clock to be set */
static int c_ntp(struct sh_ctx *c, int argc, char **argv)
{
	const char *name;

	if (argc > 2)
		return sh_usage(c, argv[0]);
	if (argc == 2 && !strcmp(argv[1], "off")) {
		ux_ntp_stop();
		return 0;
	}
	if (argc == 2) {
		if (ux_ntp_start(argv[1]) != UX_OK)
			return sh_usage(c, argv[0]);
		if (ux_time_wait(15000, brk, c) != UX_OK) {
			sh_eprintf(c, "ntp: no answer yet, still trying\n");
			return 1;
		}
		return 0;
	}
	name = ux_ntp_server();
	if (!name) {
		sh_puts(c, "ntp: off\n");
		return 1;
	}
	sh_printf(c, "ntp: %s, %s\n", name,
		  ux_time_set() ? "the clock is set" : "the clock is not set yet");
	return !ux_time_set();
}

/* ---- telnet password ---- */

static int c_passwd(struct sh_ctx *c, int argc, char **argv)
{
	const char *pw = esh_password();
	int r;

	if (!pw) {
		sh_eprintf(c, "passwd: no telnet password\n");
		return 1;
	}
	if (argc == 1) {
		sh_printf(c, "telnet password: %s\n", pw);
		return 0;
	}
	if (argc != 2)
		return sh_usage(c, argv[0]);
	pw = strcmp(argv[1], "-r") ? argv[1] : esh_random_password();
	r = esh_set_password(pw);
	if (r < 0) {
		sh_eprintf(c, "passwd: 1 to 31 characters, without spaces\n");
		return 1;
	}
	sh_printf(c, "telnet password: %s%s\n", pw, r ? " (until the restart: no NVS)" : "");
	return 0;
}

/* ---- GPIO ---- */

static int gpio_num(struct sh_ctx *c, const char *s)
{
	sh_int n;

	if (sh_arg_int(c, s, &n))
		return -1;
	/* espux refuses the flash, PSRAM and the board's devices */
	if (n < 0 || n > 63 || !ux_pin_ok(n)) {
		sh_eprintf(c, "gpio: invalid or reserved pin %s\n", s);
		return -1;
	}
	return n;
}

static int g_read(struct sh_ctx *c, int argc, char **argv)
{
	int n;

	if (argc != 2)
		return sh_usage(c, "gpio");
	n = gpio_num(c, argv[1]);
	if (n < 0)
		return 1;
	sh_printf(c, "%d\n", ux_pin_read(n));
	return 0;
}

static int g_write(struct sh_ctx *c, int argc, char **argv)
{
	sh_int v;
	int n;

	if (argc != 3)
		return sh_usage(c, "gpio");
	n = gpio_num(c, argv[1]);
	if (n < 0 || sh_arg_int(c, argv[2], &v))
		return 1;
	if (ux_pin_write(n, v != 0) != UX_OK) {
		sh_eprintf(c, "gpio: pin %d is input only\n", n);
		return 1;
	}
	return 0;
}

static int g_mode(struct sh_ctx *c, int argc, char **argv)
{
	static const char *const names[] = { "in", "out", "od", "up", "down", "float" };
	static const enum ux_mode modes[] = { UX_IN, UX_OUT, UX_OD, UX_UP, UX_DOWN, UX_FLOAT };
	unsigned i;
	int n;

	if (argc != 3)
		return sh_usage(c, "gpio");
	n = gpio_num(c, argv[1]);
	if (n < 0)
		return 1;
	for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(argv[2], names[i]); i++)
		;
	if (i == sizeof(names) / sizeof(names[0]))
		return sh_usage(c, "gpio");
	/* OUT and OD keep the level readable */
	if (ux_pin_mode(n, modes[i]) != UX_OK) {
		sh_eprintf(c, "gpio: pin %d is input only\n", n);
		return 1;
	}
	return 0;
}

/* waits for an edge or a level on one of the pins (n,n,...), by interrupt
 * so that short pulses count (espux); 0 when it comes, with the pin in
 * $PIN, 1 on timeout or ^C
 */
static int g_wait(struct sh_ctx *c, int argc, char **argv)
{
	static const char *const names[] = { "rise", "fall", "any", "0", "1" };
	int pins[UX_WAIT_PINS];
	char list[64], *tok, *save;
	sh_int ms = -1;
	unsigned i;
	int np = 0, n, pin;
	ux_err_t e;

	if (argc < 3 || argc > 4)
		return sh_usage(c, "gpio");
	if (argc == 4 && sh_arg_int(c, argv[3], &ms))
		return 1;
	for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(argv[2], names[i]); i++)
		;
	if (i == sizeof(names) / sizeof(names[0]))
		return sh_usage(c, "gpio");
	sh_snprintf(list, sizeof(list), "%s", argv[1]);
	for (tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		if (np == UX_WAIT_PINS) {
			sh_eprintf(c, "gpio: %d pins at most\n", UX_WAIT_PINS);
			return 1;
		}
		n = gpio_num(c, tok);
		if (n < 0)
			return 1;
		pins[np++] = n;
	}
	if (!np)
		return sh_usage(c, "gpio");
	/* names[] is in the order of enum ux_wait */
	e = ux_pin_wait(pins, np, i, ms, &pin, brk, c);
	if (e == UX_EBUSY || e == UX_EINVAL || e == UX_ENOMEM) {
		sh_eprintf(c, "gpio: cannot wait on these pins\n");
		return 1;
	}
	if (e != UX_OK)
		return 1;
	sh_setvar_int(c, "PIN", pin);
	return 0;
}

/* ---- pulse lengths and counts ---- */

/* pulse pin 0|1 [timeout_ms]: the length in us of the next pulse at that
 * level (one already there is skipped), timed by interrupts; status 1
 * after the timeout (1 s by default)
 */
static int c_pulse(struct sh_ctx *c, int argc, char **argv)
{
	sh_int lvl, ms = 1000;
	long us;
	int pin;

	if (argc < 3 || argc > 4)
		return sh_usage(c, argv[0]);
	pin = gpio_num(c, argv[1]);
	if (pin < 0 || sh_arg_int(c, argv[2], &lvl) || (argc == 4 && sh_arg_int(c, argv[3], &ms)))
		return 1;
	if ((lvl != 0 && lvl != 1) || ms < 1)
		return sh_usage(c, argv[0]);
	if (ux_pulse(pin, lvl, ms, &us, brk, c) != UX_OK) {
		sh_eprintf(c, "pulse: cannot use pin %d\n", pin);
		return 1;
	}
	if (!us)
		return sh_break(c) ? 130 : 1;
	sh_printf(c, "%ld\n", us);
	return 0;
}


/* count pin ms [rise|fall|any]: the edges seen on the pin during ms
 * milliseconds (rising ones by default): the frequency is count * 1000 /
 * ms. The pulse counter does it where the chip has one (MHz), interrupts
 * otherwise (up to some 10 kHz).
 */
static int c_count(struct sh_ctx *c, int argc, char **argv)
{
	static const char *const names[] = { "rise", "fall", "any" };
	unsigned long n;
	sh_int ms;
	unsigned e = 0;

	if (argc < 3 || argc > 4)
		return sh_usage(c, argv[0]);
	int pin = gpio_num(c, argv[1]);
	if (pin < 0 || sh_arg_int(c, argv[2], &ms))
		return 1;
	if (ms < 1 || ms > 3600000) {
		sh_eprintf(c, "count: 1 to 3600000 ms\n");
		return 1;
	}
	if (argc == 4) {
		for (e = 0; e < 3 && strcmp(argv[3], names[e]); e++)
			;
		if (e == 3)
			return sh_usage(c, argv[0]);
	}
	if (ux_count(pin, ms, (enum ux_edge)e, &n, brk, c) != UX_OK) {
		sh_eprintf(c, "count: no pulse counter or interrupt for pin %d\n", pin);
		return 1;
	}
	if (sh_break(c))
		return 130;
	sh_printf(c, "%lu\n", n);
	return 0;
}

static const struct sh_cmd gpio_sub[] = {
	{ "read",  g_read,  "read n - prints the level of pin n" },
	{ "write", g_write, "write n v - drives pin n to v (0 or 1)" },
	{ "mode",  g_mode,  "mode n in|out|od|up|down|float - direction or pull" },
	{ "wait",  g_wait,  "wait n[,n...] rise|fall|any|0|1 [ms] - until it happens (status 0, pin in $PIN) or ms pass (1)" },
};

static int c_gpio(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, gpio_sub, sizeof(gpio_sub) / sizeof(gpio_sub[0]));
}

/* ---- DHT11 / DHT22 (AM2302) temperature and humidity sensors ---- */

/* dht pin [11|22]: prints the temperature and the humidity in tenths
 * ("215 450": 21.5 C, 45.0 %), also in $TEMP and $HUMIDITY. The sensor
 * needs a pull-up (most modules have one) and 2 s between readings.
 */
static int c_dht(struct sh_ctx *c, int argc, char **argv)
{
	sh_int type = 22;
	ux_err_t e;
	int pin, t, hum;

	if (argc < 2 || argc > 3)
		return sh_usage(c, argv[0]);
	pin = gpio_num(c, argv[1]);
	if (pin < 0 || (argc == 3 && sh_arg_int(c, argv[2], &type)))
		return 1;
	if (type != 11 && type != 22)
		return sh_usage(c, argv[0]);
	e = ux_dht(pin, type, &t, &hum);
	if (e == UX_ETIMEOUT) {
		sh_eprintf(c, "dht: no answer on pin %d\n", pin);
		return 1;
	}
	if (e == UX_EINVAL) {
		sh_eprintf(c, "dht: pin %d is input only\n", pin);
		return 1;
	}
	if (e != UX_OK) {
		sh_eprintf(c, "dht: transmission error, try again in 2 s\n");
		return 1;
	}
	sh_setvar_int(c, "TEMP", t);
	sh_setvar_int(c, "HUMIDITY", hum);
	sh_printf(c, "%d %d\n", t, hum);
	return 0;
}

/* ---- memory ---- */

/* peripheral registers */
#if CONFIG_IDF_TARGET_ESP8266
#define PERIPH_LOW  0x60000000
#define PERIPH_HIGH 0x60002000
#elif CONFIG_IDF_TARGET_ESP32
#define PERIPH_LOW  0x3ff00000
#define PERIPH_HIGH 0x3ff80000
#elif CONFIG_IDF_TARGET_ESP32S2
#define PERIPH_LOW  0x3f400000
#define PERIPH_HIGH 0x3f500000
#elif defined(SOC_PERIPHERAL_LOW)
#define PERIPH_LOW  SOC_PERIPHERAL_LOW
#define PERIPH_HIGH SOC_PERIPHERAL_HIGH
#else	/* ESP32-S3 */
#define PERIPH_LOW  0x60000000
#define PERIPH_HIGH 0x600d1000
#endif

/* RAM (and on ESP-IDF the flash-mapped data) of any width; peripheral
 * registers with 32-bit aligned accesses only, since other accesses
 * would crash the chip
 */
static int mem_ok(unsigned long a, int len, int width)
{
	unsigned long e = a + len - 1;

	if (e < a)
		return 0;
#if CONFIG_IDF_TARGET_ESP8266
	if (IS_DRAM(a) && IS_DRAM(e))
		return 1;
	return width == 4 && !(a & 3) && a >= PERIPH_LOW && e < PERIPH_HIGH;
#else
	if (esp_ptr_byte_accessible((void *)a) && esp_ptr_byte_accessible((void *)e))
		return 1;
	if (esp_ptr_in_drom((void *)a) && esp_ptr_in_drom((void *)e))
		return 1;
	return width == 4 && !(a & 3) && a >= PERIPH_LOW && e < PERIPH_HIGH;
#endif
}

static int addr_arg(struct sh_ctx *c, const char *s, int len, int width, unsigned long *a)
{
	sh_int v;

	if (sh_arg_int(c, s, &v))
		return -1;
	if (!mem_ok(v, len, width)) {
		sh_eprintf(c, "mem: address 0x%lx not accessible%s\n", (unsigned long)v,
		           width == 4 ? "" : " (registers need width 4)");
		return -1;
	}
	*a = v;
	return 0;
}

static int width_arg(struct sh_ctx *c, int argc, char **argv, int i, int *w)
{
	sh_int v = 4;

	if (argc > i && sh_arg_int(c, argv[i], &v))
		return -1;
	if (v != 1 && v != 2 && v != 4) {
		sh_eprintf(c, "width must be 1, 2 or 4\n");
		return -1;
	}
	*w = v;
	return 0;
}

static int m_read(struct sh_ctx *c, int argc, char **argv)
{
	unsigned long a, v;
	int w;

	if (argc < 2 || argc > 3 || width_arg(c, argc, argv, 2, &w))
		return sh_usage(c, "mem");
	if (addr_arg(c, argv[1], w, w, &a))
		return 1;
	v = w == 1 ? *(volatile uint8_t *)a : w == 2 ? *(volatile uint16_t *)a : *(volatile uint32_t *)a;
	sh_printf(c, "0x%0*lx\n", w * 2, v);
	return 0;
}

static int m_write(struct sh_ctx *c, int argc, char **argv)
{
	unsigned long a;
	sh_int v;
	int w;

	if (argc < 3 || argc > 4 || width_arg(c, argc, argv, 3, &w))
		return sh_usage(c, "mem");
	if (addr_arg(c, argv[1], w, w, &a) || sh_arg_int(c, argv[2], &v))
		return 1;
	if (w == 1)
		*(volatile uint8_t *)a = v;
	else if (w == 2)
		*(volatile uint16_t *)a = v;
	else
		*(volatile uint32_t *)a = v;
	return 0;
}

static int m_dump(struct sh_ctx *c, int argc, char **argv)
{
	unsigned char buf[16];
	unsigned long a;
	sh_int len = 64;
	int n, i;

	if (argc < 2 || argc > 3 || (argc == 3 && sh_arg_int(c, argv[2], &len)) || len < 1)
		return sh_usage(c, "mem");
	if (addr_arg(c, argv[1], len, 1, &a))
		return 1;
	for (; len > 0 && !sh_break(c); a += n, len -= n) {
		n = len < 16 ? len : 16;
		for (i = 0; i < n; i++)
			buf[i] = ((volatile uint8_t *)a)[i];
		sh_hexdump(c, a, buf, n);
	}
	return 0;
}

static const struct sh_cmd mem_sub[] = {
	{ "read",  m_read,  "read addr [width] - width 1, 2 or 4 (default)" },
	{ "write", m_write, "write addr value [width]" },
	{ "dump",  m_dump,  "dump addr [len]" },
};

static int c_mem(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, mem_sub, sizeof(mem_sub) / sizeof(mem_sub[0]));
}

static int c_peek(struct sh_ctx *c, int argc, char **argv)
{
	unsigned long a;

	if (argc != 2)
		return sh_usage(c, argv[0]);
	if (addr_arg(c, argv[1], 1, 1, &a))
		return 1;
	sh_printf(c, "%u\n", *(volatile uint8_t *)a);
	return 0;
}

static int c_poke(struct sh_ctx *c, int argc, char **argv)
{
	unsigned long a;
	sh_int v;

	if (argc != 3)
		return sh_usage(c, argv[0]);
	if (addr_arg(c, argv[1], 1, 1, &a) || sh_arg_int(c, argv[2], &v))
		return 1;
	*(volatile uint8_t *)a = v;
	return 0;
}

/* ---- system ---- */

static int c_heap(struct sh_ctx *c, int argc, char **argv)
{
	sh_printf(c, "free %u, lowest %u", (unsigned)esp_get_free_heap_size(),
	          (unsigned)esp_get_minimum_free_heap_size());
#if !CONFIG_IDF_TARGET_ESP8266
	sh_printf(c, ", largest block %u", (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
#endif
	sh_puts(c, "\n");
	return 0;
}

static int c_reboot(struct sh_ctx *c, int argc, char **argv)
{
	esp_restart();
	return 0;
}

/* deepsleep seconds [pin level]: the board restarts when the time is over
 * (0: no timer) or when the pin reaches the level, running autorun again
 */
static int c_deepsleep(struct sh_ctx *c, int argc, char **argv)
{
	sh_int s, lvl = 0;
	int pin = -1;

	if ((argc != 2 && argc != 4) || sh_arg_int(c, argv[1], &s) || s < 0)
		return sh_usage(c, argv[0]);
	if (argc == 4 && ((pin = gpio_num(c, argv[2])) < 0 || sh_arg_int(c, argv[3], &lvl)))
		return 1;
#if CONFIG_IDF_TARGET_ESP8266
	/* only the timer, with GPIO16 wired to RST */
	if (pin >= 0 || !s) {
		sh_eprintf(c, "deepsleep: only a time on the ESP8266 (GPIO16 wired to RST)\n");
		return 1;
	}
	vTaskDelay(pdMS_TO_TICKS(50));
	esp_deep_sleep((uint64_t)s * 1000000);
#else
	if (!s && pin < 0) {
		sh_eprintf(c, "deepsleep: a time or a pin is needed to wake up\n");
		return 1;
	}
	esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
	if (s)
		esp_sleep_enable_timer_wakeup((uint64_t)s * 1000000);
	if (pin >= 0) {
#if SOC_PM_SUPPORT_EXT0_WAKEUP
		if (esp_sleep_enable_ext0_wakeup(pin, lvl != 0) != ESP_OK) {
			sh_eprintf(c, "deepsleep: pin %d cannot wake the chip (RTC pins only)\n", pin);
			return 1;
		}
#elif SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
		if (esp_deep_sleep_enable_gpio_wakeup(1ULL << pin, lvl ? ESP_GPIO_WAKEUP_GPIO_HIGH : ESP_GPIO_WAKEUP_GPIO_LOW) != ESP_OK) {
			sh_eprintf(c, "deepsleep: pin %d cannot wake the chip\n", pin);
			return 1;
		}
#else
		sh_eprintf(c, "deepsleep: no pin can wake this chip\n");
		return 1;
#endif
	}
	/* lets the last output leave */
	vTaskDelay(pdMS_TO_TICKS(50));
	esp_deep_sleep_start();
#endif
	return 0;
}

/* bootreason: why the board started, also in $BOOTREASON */
static int c_bootreason(struct sh_ctx *c, int argc, char **argv)
{
	const char *s;

	switch (esp_reset_reason()) {
	case ESP_RST_POWERON:  s = "poweron"; break;
	case ESP_RST_EXT:      s = "reset"; break;
	case ESP_RST_SW:       s = "software"; break;
	case ESP_RST_PANIC:    s = "panic"; break;
	case ESP_RST_INT_WDT:
	case ESP_RST_TASK_WDT:
	case ESP_RST_WDT:      s = "watchdog"; break;
	case ESP_RST_BROWNOUT: s = "brownout"; break;
	case ESP_RST_DEEPSLEEP:
#if CONFIG_IDF_TARGET_ESP8266
		s = "timer";
#else
		switch (esp_sleep_get_wakeup_cause()) {
		case ESP_SLEEP_WAKEUP_TIMER: s = "timer"; break;
		case ESP_SLEEP_WAKEUP_EXT0:
		case ESP_SLEEP_WAKEUP_EXT1:
		case ESP_SLEEP_WAKEUP_GPIO:  s = "pin"; break;
		default:                     s = "deepsleep"; break;
		}
#endif
		break;
	default:               s = "unknown"; break;
	}
	sh_setvar(c, "BOOTREASON", s);
	sh_printf(c, "%s\n", s);
	return 0;
}

SH_CMD_TABLE(esp_cmds,
#if CONFIG_ESH_CMD_WIFI
	{ "wifi",   c_wifi,   "wifi connect|status|scan|off ... - Wi-Fi network" },
#endif
	{ "ip",     c_ip,     "ip - prints the address, also in $IP" },
	{ "ntp",    c_ntp,    "ntp [server | off] - sets the clock from a time server, shows its state" },
	{ "passwd", c_passwd, "passwd [-r|password] - shows or sets the telnet password (-r: random)" },
	{ "gpio",   c_gpio,   "gpio read|write|mode n ... - pins" },
	{ "mem",    c_mem,    "mem read|write|dump addr ... - memory and registers" },
	{ "peek",   c_peek,   "peek addr - read a byte (decimal)" },
	{ "poke",   c_poke,   "poke addr value - write a byte" },
	{ "heap",   c_heap,   "heap - free memory" },
	{ "reboot", c_reboot, "reboot - restarts the board" },
	{ "pulse", c_pulse, "pulse pin 0|1 [timeout_ms] - length in us of the next pulse at that level" },
	{ "count", c_count, "count pin ms [rise|fall|any] - edges seen during ms milliseconds" },
	{ "dht", c_dht, "dht pin [11|22] - temperature and humidity in tenths, also in $TEMP and $HUMIDITY" },
	{ "deepsleep", c_deepsleep, "deepsleep seconds [pin level] - sleeps until the time is over or the pin is at level" },
	{ "bootreason", c_bootreason, "bootreason - poweron, reset, software, panic, watchdog, brownout, timer, pin" },
);

void esp_cmds_register(void)
{
	ux_hw_init();
#if CONFIG_ESH_CONSOLE_UART
	/* the console's UART0 pins, out of the commands' reach */
#if CONFIG_IDF_TARGET_ESP8266
	ux_pin_reserve(1ULL << 1 | 1ULL << 3);
#else
	ux_pin_reserve(1ULL << U0TXD_GPIO_NUM | 1ULL << U0RXD_GPIO_NUM);
#endif
#endif
	sh_register(&esp_cmds);
	esh_fs_register();
	esh_hw_register();
	esh_jobs_register();
	esh_bt_register();
}
