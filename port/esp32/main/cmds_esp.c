/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK commands and network setup:
 *
 *   wifi connect ssid [password] | status | scan | off
 *   gpio read n | write n v | mode n in|out|od|up|down|float
 *   mem read addr [width] | write addr value [width] | dump addr [len]
 *   peek addr, poke addr value
 *   sd [info|mount|unmount]
 *   heap, reboot
 *
 * The Wi-Fi network is kept in the flash by the SDK and joined again at
 * startup. With CONFIG_ESH_QEMU_ETH, QEMU's Ethernet is used instead.
 */
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "sdkconfig.h"
#include "esp_system.h"
#include "esp_event.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#if CONFIG_IDF_TARGET_ESP8266
#include "tcpip_adapter.h"
#include "esp8266/eagle_soc.h"
#else
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "soc/soc.h"
#if CONFIG_ESH_QEMU_ETH
#include "esp_eth.h"
#endif
#endif
#include "sh.h"
#include "port_esp.h"

/* ---- network ---- */

#define GOT_IP BIT0

static EventGroupHandle_t net_ev;
static uint32_t net_ip;		/* network order, 0 without address */
#if !CONFIG_ESH_QEMU_ETH
static int auto_join;		/* join again after a disconnection */
#endif

static void ip_str(char *buf, int len, uint32_t a)
{
	sh_snprintf(buf, len, "%u.%u.%u.%u", (unsigned)(a & 255), (unsigned)(a >> 8 & 255),
	            (unsigned)(a >> 16 & 255), (unsigned)(a >> 24));
}

static void net_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	if (base == IP_EVENT && (id == IP_EVENT_STA_GOT_IP
#if CONFIG_ESH_QEMU_ETH
	    || id == IP_EVENT_ETH_GOT_IP
#endif
	    )) {
		net_ip = ((ip_event_got_ip_t *)data)->ip_info.ip.addr;
		xEventGroupSetBits(net_ev, GOT_IP);
		return;
	}
#if !CONFIG_ESH_QEMU_ETH
	if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START && auto_join)
		esp_wifi_connect();
	if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
		net_ip = 0;
		xEventGroupClearBits(net_ev, GOT_IP);
		if (auto_join)
			esp_wifi_connect();
	}
#endif
}

static const char *net_err = "not started";   /* NULL once working */

const char *esp_net_init(void)
{
	esp_err_t e;

	/* the IP stack first: sockets must work even without a network */
#if CONFIG_IDF_TARGET_ESP8266
	tcpip_adapter_init();
#else
	esp_netif_init();
#endif
	e = nvs_flash_init();

	if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
		nvs_flash_erase();
		e = nvs_flash_init();
	}
	/* Wi-Fi keeps its calibration and settings there */
	if (e == ESP_ERR_NOT_FOUND)
		return net_err = "no \"nvs\" partition";
	net_ev = xEventGroupCreate();
	esp_event_loop_create_default();
	esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, net_event, NULL);
#if CONFIG_ESH_QEMU_ETH
	{
		esp_netif_config_t ncfg = ESP_NETIF_DEFAULT_ETH();
		eth_mac_config_t mcfg = ETH_MAC_DEFAULT_CONFIG();
		eth_phy_config_t pcfg = ETH_PHY_DEFAULT_CONFIG();
		esp_eth_handle_t eth;
		esp_netif_t *nif;
		esp_eth_config_t ecfg;

		nif = esp_netif_new(&ncfg);
		pcfg.autonego_timeout_ms = 100;
		ecfg = (esp_eth_config_t)ETH_DEFAULT_CONFIG(esp_eth_mac_new_openeth(&mcfg), esp_eth_phy_new_dp83848(&pcfg));
		if (esp_eth_driver_install(&ecfg, &eth) != ESP_OK)
			return net_err = "no Ethernet";
		esp_netif_attach(nif, esp_eth_new_netif_glue(eth));
		esp_eth_start(eth);
	}
#else
	{
		wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
		wifi_config_t wc;

#if !CONFIG_IDF_TARGET_ESP8266
		esp_netif_create_default_wifi_sta();
#endif
		esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, net_event, NULL);
		e = esp_wifi_init(&cfg);
		if (e != ESP_OK)
			return net_err = esp_err_to_name(e);
		esp_wifi_set_mode(WIFI_MODE_STA);
		/* a network saved by "wifi connect" is joined again, otherwise
		 * the one set in the configuration, if any
		 */
		auto_join = esp_wifi_get_config(WIFI_IF_STA, &wc) == ESP_OK && wc.sta.ssid[0];
