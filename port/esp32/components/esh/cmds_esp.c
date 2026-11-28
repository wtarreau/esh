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
 * "wifi" takes over the station of the application: the network given
 * to "wifi connect" replaces the one it joined (and is kept for the next
 * boots if the application lets the Wi-Fi driver save its settings, which
 * is the default). Joining again after a disconnection is up to the
 * application, as is starting Wi-Fi at all.
 */
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "sdkconfig.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_log.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#if !CONFIG_IDF_TARGET_ESP8266
#include "soc/soc_caps.h"
#endif
#if SOC_PCNT_SUPPORTED
#include "driver/pulse_cnt.h"
#endif
#if CONFIG_IDF_TARGET_ESP8266
#include "rom/ets_sys.h"
#else
#include "esp_rom_sys.h"
#endif
#if CONFIG_IDF_TARGET_ESP8266
#include "lwip/apps/sntp.h"
#else
#include "esp_sntp.h"
#endif
#if CONFIG_ESH_CMD_WIFI
#include "esp_wifi.h"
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
#include "esh.h"
#include "esh_priv.h"
#include "sh_port.h"

/* ---- network ---- */

static void ip_str(char *buf, int len, uint32_t a)
{
	sh_snprintf(buf, len, "%u.%u.%u.%u", (unsigned)(a & 255), (unsigned)(a >> 8 & 255),
	            (unsigned)(a >> 16 & 255), (unsigned)(a >> 24));
}

/* address of the station interface (sta) or of the first interface with
 * one, in network order; 0 without
 */
static uint32_t net_ip(int sta)
{
#if CONFIG_IDF_TARGET_ESP8266
	static const tcpip_adapter_if_t ifs[] = { TCPIP_ADAPTER_IF_STA, TCPIP_ADAPTER_IF_AP };
	tcpip_adapter_ip_info_t ii;
#else
	static const char *const ifs[] = { "WIFI_STA_DEF", "ETH_DEF", "WIFI_AP_DEF" };
	esp_netif_ip_info_t ii;
	esp_netif_t *nif;
#endif
	unsigned i;

	for (i = 0; i < (sta ? 1 : sizeof(ifs) / sizeof(ifs[0])); i++) {
#if CONFIG_IDF_TARGET_ESP8266
		if (tcpip_adapter_get_ip_info(ifs[i], &ii) == ESP_OK && ii.ip.addr)
			return ii.ip.addr;
#else
		nif = esp_netif_get_handle_from_ifkey(ifs[i]);
		if (nif && esp_netif_get_ip_info(nif, &ii) == ESP_OK && ii.ip.addr)
			return ii.ip.addr;
#endif
	}
	return 0;
}

/* ip: the address, also in $IP; status 1 without */
static int c_ip(struct sh_ctx *c, int argc, char **argv)
{
	uint32_t a = net_ip(0);
	char ip[16];

	ip_str(ip, sizeof(ip), a);
	sh_setvar(c, "IP", a ? ip : "");
	if (a)
		sh_printf(c, "%s\n", ip);
	return !a;
}

#if CONFIG_ESH_CMD_WIFI

#define GOT_IP BIT0

static EventGroupHandle_t wifi_ev;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	xEventGroupSetBits(wifi_ev, GOT_IP);
}

/* 0 if the application initialized Wi-Fi, which needs the default event
 * loop, where an address is then expected
 */
static int wifi_ready(struct sh_ctx *c)
{
	wifi_mode_t m;

	if (esp_wifi_get_mode(&m) != ESP_OK) {
		sh_eprintf(c, "wifi: not started by the application\n");
		return -1;
	}
	if (!wifi_ev) {
		wifi_ev = xEventGroupCreate();
		if (!wifi_ev || esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL) != ESP_OK) {
			sh_eprintf(c, "wifi: no event loop\n");
			return -1;
		}
	}
	return 0;
}

