/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK commands, acting on what the
 * application set up:
 *
 *   wifi connect [ssid [password]] | status | scan | off | forget
 *   ip, ntp [server | sync | off]
 *   telnetpw [-r | password]
 *   gpio read n | write n v | mode n in|out|od|up|down|float
 *   gpio wait n[,n...] rise|fall|any|0|1 [ms]
 *   pulse pin 0|1 [timeout_ms], count pin ms [rise|fall|any]
 *   dht pin [11|22]
 *   deepsleep seconds [pin level], bootreason
 *   mem read addr [width] | write addr value [width] | dump addr [len]
 *   peek addr, poke addr value
 *   free, reboot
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
#include "espux_rtos.h"
#include "espux_sys.h"
#include "espux_hw.h"
#include "espux_net.h"
#include "esh.h"
#include "esh_priv.h"
#include "sh_port.h"

/* the break of the waiting espux calls: ^C in the shell */
static int brk(void *arg)
{
	return esh_break(arg);
}

/* ---- network, where espux has one ---- */

#if UX_HAVE_NET

/* ip: the address, also in $IP; status 1 without */
static int c_ip(struct esh_ctx *c, int argc, char **argv)
{
	uint32_t a = ux_net_ip(0);
	char ip[16];

	ux_ip_str(ip, a);
	esh_setvar(c, "IP", a ? ip : "");
	if (a)
		esh_printf(c, "%s\n", ip);
	return !a;
}

#if CONFIG_ESH_CMD_WIFI

static int w_connect(struct esh_ctx *c, int argc, char **argv)
{
	char ip[16];
	ux_err_t e;

	if (argc > 3)
		return esh_usage(c, "wifi");
	/* no network given: the saved one, after "wifi off" for instance */
	e = ux_wifi_join(argc > 1 ? argv[1] : NULL, argc == 3 ? argv[2] : NULL);
	if (e == UX_EBUSY) {
		esh_eprintf(c, "wifi: not started by the application\n");
		return 1;
	}
	if (e == UX_ENOENT) {
		esh_eprintf(c, "wifi: no saved network\n");
		return 1;
	}
	if (e != UX_OK) {
		esh_eprintf(c, "wifi: invalid settings\n");
		return 1;
	}
	if (ux_net_wait(20000, brk, c) != UX_OK || !ux_net_ip(1)) {
		esh_eprintf(c, "wifi: no address yet\n");
		return 1;
	}
	ux_ip_str(ip, ux_net_ip(1));
	esh_printf(c, "connected, ip %s\n", ip);
	esh_setvar(c, "WIFI_IP", ip);
	return 0;
}

static int w_status(struct esh_ctx *c, int argc, char **argv)
{
	uint32_t a = ux_net_ip(1);
	struct ux_wifi_info i;
	unsigned char m[6];
	char ip[16], mac[18] = "";

	ux_ip_str(ip, a);
	/* the board's MAC address, also when it cannot join: to tell it */
	if (ux_wifi_mac(m) == UX_OK)
		esh_snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
		         m[0], m[1], m[2], m[3], m[4], m[5]);
	if (ux_wifi_info(&i) != UX_OK || !i.ssid[0])
		esh_printf(c, "no network");
	else if (i.connected)
		esh_printf(c, "connected to %s, channel %d, rssi %d dBm, ip %s",
		          i.ssid, i.channel, i.rssi, ip);
	else if (i.on)
		esh_printf(c, "joining %s", i.ssid);
	else
		esh_printf(c, "off, saved network %s", i.ssid);
	esh_printf(c, "%s%s\n", *mac ? ", mac " : "", mac);
	esh_setvar(c, "WIFI_IP", a ? ip : "");
	esh_setvar(c, "WIFI_MAC", mac);
	return a ? 0 : 1;
}

static int w_scan(struct esh_ctx *c, int argc, char **argv)
{
	struct ux_wifi_ap *ap = calloc(32, sizeof(*ap));
	int n, i;

	if (!ap)
		return 1;
	n = ux_wifi_scan(ap, 32);
	if (n < 0)
		esh_eprintf(c, "wifi: scan failed (no station started?)\n");
	for (i = 0; i < n; i++)
		esh_printf(c, "%4d dBm  ch %2d  %-9s  %s\n", ap[i].rssi, ap[i].channel,
		          ap[i].auth, ap[i].ssid);
	free(ap);
	return n < 0;
}

