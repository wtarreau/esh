/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK commands, acting on what the
 * application set up:
 *
 *   wifi connect ssid [password] | status | scan | off
 *   ip, ntp [server | sync | off]
 *   passwd [-r | password]
 *   kv get ns key [var] | set ns key value... | del ns [key] | list ns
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
#if UX_ESP_IDF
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

/* ntp [server | sync | off]: starting waits up to 15 s for the clock to
 * be set, sync as long for a new answer
 */
static int c_ntp(struct sh_ctx *c, int argc, char **argv)
{
	const char *name;

	if (argc > 2)
		return sh_usage(c, argv[0]);
	if (argc == 2 && !strcmp(argv[1], "off")) {
		ux_ntp_stop();
		return 0;
	}
	if (argc == 2 && !strcmp(argv[1], "sync")) {
		switch (ux_ntp_sync(15000, brk, c)) {
		case UX_OK:
			return 0;
		case UX_EBUSY:
			sh_eprintf(c, "ntp: %s\n", ux_ntp_server() ? "no network" : "off");
			return 1;
		case UX_EINTR:
			return 1;
		default:
			sh_eprintf(c, "ntp: no answer\n");
			return 1;
		}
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
	/* the password alone, for "$(passwd)" */
	if (argc == 1) {
		sh_printf(c, "%s\n", pw);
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
	sh_printf(c, "%s\n", pw);
	if (r)
		sh_eprintf(c, "passwd: kept until the restart only (no NVS)\n");
	return 0;
}

/* ---- strings kept in NVS ---- */

#define KV_VAL 512              /* the longest value read */

/* a namespace or key: 1 to 15 characters, as NVS allows */
static int kv_name(struct sh_ctx *c, const char *s)
{
	if (!*s || strlen(s) > 15) {
		sh_eprintf(c, "kv: names of 1 to 15 characters: %s\n", s);
		return -1;
	}
	return 0;
}

static int kv_c_get(struct sh_ctx *c, int argc, char **argv)
{
	char *v;
	ux_err_t e;

	if (argc < 3 || argc > 4)
		return sh_usage(c, "kv");
	if (kv_name(c, argv[1]) || kv_name(c, argv[2]) || !(v = malloc(KV_VAL)))
		return 1;
	e = ux_kv_get(argv[1], argv[2], v, KV_VAL);
	if (e == UX_OK) {
		if (argc == 4)
			sh_setvar(c, argv[3], v);
		else
			sh_printf(c, "%s\n", v);
	} else if (e == UX_E2BIG)
		sh_eprintf(c, "kv: value longer than %d bytes\n", KV_VAL - 1);
	free(v);
	return e != UX_OK;
}

static int kv_c_set(struct sh_ctx *c, int argc, char **argv)
{
	char *v;
	int i, n = 0;
	ux_err_t e;

	if (argc < 4)
		return sh_usage(c, "kv");
	if (kv_name(c, argv[1]) || kv_name(c, argv[2]))
		return 1;
	/* the words joined by spaces */
	for (i = 3; i < argc; i++)
		n += strlen(argv[i]) + 1;
	if (n > KV_VAL) {
		sh_eprintf(c, "kv: value longer than %d bytes\n", KV_VAL - 1);
		return 1;
	}
	v = malloc(n);
	if (!v)
		return 1;
	for (*v = 0, i = 3; i < argc; i++) {
		if (i > 3)
			strcat(v, " ");
		strcat(v, argv[i]);
	}
	e = ux_kv_set(argv[1], argv[2], v);
	free(v);
	if (e != UX_OK) {
		sh_eprintf(c, "kv: cannot save it\n");
		return 1;
	}
	return 0;
}

static int kv_c_del(struct sh_ctx *c, int argc, char **argv)
{
	if (argc < 2 || argc > 3)
		return sh_usage(c, "kv");
	if (kv_name(c, argv[1]) || (argc == 3 && kv_name(c, argv[2])))
		return 1;
	return ux_kv_del(argv[1], argc == 3 ? argv[2] : NULL) != UX_OK;
}

struct kv_list {
	struct sh_ctx *c;
	const char *ns;
	char *v;
};

static int kv_show(void *arg, const char *key)
{
	struct kv_list *l = arg;

	if (ux_kv_get(l->ns, key, l->v, KV_VAL) == UX_OK)
		sh_printf(l->c, "%s=%s\n", key, l->v);
	return sh_break(l->c);
}

static int kv_c_list(struct sh_ctx *c, int argc, char **argv)
{
	struct kv_list l;
	int n;

	if (argc != 2)
		return sh_usage(c, "kv");
	if (kv_name(c, argv[1]) || !(l.v = malloc(KV_VAL)))
		return 1;
	l.c = c;
	l.ns = argv[1];
	n = ux_kv_list(argv[1], kv_show, &l);
	free(l.v);
	return n <= 0;
}

static const struct sh_cmd kv_sub[] = {
	{ "get",  kv_c_get,  "get ns key [var] - prints the value, or sets var; status 1 if not set" },
	{ "set",  kv_c_set,  "set ns key value... - saves it (the words joined by spaces)" },
	{ "del",  kv_c_del,  "del ns [key] - removes the key, or the whole namespace" },
	{ "list", kv_c_list, "list ns - key=value lines" },
};

static int c_kv(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, kv_sub, sizeof(kv_sub) / sizeof(kv_sub[0]));
}

/* ---- GPIO ---- */

static int gpio_num(struct sh_ctx *c, const char *s)
{
	sh_int n;

	if (sh_arg_int(c, s, &n))
		return -1;
	/* espux refuses the flash, PSRAM and the board's devices */
	if (!ux_pin_ok(n)) {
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

static int addr_arg(struct sh_ctx *c, const char *s, int len, int width, unsigned long *a)
{
	sh_int v;

	if (sh_arg_int(c, s, &v))
		return -1;
	/* RAM, mapped flash, registers with 32-bit accesses (espux) */
	if (!ux_mem_ok(v, len, width, 0)) {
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

/* free: the memory left in each pool (internal RAM, PSRAM...), in kB
 * with the least free since the start and the largest block when the
 * platform tells; $FREE gets the total free in bytes
 */
static void kb(struct sh_ctx *c, unsigned long v)
{
	if (v)
		sh_printf(c, " %9lu", (v + 512) / 1024);
	else
		sh_printf(c, " %9s", "-");
}

static int c_free(struct sh_ctx *c, int argc, char **argv)
{
	struct ux_heap h[4];
	unsigned long sum = 0;
	int n, i;

	if (argc != 1)
		return sh_usage(c, argv[0]);
	n = ux_heap_info(h, 4);
	sh_printf(c, "%-10s %9s %9s %9s %9s\n", "kB", "total", "free", "lowest", "largest");
	for (i = 0; i < n; i++) {
		sh_printf(c, "%-10s", h[i].name);
		kb(c, h[i].total);
		kb(c, h[i].free);
		kb(c, h[i].lowest);
		kb(c, h[i].largest);
		sh_puts(c, "\n");
		sum += h[i].free;
	}
	sh_setvar_int(c, "FREE", sum);
	return 0;
}

static int c_reboot(struct sh_ctx *c, int argc, char **argv)
{
	ux_restart();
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
	/* lets the last output leave */
	port_sleep_ms(50);
	switch (ux_deep_sleep(s, pin, lvl)) {
	case UX_ENOTSUP:
		sh_eprintf(c, "deepsleep: not here (the ESP8266 has only a timer, with GPIO16 wired to RST)\n");
		break;
	case UX_EINVAL:
		if (pin >= 0)
			sh_eprintf(c, "deepsleep: pin %d cannot wake the chip\n", pin);
		else
			sh_eprintf(c, "deepsleep: a time or a pin is needed to wake up\n");
		break;
	}
	return 1;
}

/* bootreason: why the board started, also in $BOOTREASON */
static int c_bootreason(struct sh_ctx *c, int argc, char **argv)
{
	const char *s;

	s = ux_reset_reason();
	sh_setvar(c, "BOOTREASON", s);
	sh_printf(c, "%s\n", s);
	return 0;
}

SH_CMD_TABLE(esp_cmds,
#if CONFIG_ESH_CMD_WIFI
	{ "wifi",   c_wifi,   "wifi connect|status|scan|off ... - Wi-Fi network" },
#endif
	{ "ip",     c_ip,     "ip - prints the address, also in $IP" },
	{ "ntp",    c_ntp,    "ntp [server | sync | off] - sets the clock from a time server (sync: "
	                      "asks it now), shows its state" },
	{ "passwd", c_passwd, "passwd [-r|password] - shows or sets the telnet password (-r: random)" },
	{ "kv",     c_kv,     "kv get|set|del|list ns ... - strings kept across restarts (NVS)" },
	{ "gpio",   c_gpio,   "gpio read|write|mode n ... - pins" },
	{ "mem",    c_mem,    "mem read|write|dump addr ... - memory and registers" },
	{ "peek",   c_peek,   "peek addr - read a byte (decimal)" },
	{ "poke",   c_poke,   "poke addr value - write a byte" },
	{ "free",   c_free,   "free - memory left in each pool (kB), total in $FREE" },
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
#if UX_ESP8266
	ux_pin_reserve(1ULL << 1 | 1ULL << 3);
#elif UX_ESP_IDF
	ux_pin_reserve(1ULL << U0TXD_GPIO_NUM | 1ULL << U0RXD_GPIO_NUM);
#endif
#endif
	sh_register(&esp_cmds);
	esh_fs_register();
	esh_hw_register();
	esh_jobs_register();
	esh_buttons_register();
	esh_bt_register();
}