/* waits for an address, ^C stops */
static int wait_ip(struct sh_ctx *c, int ms)
{
	for (; ms > 0; ms -= 100) {
		if (xEventGroupWaitBits(wifi_ev, GOT_IP, pdFALSE, pdTRUE, pdMS_TO_TICKS(100)) & GOT_IP)
			return 0;
		if (sh_break(c))
			return -1;
	}
	return -1;
}

static int w_connect(struct sh_ctx *c, int argc, char **argv)
{
	wifi_config_t wc;
	wifi_mode_t m;
	esp_err_t e;
	char ip[16];
	int i;

	if (argc < 2 || argc > 3 || strlen(argv[1]) >= sizeof(wc.sta.ssid) ||
	    (argc == 3 && strlen(argv[2]) >= sizeof(wc.sta.password)))
		return sh_usage(c, "wifi");
	memset(&wc, 0, sizeof(wc));
	strcpy((char *)wc.sta.ssid, argv[1]);
	if (argc == 3)
		strcpy((char *)wc.sta.password, argv[2]);
	/* an access point of the application stays up */
	if (esp_wifi_get_mode(&m) == ESP_OK && m != WIFI_MODE_STA && m != WIFI_MODE_APSTA)
		esp_wifi_set_mode(m == WIFI_MODE_AP ? WIFI_MODE_APSTA : WIFI_MODE_STA);
	/* the application may be joining its network again meanwhile */
	for (i = 0; (e = esp_wifi_set_config(WIFI_IF_STA, &wc)) != ESP_OK && i < 20; i++) {
		esp_wifi_disconnect();
		vTaskDelay(pdMS_TO_TICKS(100));
	}
	if (e != ESP_OK) {
		sh_eprintf(c, "wifi: invalid settings\n");
		return 1;
	}
	xEventGroupClearBits(wifi_ev, GOT_IP);
	esp_wifi_disconnect();
	if (esp_wifi_connect() == ESP_ERR_WIFI_NOT_STARTED) {
		esp_wifi_start();
		esp_wifi_connect();
	}
	if (wait_ip(c, 20000)) {
		sh_eprintf(c, "wifi: no address yet\n");
		return 1;
	}
	ip_str(ip, sizeof(ip), net_ip(1));
	sh_printf(c, "connected, ip %s\n", ip);
	sh_setvar(c, "WIFI_IP", ip);
	return 0;
}

static int w_status(struct sh_ctx *c, int argc, char **argv)
{
	uint32_t a = net_ip(1);
	wifi_ap_record_t ap;
	wifi_config_t wc;
	char ip[16];

	ip_str(ip, sizeof(ip), a);
	if (esp_wifi_get_config(WIFI_IF_STA, &wc) != ESP_OK || !wc.sta.ssid[0])
		sh_printf(c, "no network\n");
	else if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
		sh_printf(c, "connected to %s, channel %d, rssi %d dBm, ip %s\n",
		          (char *)ap.ssid, ap.primary, ap.rssi, ip);
	else
		sh_printf(c, "joining %s\n", (char *)wc.sta.ssid);
	sh_setvar(c, "WIFI_IP", a ? ip : "");
	return a ? 0 : 1;
}

static int w_scan(struct sh_ctx *c, int argc, char **argv)
{
	static const char *const auth[] = { "open", "wep", "wpa", "wpa2", "wpa/wpa2", "wpa2-ent", "wpa3", "wpa2/wpa3" };
	wifi_ap_record_t *ap;
	uint16_t n = 0, i;

	if (esp_wifi_scan_start(NULL, true) != ESP_OK) {
		sh_eprintf(c, "wifi: scan failed (no station started?)\n");
		return 1;
	}
	esp_wifi_scan_get_ap_num(&n);
	if (n > 32)
		n = 32;
	ap = calloc(n ? n : 1, sizeof(*ap));
	if (!ap)
		return 1;
	esp_wifi_scan_get_ap_records(&n, ap);
	for (i = 0; i < n; i++)
		sh_printf(c, "%4d dBm  ch %2d  %-9s  %s\n", ap[i].rssi, ap[i].primary,
		          ap[i].authmode < sizeof(auth) / sizeof(auth[0]) ? auth[ap[i].authmode] : "?",
		          (char *)ap[i].ssid);
	free(ap);
	return 0;
}