/* stops the radio, which started keeps the chip awake even unconnected;
 * the network stays saved for "wifi connect" and the next boots
 */
static int w_off(struct esh_ctx *c, int argc, char **argv)
{
	ux_wifi_stop();
	return 0;
}

/* leaves the network, forgets it, and stops the radio */
static int w_forget(struct esh_ctx *c, int argc, char **argv)
{
	ux_wifi_leave(1);
	ux_wifi_stop();
	return 0;
}

static const struct esh_subcmd wifi_sub[] = {
	{ "connect", w_connect, "connect [ssid [password]] - join a network, kept for the next boots, or the saved one" },
	{ "status",  w_status,  "status - shows the connection and the MAC address, sets $WIFI_IP and $WIFI_MAC" },
	{ "scan",    w_scan,    "scan - lists the networks around" },
	{ "off",     w_off,     "off - stops the radio, the network kept for \"connect\" and the next boots" },
	{ "forget",  w_forget,  "forget - leaves the network, forgets it and stops the radio" },
};

static int c_wifi(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}
#endif

/* ---- NTP ---- */

/* ntp [server | sync | off]: starting waits up to 15 s for the clock to
 * be set, sync as long for a new answer
 */
static int c_ntp(struct esh_ctx *c, int argc, char **argv)
{
	const char *name;

	if (argc > 2)
		return esh_usage(c, argv[0]);
	if (argc == 2 && !strcmp(argv[1], "off")) {
		ux_ntp_stop();
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "sync")) {
		switch (ux_ntp_sync(15000, brk, c)) {
		case UX_OK:
			return 0;
		case UX_EBUSY:
			esh_eprintf(c, "ntp: %s\n", ux_ntp_server() ? "no network" : "off");
			return 1;
		case UX_EINTR:
			return 1;
		default:
			esh_eprintf(c, "ntp: no answer\n");
			return 1;
		}
	}
	if (argc == 2) {
		if (ux_ntp_start(argv[1]) != UX_OK)
			return esh_usage(c, argv[0]);
		if (ux_time_wait(15000, brk, c) != UX_OK) {
			esh_eprintf(c, "ntp: no answer yet, still trying\n");
			return 1;
		}
		return 0;
	}
	name = ux_ntp_server();
	if (!name) {
		esh_puts(c, "ntp: off\n");
		return 1;
	}
	esh_printf(c, "ntp: %s, %s\n", name,
		  ux_time_set() ? "the clock is set" : "the clock is not set yet");
	return !ux_time_set();
}
#endif

/* ---- telnet password ---- */

static int c_telnetpw(struct esh_ctx *c, int argc, char **argv)
{
	const char *pw = esh_password();
	int r;

	if (!pw) {
		esh_eprintf(c, "telnetpw: no telnet password\n");
		return 1;
	}
	/* the password alone, for "$(telnetpw)" */
	if (argc == 1) {
		esh_printf(c, "%s\n", pw);
		return 0;
	}
	if (argc != 2)
		return esh_usage(c, argv[0]);
	pw = strcmp(argv[1], "-r") ? argv[1] : esh_random_password();
	r = esh_set_password(pw);
	if (r < 0) {
		esh_eprintf(c, "telnetpw: 1 to 31 characters, without spaces\n");
		return 1;
	}
	esh_printf(c, "%s\n", pw);
	if (r)
		esh_eprintf(c, "telnetpw: kept until the restart only (no NVS)\n");
	return 0;
}

/* ---- GPIO ---- */

static int gpio_num(struct esh_ctx *c, const char *s)
{
	esh_int n;

	if (esh_arg_int(c, s, &n))
		return -1;
	/* espux refuses the flash, PSRAM and the board's devices */
	if (!ux_pin_ok(n)) {
		esh_eprintf(c, "gpio: invalid or reserved pin %s\n", s);
		return -1;
	}
	return n;
}