#ifdef CONFIG_ESH_WIFI_SSID
		if (!auto_join && CONFIG_ESH_WIFI_SSID[0]) {
			memset(&wc, 0, sizeof(wc));
			strncpy((char *)wc.sta.ssid, CONFIG_ESH_WIFI_SSID, sizeof(wc.sta.ssid) - 1);
#ifdef CONFIG_ESH_WIFI_PASSWORD
			strncpy((char *)wc.sta.password, CONFIG_ESH_WIFI_PASSWORD, sizeof(wc.sta.password) - 1);
#endif
			auto_join = esp_wifi_set_config(WIFI_IF_STA, &wc) == ESP_OK;
		}
#endif
		e = esp_wifi_start();
		if (e != ESP_OK)
			return net_err = esp_err_to_name(e);
	}
#endif
	return net_err = NULL;
}

/* 0 if the network works, otherwise says why */
static int net_ready(struct sh_ctx *c, const char *cmd)
{
	if (!net_err)
		return 0;
	sh_eprintf(c, "%s: network not available: %s\n", cmd, net_err);
	return -1;
}

#if !CONFIG_ESH_QEMU_ETH
/* waits for an address, ^C stops */
static int wait_ip(struct sh_ctx *c, int ms)
{
	for (; ms > 0; ms -= 100) {
		if (xEventGroupWaitBits(net_ev, GOT_IP, pdFALSE, pdTRUE, pdMS_TO_TICKS(100)) & GOT_IP)
			return 0;
		if (sh_break(c))
			return -1;
	}
	return -1;
}

static int w_connect(struct sh_ctx *c, int argc, char **argv)
{
	wifi_config_t wc;
	char ip[16];

	if (argc < 2 || argc > 3 || strlen(argv[1]) >= sizeof(wc.sta.ssid) ||
	    (argc == 3 && strlen(argv[2]) >= sizeof(wc.sta.password)))
		return sh_usage(c, "wifi");
	memset(&wc, 0, sizeof(wc));
	strcpy((char *)wc.sta.ssid, argv[1]);
	if (argc == 3)
		strcpy((char *)wc.sta.password, argv[2]);
	auto_join = 0;
	esp_wifi_disconnect();
	if (esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK) {
		sh_eprintf(c, "wifi: invalid settings\n");
		return 1;
	}
	auto_join = 1;
	esp_wifi_connect();
	if (wait_ip(c, 20000)) {
		sh_eprintf(c, "wifi: no address yet, still trying in the background\n");
		return 1;
	}
	ip_str(ip, sizeof(ip), net_ip);
	sh_printf(c, "connected, ip %s\n", ip);
	sh_setvar(c, "WIFI_IP", ip);
	return 0;
}

static int w_status(struct sh_ctx *c, int argc, char **argv)
{
	wifi_ap_record_t ap;
	wifi_config_t wc;
	char ip[16];

	ip_str(ip, sizeof(ip), net_ip);
	if (esp_wifi_get_config(WIFI_IF_STA, &wc) != ESP_OK || !wc.sta.ssid[0])
		sh_printf(c, "no network\n");
	else if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
		sh_printf(c, "connected to %s, channel %d, rssi %d dBm, ip %s\n",
		          (char *)ap.ssid, ap.primary, ap.rssi, ip);
	else
		sh_printf(c, "joining %s\n", (char *)wc.sta.ssid);
	sh_setvar(c, "WIFI_IP", net_ip ? ip : "");
	return net_ip ? 0 : 1;
}