/* leaves the network and forgets it */
static int w_off(struct sh_ctx *c, int argc, char **argv)
{
	wifi_config_t wc;

	memset(&wc, 0, sizeof(wc));
	esp_wifi_set_config(WIFI_IF_STA, &wc);
	esp_wifi_disconnect();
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
	if (argc > 1 && wifi_ready(c))
		return 1;
	return sh_subcmd(c, argc, argv, wifi_sub, sizeof(wifi_sub) / sizeof(wifi_sub[0]));
}
#endif

/* ---- NTP ---- */

#define CLOCK_SET 1704067200LL          /* 2024-01-01: the clock was set */

static char ntp_name[64];               /* lwIP keeps the pointer */

static int ntp_on(void)
{
#if CONFIG_IDF_TARGET_ESP8266
	return sntp_enabled();
#else
	return esp_sntp_enabled();
#endif
}

static void ntp_start(const char *server)
{
	strncpy(ntp_name, server, sizeof(ntp_name) - 1);
#if CONFIG_IDF_TARGET_ESP8266
	if (sntp_enabled())
		sntp_stop();
	sntp_setoperatingmode(SNTP_OPMODE_POLL);
	sntp_setservername(0, ntp_name);
	sntp_init();
#else
	if (esp_sntp_enabled())
		esp_sntp_stop();
	esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
	esp_sntp_setservername(0, ntp_name);
	esp_sntp_init();
#endif
}