static int g_read(struct esh_ctx *c, int argc, char **argv)
{
	int n;

	if (argc != 2)
		return esh_usage(c, "gpio");
	n = gpio_num(c, argv[1]);
	if (n < 0)
		return 1;
	esh_printf(c, "%d\n", ux_pin_read(n));
	return 0;
}

static int g_write(struct esh_ctx *c, int argc, char **argv)
{
	esh_int v;
	int n;

	if (argc != 3)
		return esh_usage(c, "gpio");
	n = gpio_num(c, argv[1]);
	if (n < 0 || esh_arg_int(c, argv[2], &v))
		return 1;
	if (ux_pin_write(n, v != 0) != UX_OK) {
		esh_eprintf(c, "gpio: pin %d is input only\n", n);
		return 1;
	}
	return 0;
}

static int g_mode(struct esh_ctx *c, int argc, char **argv)
{
	static const char *const names[] = { "in", "out", "od", "up", "down", "float" };
	static const enum ux_mode modes[] = { UX_IN, UX_OUT, UX_OD, UX_UP, UX_DOWN, UX_FLOAT };
	unsigned i;
	int n;

	if (argc != 3)
		return esh_usage(c, "gpio");
	n = gpio_num(c, argv[1]);
	if (n < 0)
		return 1;
	for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(argv[2], names[i]); i++)
		;
	if (i == sizeof(names) / sizeof(names[0]))
		return esh_usage(c, "gpio");
	/* OUT and OD keep the level readable */
	if (ux_pin_mode(n, modes[i]) != UX_OK) {
		esh_eprintf(c, "gpio: pin %d is input only\n", n);
		return 1;
	}
	return 0;
}

/* waits for an edge or a level on one of the pins (n,n,...), by interrupt
 * so that short pulses count (espux); 0 when it comes, with the pin in
 * $PIN, 1 on timeout or ^C
 */
static int g_wait(struct esh_ctx *c, int argc, char **argv)
{
	static const char *const names[] = { "rise", "fall", "any", "0", "1" };
	int pins[UX_WAIT_PINS];
	char list[64], *tok, *save;
	esh_int ms = -1;
	unsigned i;
	int np = 0, n, pin;
	ux_err_t e;

	if (argc < 3 || argc > 4)
		return esh_usage(c, "gpio");
	if (argc == 4 && esh_arg_int(c, argv[3], &ms))
		return 1;
	for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(argv[2], names[i]); i++)
		;
	if (i == sizeof(names) / sizeof(names[0]))
		return esh_usage(c, "gpio");
	esh_snprintf(list, sizeof(list), "%s", argv[1]);
	for (tok = strtok_r(list, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		if (np == UX_WAIT_PINS) {
			esh_eprintf(c, "gpio: %d pins at most\n", UX_WAIT_PINS);
			return 1;
		}
		n = gpio_num(c, tok);
		if (n < 0)
			return 1;
		pins[np++] = n;
	}
	if (!np)
		return esh_usage(c, "gpio");
	/* names[] is in the order of enum ux_wait */
	e = ux_pin_wait(pins, np, i, ms, &pin, brk, c);
	if (e == UX_EBUSY || e == UX_EINVAL || e == UX_ENOMEM) {
		esh_eprintf(c, "gpio: cannot wait on these pins\n");
		return 1;
	}
	if (e != UX_OK)
		return 1;
	esh_setvar_int(c, "PIN", pin);
	return 0;
}

/* ---- pulse lengths and counts ---- */

/* pulse pin 0|1 [timeout_ms]: the length in us of the next pulse at that
 * level (one already there is skipped), timed by interrupts; status 1
 * after the timeout (1 s by default)
 */
static int c_pulse(struct esh_ctx *c, int argc, char **argv)
{
	esh_int lvl, ms = 1000;
	long us;
	int pin;

	if (argc < 3 || argc > 4)
		return esh_usage(c, argv[0]);
	pin = gpio_num(c, argv[1]);
	if (pin < 0 || esh_arg_int(c, argv[2], &lvl) || (argc == 4 && esh_arg_int(c, argv[3], &ms)))
		return 1;
	if ((lvl != 0 && lvl != 1) || ms < 1)
		return esh_usage(c, argv[0]);
	if (ux_pulse(pin, lvl, ms, &us, brk, c) != UX_OK) {
		esh_eprintf(c, "pulse: cannot use pin %d\n", pin);
		return 1;
	}
	if (!us)
		return esh_break(c) ? 130 : 1;
	esh_printf(c, "%ld\n", us);
	return 0;
}