static int w_scan(struct sh_ctx *c, int argc, char **argv)
{
	static const char *const auth[] = { "open", "wep", "wpa", "wpa2", "wpa/wpa2", "wpa2-ent", "wpa3", "wpa2/wpa3" };
	wifi_ap_record_t *ap;
	uint16_t n = 0, i;

	if (esp_wifi_scan_start(NULL, true) != ESP_OK) {
		sh_eprintf(c, "wifi: scan failed\n");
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

	auto_join = 0;
	esp_wifi_disconnect();
	memset(&wc, 0, sizeof(wc));
	esp_wifi_set_config(WIFI_IF_STA, &wc);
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
	if (argc > 1 && net_ready(c, "wifi"))
		return 1;
	return sh_subcmd(c, argc, argv, wifi_sub, sizeof(wifi_sub) / sizeof(wifi_sub[0]));
}
#endif

/* ip: the address, also in $IP; status 1 without */
static int c_ip(struct sh_ctx *c, int argc, char **argv)
{
	char ip[16];

	if (net_ready(c, "ip"))
		return 1;
	ip_str(ip, sizeof(ip), net_ip);
	sh_setvar(c, "IP", net_ip ? ip : "");
	if (net_ip)
		sh_printf(c, "%s\n", ip);
	return !net_ip;
}

/* ---- GPIO ---- */

static int gpio_num(struct sh_ctx *c, const char *s)
{
	sh_int n;

	if (sh_arg_int(c, s, &n))
		return -1;
#if CONFIG_IDF_TARGET_ESP8266
	/* GPIO6-11 are the flash */
	if (n < 0 || !GPIO_IS_VALID_GPIO(n) || (n >= 6 && n <= 11)) {
#else
	if (n < 0 || !GPIO_IS_VALID_GPIO(n)) {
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

static const struct sh_cmd gpio_sub[] = {
	{ "read",  g_read,  "read n - prints the level of pin n" },
	{ "write", g_write, "write n v - drives pin n to v (0 or 1)" },
	{ "mode",  g_mode,  "mode n in|out|od|up|down|float - direction or pull" },
};

static int c_gpio(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, gpio_sub, sizeof(gpio_sub) / sizeof(gpio_sub[0]));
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

/* ---- SD card ---- */

#if CONFIG_ESH_SD_SDMMC || CONFIG_ESH_SD_SPI
#include "sdmmc_cmd.h"

static int sd_info(struct sh_ctx *c, int argc, char **argv)
{
	sdmmc_card_t *card = esp_sd_card();

	if (!card) {
		sh_puts(c, "no card\n");
		return 1;
	}
	sh_printf(c, "%s, %s, %lu MB\n", card->cid.name,
	          card->is_mmc ? "MMC" : (card->ocr & (1 << 30)) ? "SDHC/SDXC" : "SDSC",
	          (unsigned long)((uint64_t)card->csd.capacity * card->csd.sector_size >> 20));
	return 0;
}

static int sd_mount(struct sh_ctx *c, int argc, char **argv)
{
	if (esp_sd_mount()) {
		sh_eprintf(c, "sd: no card, or not FAT formatted\n");
		return 1;
	}
	return 0;
}

static int sd_unmount(struct sh_ctx *c, int argc, char **argv)
{
	return esp_sd_unmount() ? 1 : 0;
}

static const struct sh_cmd sd_sub[] = {
	{ "info",    sd_info,    "info - the card's name, type and size" },
	{ "mount",   sd_mount,   "mount - use the card inserted, as /sd" },
	{ "unmount", sd_unmount, "unmount - before removing the card (close its files first)" },
};

static int c_sd(struct sh_ctx *c, int argc, char **argv)
{
	if (argc == 1)
		return sd_info(c, argc, argv);
	return sh_subcmd(c, argc, argv, sd_sub, sizeof(sd_sub) / sizeof(sd_sub[0]));
}
#endif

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

SH_CMD_TABLE(esp_cmds,
#if !CONFIG_ESH_QEMU_ETH
	{ "wifi",   c_wifi,   "wifi connect|status|scan|off ... - Wi-Fi network" },
#endif
	{ "ip",     c_ip,     "ip - prints the address, also in $IP" },
#if CONFIG_ESH_SD_SDMMC || CONFIG_ESH_SD_SPI
	{ "sd",     c_sd,     "sd [info|mount|unmount] - the SD card, seen as /sd" },
#endif
	{ "gpio",   c_gpio,   "gpio read|write|mode n ... - pins" },
	{ "mem",    c_mem,    "mem read|write|dump addr ... - memory and registers" },
	{ "peek",   c_peek,   "peek addr - read a byte (decimal)" },
	{ "poke",   c_poke,   "poke addr value - write a byte" },
	{ "heap",   c_heap,   "heap - free memory" },
	{ "reboot", c_reboot, "reboot - restarts the board" },
);

void esp_cmds_register(void)
{
	sh_register(&esp_cmds);
}