/* ntp [server | off]: starting waits up to 15 s for the clock to be set */
static int c_ntp(struct sh_ctx *c, int argc, char **argv)
{
	const char *name;
	unsigned long start;

	if (argc > 2)
		return sh_usage(c, argv[0]);
	if (argc == 2 && !strcmp(argv[1], "off")) {
#if CONFIG_IDF_TARGET_ESP8266
		sntp_stop();
#else
		esp_sntp_stop();
#endif
		return 0;
	}
	if (argc == 2) {
		ntp_start(argv[1]);
		start = port_ms();
		while (port_time() < CLOCK_SET && port_ms() - start < 15000 && !sh_break(c))
			port_sleep_ms(100);
		if (port_time() < CLOCK_SET) {
			sh_eprintf(c, "ntp: no answer yet, still trying\n");
			return 1;
		}
		return 0;
	}
	if (!ntp_on()) {
		sh_puts(c, "ntp: off\n");
		return 1;
	}
#if CONFIG_IDF_TARGET_ESP8266
	name = sntp_getservername(0);
#else
	name = esp_sntp_getservername(0);
#endif
	sh_printf(c, "ntp: %s, %s\n", name ? name : "?",
		  port_time() >= CLOCK_SET ? "the clock is set" : "the clock is not set yet");
	return port_time() < CLOCK_SET;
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
#if CONFIG_IDF_TARGET_ESP8266
	/* GPIO6-11 are the flash */
	if (n < 0 || n >= GPIO_NUM_MAX || !GPIO_IS_VALID_GPIO(n) || (n >= 6 && n <= 11)) {
#else
	/* GPIO_IS_VALID_GPIO() shifts by n, undefined past 63 */
	if (n < 0 || n >= GPIO_NUM_MAX || !GPIO_IS_VALID_GPIO(n)) {
#endif
		sh_eprintf(c, "gpio: invalid pin %s\n", s);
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
	sh_printf(c, "%d\n", gpio_get_level(n));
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
	gpio_set_level(n, v != 0);
	return 0;
}

static int g_mode(struct sh_ctx *c, int argc, char **argv)
{
	static const char *const names[] = { "in", "out", "od", "up", "down", "float" };
	unsigned i;
	int n;

	if (argc != 3)
		return sh_usage(c, "gpio");
	n = gpio_num(c, argv[1]);
	if (n < 0)
		return 1;
	for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(argv[2], names[i]); i++)
		;
	switch (i) {
	case 0:
		gpio_set_direction(n, GPIO_MODE_INPUT);
		break;
	case 1:
#if CONFIG_IDF_TARGET_ESP8266
		gpio_set_direction(n, GPIO_MODE_OUTPUT);
#else
		/* the level stays readable */
		gpio_set_direction(n, GPIO_MODE_INPUT_OUTPUT);
#endif
		break;
	case 2:
#if CONFIG_IDF_TARGET_ESP8266
		gpio_set_direction(n, GPIO_MODE_OUTPUT_OD);
#else
		gpio_set_direction(n, GPIO_MODE_INPUT_OUTPUT_OD);
#endif
		break;
	case 3:
		gpio_set_pull_mode(n, GPIO_PULLUP_ONLY);
		break;
	case 4:
		gpio_set_pull_mode(n, GPIO_PULLDOWN_ONLY);
		break;
	case 5:
		gpio_set_pull_mode(n, GPIO_FLOATING);
		break;
	default:
		return sh_usage(c, "gpio");
	}
	return 0;
}

static int isr_ready;	/* the GPIO interrupt service is installed */

/* the GPIO interrupt service, once, unless the application installed it,
 * which the driver would complain about; 0 if ready
 */
static int isr_service(void)
{
	esp_err_t e;

	if (!isr_ready) {
		esp_log_level_set("gpio", ESP_LOG_NONE);
		e = gpio_install_isr_service(0);
		esp_log_level_set("gpio", ESP_LOG_ERROR);
		isr_ready = e == ESP_OK || e == ESP_ERR_INVALID_STATE;
	}
	return isr_ready ? 0 : -1;
}

#define WAIT_PINS 8

/* what the interrupts of "gpio wait" share */
struct gwait {
	SemaphoreHandle_t sem;
	volatile int pin;               /* the first which fired, -1 before */
	struct gwpin {
		struct gwait *w;
		int pin;
	} p[WAIT_PINS];
};

static void IRAM_ATTR gpio_isr(void *arg)
{
	struct gwpin *p = arg;
	BaseType_t woken = pdFALSE;

	if (p->w->pin < 0)
		p->w->pin = p->pin;
	xSemaphoreGiveFromISR(p->w->sem, &woken);
	if (woken)
		portYIELD_FROM_ISR();
}

/* waits for an edge or a level on one of the pins (n,n,...), by interrupt
 * so that short pulses count; 0 when it comes, with the pin in $PIN, 1 on
 * timeout or ^C
 */
static int g_wait(struct sh_ctx *c, int argc, char **argv)
{
	static const char *const names[] = { "rise", "fall", "any", "0", "1" };
	static const gpio_int_type_t types[] = {
		GPIO_INTR_POSEDGE, GPIO_INTR_NEGEDGE, GPIO_INTR_ANYEDGE, GPIO_INTR_NEGEDGE, GPIO_INTR_POSEDGE
	};
	struct gwait w = { .pin = -1 };
	char list[64], *tok, *save;
	unsigned long start;
	sh_int ms = -1;
	unsigned i;
	int np = 0, k, n, r = 1;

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
		if (np == WAIT_PINS) {
			sh_eprintf(c, "gpio: %d pins at most\n", WAIT_PINS);
			return 1;
		}
		n = gpio_num(c, tok);
		if (n < 0)
			return 1;
		w.p[np].w = &w;
		w.p[np++].pin = n;
	}
	if (!np)
		return sh_usage(c, "gpio");
	/* a level already there */
	for (k = 0; i >= 3 && k < np; k++) {
		if (gpio_get_level(w.p[k].pin) == (int)(i - 3)) {
			sh_setvar_int(c, "PIN", w.p[k].pin);
			return 0;
		}
	}
	isr_service();
	w.sem = xSemaphoreCreateBinary();
	if (!w.sem)
		return 1;
	for (k = 0; k < np; k++) {
		n = w.p[k].pin;
		if (!isr_ready || gpio_set_intr_type(n, types[i]) != ESP_OK ||
		    gpio_isr_handler_add(n, gpio_isr, &w.p[k]) != ESP_OK) {
			sh_eprintf(c, "gpio: cannot wait on pin %d\n", n);
			goto out;
		}
#if !CONFIG_IDF_TARGET_ESP8266
		gpio_intr_enable(n);
#endif
	}
	start = port_ms();
	while (!sh_break(c)) {
		if (xSemaphoreTake(w.sem, pdMS_TO_TICKS(50)) == pdTRUE) {
			r = 0;
			break;
		}
		if (ms >= 0 && port_ms() - start >= (unsigned long)ms)
			break;
	}
out:
	/* k pins have a handler */
	while (k-- > 0) {
		gpio_isr_handler_remove(w.p[k].pin);
		gpio_set_intr_type(w.p[k].pin, GPIO_INTR_DISABLE);
	}
	vSemaphoreDelete(w.sem);
	if (!r)
		sh_setvar_int(c, "PIN", w.pin);
	return r;
}