/* count pin ms [rise|fall|any]: the edges seen on the pin during ms
 * milliseconds (rising ones by default): the frequency is count * 1000 /
 * ms. The pulse counter does it where the chip has one (MHz), interrupts
 * otherwise (up to some 10 kHz).
 */
static int c_count(struct esh_ctx *c, int argc, char **argv)
{
	static const char *const names[] = { "rise", "fall", "any" };
	unsigned long n;
	esh_int ms;
	unsigned e = 0;

	if (argc < 3 || argc > 4)
		return esh_usage(c, argv[0]);
	int pin = gpio_num(c, argv[1]);
	if (pin < 0 || esh_arg_int(c, argv[2], &ms))
		return 1;
	if (ms < 1 || ms > 3600000) {
		esh_eprintf(c, "count: 1 to 3600000 ms\n");
		return 1;
	}
	if (argc == 4) {
		for (e = 0; e < 3 && strcmp(argv[3], names[e]); e++)
			;
		if (e == 3)
			return esh_usage(c, argv[0]);
	}
	if (ux_count(pin, ms, (enum ux_edge)e, &n, brk, c) != UX_OK) {
		esh_eprintf(c, "count: no pulse counter or interrupt for pin %d\n", pin);
		return 1;
	}
	if (esh_break(c))
		return 130;
	esh_printf(c, "%lu\n", n);
	return 0;
}

static const struct esh_subcmd gpio_sub[] = {
	{ "read",  g_read,  "read n - prints the level of pin n" },
	{ "write", g_write, "write n v - drives pin n to v (0 or 1)" },
	{ "mode",  g_mode,  "mode n in|out|od|up|down|float - direction or pull" },
	{ "wait",  g_wait,  "wait n[,n...] rise|fall|any|0|1 [ms] - until it happens (status 0, pin in $PIN) or ms pass (1)" },
};