/* ---- pulse lengths and counts ---- */

struct gpulse {
	SemaphoreHandle_t sem;
	int pin, level;
	volatile int phase;     /* 0: in a pulse already, 1: before, 2: in it, 3: done */
	volatile int64_t t0, t1;
};

static void IRAM_ATTR pulse_isr(void *arg)
{
	struct gpulse *p = arg;
	int64_t now = esp_timer_get_time();
	BaseType_t woken = pdFALSE;

	if (gpio_get_level(p->pin) == p->level) {
		if (p->phase == 1) {
			p->t0 = now;
			p->phase = 2;
		}
	} else if (p->phase == 2) {
		p->t1 = now;
		p->phase = 3;
		xSemaphoreGiveFromISR(p->sem, &woken);
	} else if (p->phase == 0)
		p->phase = 1;
	if (woken)
		portYIELD_FROM_ISR();
}

/* pulse pin 0|1 [timeout_ms]: the length in us of the next pulse at that
 * level (one already there is skipped), timed by interrupts; status 1
 * after the timeout (1 s by default)
 */
static int c_pulse(struct sh_ctx *c, int argc, char **argv)
{
	struct gpulse p = { 0 };
	unsigned long start;
	sh_int lvl, ms = 1000;
	int r = 1;

	if (argc < 3 || argc > 4)
		return sh_usage(c, argv[0]);
	p.pin = gpio_num(c, argv[1]);
	if (p.pin < 0 || sh_arg_int(c, argv[2], &lvl) || (argc == 4 && sh_arg_int(c, argv[3], &ms)))
		return 1;
	if (lvl != 0 && lvl != 1)
		return sh_usage(c, argv[0]);
	p.level = lvl;
	p.sem = xSemaphoreCreateBinary();
	if (!p.sem)
		return 1;
	p.phase = gpio_get_level(p.pin) == p.level ? 0 : 1;
	if (isr_service() || gpio_set_intr_type(p.pin, GPIO_INTR_ANYEDGE) != ESP_OK ||
	    gpio_isr_handler_add(p.pin, pulse_isr, &p) != ESP_OK) {
		sh_eprintf(c, "pulse: cannot use pin %d\n", p.pin);
		vSemaphoreDelete(p.sem);
		return 1;
	}
#if !CONFIG_IDF_TARGET_ESP8266
	gpio_intr_enable(p.pin);
#endif
	start = port_ms();
	while (!sh_break(c) && port_ms() - start < (unsigned long)ms) {
		if (xSemaphoreTake(p.sem, pdMS_TO_TICKS(50)) == pdTRUE) {
			r = 0;
			break;
		}
	}
	gpio_isr_handler_remove(p.pin);
	gpio_set_intr_type(p.pin, GPIO_INTR_DISABLE);
	vSemaphoreDelete(p.sem);
	if (r)
		return sh_break(c) ? 130 : 1;
	sh_printf(c, "%ld\n", (long)(p.t1 - p.t0));
	return 0;
}

#if !SOC_PCNT_SUPPORTED
static void IRAM_ATTR count_isr(void *arg)
{
	++*(volatile unsigned long *)arg;
}
#endif

/* count pin ms [rise|fall|any]: the edges seen on the pin during ms
 * milliseconds (rising ones by default): the frequency is count * 1000 /
 * ms. The pulse counter does it where the chip has one (MHz), interrupts
 * otherwise (up to some 10 kHz).
 */
static int c_count(struct sh_ctx *c, int argc, char **argv)
{
	volatile unsigned long n = 0;
	unsigned long start;
	int pin, edge = 0, brk = 0;
	sh_int ms;

	if (argc < 3 || argc > 4)
		return sh_usage(c, argv[0]);
	pin = gpio_num(c, argv[1]);
	if (pin < 0 || sh_arg_int(c, argv[2], &ms))
		return 1;
	if (ms < 1 || ms > 3600000) {
		sh_eprintf(c, "count: 1 to 3600000 ms\n");
		return 1;
	}
	if (argc == 4) {
		edge = !strcmp(argv[3], "rise") ? 0 : !strcmp(argv[3], "fall") ? 1 :
		       !strcmp(argv[3], "any") ? 2 : -1;
		if (edge < 0)
			return sh_usage(c, argv[0]);
	}
#if SOC_PCNT_SUPPORTED
	{
		pcnt_unit_config_t uc = {
			.low_limit = -1, .high_limit = 32767, .flags.accum_count = 1,
		};
		pcnt_chan_config_t cc = { .edge_gpio_num = pin, .level_gpio_num = -1 };
		pcnt_unit_handle_t u = NULL;
		pcnt_channel_handle_t ch = NULL;
		int v;

		if (pcnt_new_unit(&uc, &u) != ESP_OK ||
		    pcnt_new_channel(u, &cc, &ch) != ESP_OK ||
		    pcnt_channel_set_edge_action(ch,
		        edge != 1 ? PCNT_CHANNEL_EDGE_ACTION_INCREASE : PCNT_CHANNEL_EDGE_ACTION_HOLD,
		        edge != 0 ? PCNT_CHANNEL_EDGE_ACTION_INCREASE : PCNT_CHANNEL_EDGE_ACTION_HOLD) != ESP_OK ||
		    pcnt_unit_add_watch_point(u, 32767) != ESP_OK ||
		    pcnt_unit_enable(u) != ESP_OK || pcnt_unit_clear_count(u) != ESP_OK) {
			sh_eprintf(c, "count: no pulse counter free\n");
			if (ch)
				pcnt_del_channel(ch);
			if (u)
				pcnt_del_unit(u);
			return 1;
		}
		pcnt_unit_start(u);
		for (start = port_ms(); port_ms() - start < (unsigned long)ms && !(brk = sh_break(c)); )
			port_sleep_ms(ms - (port_ms() - start) < 50 ? ms - (port_ms() - start) : 50);
		pcnt_unit_stop(u);
		pcnt_unit_get_count(u, &v);
		n = v;
		pcnt_unit_disable(u);
		pcnt_del_channel(ch);
		pcnt_del_unit(u);
	}
#else
	if (isr_service() ||
	    gpio_set_intr_type(pin, edge == 0 ? GPIO_INTR_POSEDGE : edge == 1 ? GPIO_INTR_NEGEDGE :
	                            GPIO_INTR_ANYEDGE) != ESP_OK ||
	    gpio_isr_handler_add(pin, count_isr, (void *)&n) != ESP_OK) {
		sh_eprintf(c, "count: cannot use pin %d\n", pin);
		return 1;
	}
#if !CONFIG_IDF_TARGET_ESP8266
	gpio_intr_enable(pin);
#endif
	for (start = port_ms(); port_ms() - start < (unsigned long)ms && !(brk = sh_break(c)); )
		port_sleep_ms(ms - (port_ms() - start) < 50 ? ms - (port_ms() - start) : 50);
	gpio_isr_handler_remove(pin);
	gpio_set_intr_type(pin, GPIO_INTR_DISABLE);
#endif
	if (brk)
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

#if CONFIG_IDF_TARGET_ESP8266
#define DHT_ENTER() portENTER_CRITICAL()
#define DHT_EXIT()  portEXIT_CRITICAL()
#define dht_delay_us(us) os_delay_us(us)
#else
static portMUX_TYPE dht_mux = portMUX_INITIALIZER_UNLOCKED;
#define DHT_ENTER() portENTER_CRITICAL(&dht_mux)
#define DHT_EXIT()  portEXIT_CRITICAL(&dht_mux)
#define dht_delay_us(us) esp_rom_delay_us(us)
#endif

/* how long the pin stays at level, in us; -1 beyond max */
static int dht_level(int pin, int level, int max)
{
	int64_t t0 = esp_timer_get_time();
	int d;

	while (gpio_get_level(pin) == level) {
		d = esp_timer_get_time() - t0;
		if (d > max)
			return -1;
	}
	return esp_timer_get_time() - t0;
}

/* dht pin [11|22]: prints the temperature and the humidity in tenths
 * ("215 450": 21.5 C, 45.0 %), also in $TEMP and $HUMIDITY. The sensor
 * needs a pull-up (most modules have one) and 2 s between readings.
 */
static int c_dht(struct sh_ctx *c, int argc, char **argv)
{
	unsigned char b[5] = { 0 };
	sh_int type = 22;
	int pin, i, h, t, hum, err = 0;

	if (argc < 2 || argc > 3)
		return sh_usage(c, argv[0]);
	pin = gpio_num(c, argv[1]);
	if (pin < 0 || (argc == 3 && sh_arg_int(c, argv[2], &type)))
		return 1;
	if (type != 11 && type != 22)
		return sh_usage(c, argv[0]);
	gpio_set_pull_mode(pin, GPIO_PULLUP_ONLY);
#if CONFIG_IDF_TARGET_ESP8266
	/* its pins are always readable */
	gpio_set_direction(pin, GPIO_MODE_OUTPUT_OD);
#else
	gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT_OD);
#endif
	/* the start signal: low for 20 ms (DHT11) or 1.1 ms (DHT22) */
	gpio_set_level(pin, 0);
	if (type == 11)
		vTaskDelay(pdMS_TO_TICKS(20));
	else
		dht_delay_us(1100);
	/* the answer takes about 4 ms, timed with interrupts off */
	DHT_ENTER();
	gpio_set_level(pin, 1);
	/* the sensor pulls low after 20-40 us, for 80 us, then high for 80 */
	if (dht_level(pin, 1, 100) < 0 || dht_level(pin, 0, 120) < 0 || dht_level(pin, 1, 120) < 0)
		err = 1;
	/* 40 bits: low for 50 us, then high for 26-28 us (0) or 70 us (1) */
	for (i = 0; i < 40 && !err; i++) {
		if (dht_level(pin, 0, 100) < 0 || (h = dht_level(pin, 1, 120)) < 0)
			err = 2;
		else if (h > 45)
			b[i / 8] |= 0x80 >> (i % 8);
	}
	DHT_EXIT();
	gpio_set_direction(pin, GPIO_MODE_INPUT);
	if (err == 1) {
		sh_eprintf(c, "dht: no answer on pin %d\n", pin);
		return 1;
	}
	if (err || ((b[0] + b[1] + b[2] + b[3]) & 0xff) != b[4]) {
		sh_eprintf(c, "dht: transmission error, try again in 2 s\n");
		return 1;
	}
	if (type == 11) {
		hum = b[0] * 10 + b[1] % 10;
		t = (b[2] & 0x7f) * 10 + b[3] % 10;
		if (b[3] & 0x80)
			t = -t;
	} else {
		hum = b[0] << 8 | b[1];
		t = (b[2] & 0x7f) << 8 | b[3];
		if (b[2] & 0x80)
			t = -t;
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
	sh_register(&esp_cmds);
	esh_fs_register();
	esh_hw_register();
	esh_jobs_register();
}