static int c_gpio(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

/* ---- DHT11 / DHT22 (AM2302) temperature and humidity sensors ---- */

/* dht pin [11|22]: prints the temperature and the humidity in tenths
 * ("215 450": 21.5 C, 45.0 %), also in $TEMP and $HUMIDITY. The sensor
 * needs a pull-up (most modules have one) and 2 s between readings.
 */
/* ws2812 pin color...: the colours of a chain of WS2812 LEDs, the first
 * LED first, each RRGGBB in hex (# or 0x before allowed), N*RRGGBB for
 * N LEDs of that colour; sent G, R, B
 */
#define WS_LEDS 300
static int c_ws2812(struct esh_ctx *c, int argc, char **argv)
{
	static uint8_t buf[WS_LEDS * 3];
	unsigned long rgb, rep;
	int pin, len = 0, i;
	char *s, *e;

	if (argc < 3)
		return esh_usage(c, argv[0]);
	pin = gpio_num(c, argv[1]);
	if (pin < 0)
		return 1;
	for (i = 2; i < argc; i++) {
		s = argv[i];
		rep = 1;
		if (strchr(s, '*')) {
			rep = strtoul(s, &e, 10);
			if (e == s || *e != '*')
				goto bad;
			s = e + 1;
		}
		if (*s == '#')
			s++;
		else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
			s += 2;
		rgb = strtoul(s, &e, 16);
		if (e == s || *e || e - s > 6)
			goto bad;
		if (rep > (sizeof(buf) - len) / 3) {
			esh_eprintf(c, "ws2812: at most %d LEDs\n", WS_LEDS);
			return 1;
		}
		while (rep--) {
			buf[len++] = rgb >> 8;
			buf[len++] = rgb >> 16;
			buf[len++] = rgb;
		}
	}
	if (ux_ws2812(pin, buf, len) != UX_OK) {
		esh_eprintf(c, "ws2812: pin %d unusable\n", pin);
		return 1;
	}
	return 0;
bad:
	esh_eprintf(c, "ws2812: bad color '%s' (RRGGBB or N*RRGGBB)\n", argv[i]);
	return 1;
}

static int c_dht(struct esh_ctx *c, int argc, char **argv)
{
	esh_int type = 22;
	ux_err_t e;
	int pin, t, hum;

	if (argc < 2 || argc > 3)
		return esh_usage(c, argv[0]);
	pin = gpio_num(c, argv[1]);
	if (pin < 0 || (argc == 3 && esh_arg_int(c, argv[2], &type)))
		return 1;
	if (type != 11 && type != 22)
		return esh_usage(c, argv[0]);
	e = ux_dht(pin, type, &t, &hum);
	if (e == UX_ETIMEOUT) {
		esh_eprintf(c, "dht: no answer on pin %d\n", pin);
		return 1;
	}
	if (e == UX_EINVAL) {
		esh_eprintf(c, "dht: pin %d is input only\n", pin);
		return 1;
	}
	if (e != UX_OK) {
		esh_eprintf(c, "dht: transmission error, try again in 2 s\n");
		return 1;
	}
	esh_setvar_int(c, "TEMP", t);
	esh_setvar_int(c, "HUMIDITY", hum);
	esh_printf(c, "%d %d\n", t, hum);
	return 0;
}

/* ---- memory ---- */

static int addr_arg(struct esh_ctx *c, const char *s, int len, int width, unsigned long *a)
{
	esh_int v;

	if (esh_arg_int(c, s, &v))
		return -1;
	/* RAM, mapped flash, registers with 32-bit accesses (espux) */
	if (!ux_mem_ok(v, len, width, 0)) {
		esh_eprintf(c, "mem: address 0x%lx not accessible%s\n", (unsigned long)v,
		           width == 4 ? "" : " (registers need width 4)");
		return -1;
	}
	*a = v;
	return 0;
}

static int width_arg(struct esh_ctx *c, int argc, char **argv, int i, int *w)
{
	esh_int v = 4;

	if (argc > i && esh_arg_int(c, argv[i], &v))
		return -1;
	if (v != 1 && v != 2 && v != 4) {
		esh_eprintf(c, "width must be 1, 2 or 4\n");
		return -1;
	}
	*w = v;
	return 0;
}

static int m_read(struct esh_ctx *c, int argc, char **argv)
{
	unsigned long a, v;
	int w;

	if (argc < 2 || argc > 3 || width_arg(c, argc, argv, 2, &w))
		return esh_usage(c, "mem");
	if (addr_arg(c, argv[1], w, w, &a))
		return 1;
	v = w == 1 ? *(volatile uint8_t *)a : w == 2 ? *(volatile uint16_t *)a : *(volatile uint32_t *)a;
	esh_printf(c, "0x%0*lx\n", w * 2, v);
	return 0;
}

static int m_write(struct esh_ctx *c, int argc, char **argv)
{
	unsigned long a;
	esh_int v;
	int w;

	if (argc < 3 || argc > 4 || width_arg(c, argc, argv, 3, &w))
		return esh_usage(c, "mem");
	if (addr_arg(c, argv[1], w, w, &a) || esh_arg_int(c, argv[2], &v))
		return 1;
	if (w == 1)
		*(volatile uint8_t *)a = v;
	else if (w == 2)
		*(volatile uint16_t *)a = v;
	else
		*(volatile uint32_t *)a = v;
	return 0;
}

static int m_dump(struct esh_ctx *c, int argc, char **argv)
{
	unsigned char buf[16];
	unsigned long a;
	esh_int len = 64;
	int n, i;

	if (argc < 2 || argc > 3 || (argc == 3 && esh_arg_int(c, argv[2], &len)) || len < 1)
		return esh_usage(c, "mem");
	if (addr_arg(c, argv[1], len, 1, &a))
		return 1;
	for (; len > 0 && !esh_break(c); a += n, len -= n) {
		n = len < 16 ? len : 16;
		for (i = 0; i < n; i++)
			buf[i] = ((volatile uint8_t *)a)[i];
		esh_hexdump(c, a, buf, n);
	}
	return 0;
}

static const struct esh_subcmd mem_sub[] = {
	{ "read",  m_read,  "read addr [width] - width 1, 2 or 4 (default)" },
	{ "write", m_write, "write addr value [width]" },
	{ "dump",  m_dump,  "dump addr [len]" },
};

static int c_mem(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

static int c_peek(struct esh_ctx *c, int argc, char **argv)
{
	unsigned long a;

	if (argc != 2)
		return esh_usage(c, argv[0]);
	if (addr_arg(c, argv[1], 1, 1, &a))
		return 1;
	esh_printf(c, "%u\n", *(volatile uint8_t *)a);
	return 0;
}

static int c_poke(struct esh_ctx *c, int argc, char **argv)
{
	unsigned long a;
	esh_int v;

	if (argc != 3)
		return esh_usage(c, argv[0]);
	if (addr_arg(c, argv[1], 1, 1, &a) || esh_arg_int(c, argv[2], &v))
		return 1;
	*(volatile uint8_t *)a = v;
	return 0;
}

/* ---- system ---- */

/* free: the memory left in each pool (internal RAM, PSRAM...), in kB
 * with the least free since the start and the largest block when the
 * platform tells; $FREE gets the total free in bytes
 */
static void kb(struct esh_ctx *c, unsigned long v)
{
	if (v)
		esh_printf(c, " %9lu", (v + 512) / 1024);
	else
		esh_printf(c, " %9s", "-");
}

static int c_free(struct esh_ctx *c, int argc, char **argv)
{
	struct ux_heap h[4];
	unsigned long sum = 0;
	int n, i;

	if (argc != 1)
		return esh_usage(c, argv[0]);
	n = ux_heap_info(h, 4);
	esh_printf(c, "%-10s %9s %9s %9s %9s\n", "kB", "total", "free", "lowest", "largest");
	for (i = 0; i < n; i++) {
		esh_printf(c, "%-10s", h[i].name);
		kb(c, h[i].total);
		kb(c, h[i].free);
		kb(c, h[i].lowest);
		kb(c, h[i].largest);
		esh_puts(c, "\n");
		sum += h[i].free;
	}
	esh_setvar_int(c, "FREE", sum);
	return 0;
}

static int c_reboot(struct esh_ctx *c, int argc, char **argv)
{
	ux_restart();
	return 0;
}

/* deepsleep seconds [pin level]: the board restarts when the time is over
 * (0: no timer) or when the pin reaches the level, running autorun again
 */
static int c_deepsleep(struct esh_ctx *c, int argc, char **argv)
{
	esh_int s, lvl = 0;
	int pin = -1;

	if ((argc != 2 && argc != 4) || esh_arg_int(c, argv[1], &s) || s < 0)
		return esh_usage(c, argv[0]);
	if (argc == 4 && ((pin = gpio_num(c, argv[2])) < 0 || esh_arg_int(c, argv[3], &lvl)))
		return 1;
	/* lets the last output leave */
	esh_port_sleep_ms(50);
	switch (ux_deep_sleep(s, pin, lvl)) {
	case UX_ENOTSUP:
		esh_eprintf(c, "deepsleep: not here (the ESP8266 has only a timer, with GPIO16 wired to RST)\n");
		break;
	case UX_EINVAL:
		if (pin >= 0)
			esh_eprintf(c, "deepsleep: pin %d cannot wake the chip\n", pin);
		else
			esh_eprintf(c, "deepsleep: a time or a pin is needed to wake up\n");
		break;
	}
	return 1;
}

/* cpu freq [get | list | set mhz|min|max]: the CPU's clock in MHz, min
 * and max being the first and the last listed (a range's bounds). Where
 * it cannot change, "list" shows nothing and "set" changes nothing; "get"
 * says 0 when the board does not tell.
 */
static int cpu_c_freq(struct esh_ctx *c, int argc, char **argv)
{
	int f[8], n, range, i;
	esh_int v;

	if (argc == 1 || (argc == 2 && !strcmp(argv[1], "get"))) {
		esh_printf(c, "%d\n", ux_cpu_freq());
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "list")) {
		n = ux_cpu_freqs(f, 8, &range);
		if (range && n >= 2)
			esh_printf(c, "%d-%d\n", f[0], f[1]);
		else
			for (i = 0; i < n; i++)
				esh_printf(c, "%d%c", f[i], i + 1 < n ? ' ' : '\n');
		return 0;
	}
	if (argc != 3 || strcmp(argv[1], "set"))
		return esh_usage(c, "cpu");
	if (!strcmp(argv[2], "min") || !strcmp(argv[2], "max")) {
		n = ux_cpu_freqs(f, 8, &range);
		if (!n)
			return 0;
		v = argv[2][1] == 'i' ? f[0] : f[range ? 1 : n - 1];
	} else if (esh_arg_int(c, argv[2], &v))
		return 1;
	if (v < 1 || v > 10000 || ux_cpu_freq_set(v) == UX_EINVAL) {
		esh_eprintf(c, "cpu: no %s MHz here (\"cpu freq list\")\n", argv[2]);
		return 1;
	}
	return 0;
}

static const struct esh_subcmd cpu_sub[] = {
	{ "freq", cpu_c_freq, "freq [get | list | set mhz|min|max] - the clock in MHz: now, those possible, "
	                      "a new one" },
};

static int c_cpu(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

/* power [get | list | set mode]: the power mode, by name, in the order
 * of UX_POWER_*. Where there is none, "get" says nothing, "list" shows
 * nothing and "set" changes nothing.
 */
static const char *const power_names[UX_POWER_MODES] = { "on", "modem", "modem-max", "light" };

#if CONFIG_ESH_DEBUG_SLEEP
/* -v: the idle task's passes in light mode since the last -v, by what
 * the SDK decided (ux_power_sleeps()), and whether the buttons' polls
 * run (they keep the chip awake)
 */
static void power_sleeps(struct esh_ctx *c)
{
	static const char *const kinds[UX_SLEEP_KINDS] = {
		"wifi-lock", "task-ready", "rtos-soon", "timer-soon",
		"to-rtos", "to-timer", "real-sleep", "hw-reject" };
	unsigned long n[UX_SLEEP_KINDS];
	unsigned long long us[UX_SLEEP_KINDS];
	int i, k = ux_power_sleeps(n, us);

	esh_printf(c, "%-12s %10s %10s\n", "idle", "passes", "ms");
	for (i = 0; i < k; i++)
		esh_printf(c, "%-12s %10lu %10lu\n", kinds[i], n[i], (unsigned long)(us[i] / 1000));
	esh_printf(c, "button timer %s\n", esh_buttons_polling() ? "running" : "stopped");
}
#endif

static int power_c_get(struct esh_ctx *c, int argc, char **argv)
{
	int m = ux_power();

#if CONFIG_ESH_DEBUG_SLEEP
	if (argc == 2 && !strcmp(argv[1], "-v")) {
		if (m >= 0)
			esh_printf(c, "%s\n", power_names[m]);
		power_sleeps(c);
		return 0;
	}
#endif
	(void)argv;
	if (argc != 1)
		return esh_usage(c, "power");
	if (m >= 0)
		esh_printf(c, "%s\n", power_names[m]);
	return 0;
}

static int power_c_list(struct esh_ctx *c, int argc, char **argv)
{
	unsigned b = ux_power_modes();
	int i, n = 0;

	(void)argv;
	if (argc != 1)
		return esh_usage(c, "power");
	for (i = 0; i < UX_POWER_MODES; i++)
		if (b & (1U << i))
			esh_printf(c, "%s%s", n++ ? " " : "", power_names[i]);
	if (n)
		esh_write(c, 1, "\n", 1);
	return 0;
}

static int power_c_set(struct esh_ctx *c, int argc, char **argv)
{
	int i;

	if (argc != 2)
		return esh_usage(c, "power");
	for (i = 0; i < UX_POWER_MODES && strcmp(argv[1], power_names[i]); i++)
		;
	switch (i < UX_POWER_MODES ? ux_power_set(i) : ux_power_modes() ? UX_EINVAL : UX_ENOTSUP) {
	case UX_OK:
	case UX_ENOTSUP:
		return 0;
	case UX_EINVAL:
		esh_eprintf(c, "power: no mode \"%s\" here (\"power list\")\n", argv[1]);
		return 1;
	default:
		esh_eprintf(c, "power: Wi-Fi refused \"%s\"\n", argv[1]);
		return 1;
	}
}

static const struct esh_subcmd power_sub[] = {
#if CONFIG_ESH_DEBUG_SLEEP
	{ "get",  power_c_get,  "get [-v] - the current mode (-v: the idle sleeps since the last -v)" },
#else
	{ "get",  power_c_get,  "get - the current mode" },
#endif
	{ "list", power_c_list, "list - the modes, the most responsive first" },
	{ "set",  power_c_set,  "set mode - on, modem, modem-max or light: until a restart" },
};

static int c_power(struct esh_ctx *c, int argc, char **argv)
{
	if (argc == 1)
		return power_c_get(c, argc, argv);
	return esh_subcmd(c, argc, argv);
}

/* bootreason: why the board started, also in $BOOTREASON */
static int c_bootreason(struct esh_ctx *c, int argc, char **argv)
{
	const char *s;

	s = ux_reset_reason();
	esh_setvar(c, "BOOTREASON", s);
	esh_printf(c, "%s\n", s);
	return 0;
}

ESH_CMD_TABLE(esh_esp_cmds,
#if UX_HAVE_NET
#if CONFIG_ESH_CMD_WIFI
	{ "wifi",   c_wifi,   "wifi connect|status|scan|off|forget ... - Wi-Fi network", ESH_SUB(wifi_sub) },
#endif
	{ "ip",     c_ip,     "ip - prints the address, also in $IP" },
	{ "ntp",    c_ntp,    "ntp [server | sync | off] - sets the clock from a time server (sync: "
	                      "asks it now), shows its state" },
#endif
	{ "telnetpw", c_telnetpw, "telnetpw [-r|password] - shows or sets the telnet password (-r: random)" },
	{ "gpio",   c_gpio,   "gpio read|write|mode n ... - pins", ESH_SUB(gpio_sub) },
	{ "mem",    c_mem,    "mem read|write|dump addr ... - memory and registers", ESH_SUB(mem_sub) },
	{ "peek",   c_peek,   "peek addr - read a byte (decimal)" },
	{ "poke",   c_poke,   "poke addr value - write a byte" },
	{ "free",   c_free,   "free - memory left in each pool (kB), total in $FREE" },
	{ "reboot", c_reboot, "reboot - restarts the board" },
	{ "pulse", c_pulse, "pulse pin 0|1 [timeout_ms] - length in us of the next pulse at that level" },
	{ "count", c_count, "count pin ms [rise|fall|any] - edges seen during ms milliseconds" },
	{ "dht", c_dht, "dht pin [11|22] - temperature and humidity in tenths, also in $TEMP and $HUMIDITY" },
	{ "ws2812", c_ws2812, "ws2812 pin color... - WS2812 LEDs, each color RRGGBB in hex, N*RRGGBB for N" },
	{ "deepsleep", c_deepsleep, "deepsleep seconds [pin level] - sleeps until the time is over or the pin is at level" },
	{ "cpu", c_cpu, "cpu freq [get | list | set mhz|min|max] - the processor's clock", ESH_SUB(cpu_sub) },
	{ "power", c_power, "power [get | list | set mode] - the power mode: on, modem, modem-max, light",
	  ESH_SUB(power_sub) },
	{ "bootreason", c_bootreason, "bootreason - poweron, reset, software, panic, watchdog, brownout, timer, pin" },
);

/* all the board's command groups, as the firmware has them */
void esh_register_board_cmds(void)
{
	esh_register(&esh_esp_cmds);
	esh_register(&esh_fs_cmds);
	esh_register(&esh_hw_cmds);
	esh_register(&esh_job_cmds);
	esh_register(&esh_btn_cmds);
#if CONFIG_ESH_BT_KEYBOARD
	esh_register(&esh_bt_cmds);
#endif
}
