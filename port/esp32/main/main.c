/*
 * esh firmware for ESP-IDF and ESP8266_RTOS_SDK: an application whose only
 * job is the shell. It sets up what an application would (NVS, network,
 * file system of the flash, SD card), shows it to the shell and starts it
 * (see components/esh/include/esh.h).
 *
 *   - Wi-Fi joins the network saved by "wifi connect" or, the first time,
 *     the one of the configuration, and joins it again after losing it.
 *     With CONFIG_ESH_QEMU_ETH, QEMU's Ethernet is used instead.
 *   - LittleFS (ESP32) or SPIFFS (ESP8266) on the "storage" partition is
 *     the root of the shell's files, the SD card its directory "sd" and
 *     the RAM disk "ram", all of them espux's, as is the display.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#if CONFIG_IDF_TARGET_ESP8266
#include "tcpip_adapter.h"
#include "lwip/apps/sntp.h"
#else
#include "esp_netif.h"
#include "esp_sntp.h"
#if CONFIG_ESH_QEMU_ETH
#include "esp_eth.h"
#endif
#endif
#include "espux_hw.h"
#include "espux_storage.h"
#include "espux_ramfs.h"
#include "esh.h"
#include "board.h"
#include "esh_version.h"

#define FS_DIR   "/f"
#define FS_LABEL "storage"
#define SD_DIR   "/sdcard"

/* ---- network ---- */

#if !CONFIG_ESH_QEMU_ETH
/* joins the configured network at startup and after losing it; none
 * after "wifi off"
 */
static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	wifi_config_t wc;

	if ((id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED) &&
	    esp_wifi_get_config(WIFI_IF_STA, &wc) == ESP_OK && wc.sta.ssid[0])
		esp_wifi_connect();
}
#endif

/* asks the time server again as soon as there is an address, instead of
 * at SNTP's next retry, up to 15 seconds later
 */
static void ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
#if CONFIG_IDF_TARGET_ESP8266
	if (id == IP_EVENT_STA_GOT_IP && sntp_enabled()) {
		sntp_stop();
		sntp_init();
	}
#else
	if (id == IP_EVENT_STA_GOT_IP || id == IP_EVENT_ETH_GOT_IP)
		sntp_restart();
#endif
}

/* NULL if the network is set up, otherwise what failed */
static const char *net_init(void)
{
	esp_err_t e;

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
		return "no \"nvs\" partition";
	esp_event_loop_create_default();
	esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, ip_event, NULL);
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
			return "no Ethernet";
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
		esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
		e = esp_wifi_init(&cfg);
		if (e != ESP_OK)
			return esp_err_to_name(e);
		esp_wifi_set_mode(WIFI_MODE_STA);
		/* the network saved by "wifi connect", or the configured one */
		if (esp_wifi_get_config(WIFI_IF_STA, &wc) == ESP_OK && !wc.sta.ssid[0] &&
		    CONFIG_ESH_WIFI_SSID[0]) {
			memset(&wc, 0, sizeof(wc));
			strncpy((char *)wc.sta.ssid, CONFIG_ESH_WIFI_SSID, sizeof(wc.sta.ssid) - 1);
#ifdef CONFIG_ESH_WIFI_PASSWORD
			strncpy((char *)wc.sta.password, CONFIG_ESH_WIFI_PASSWORD, sizeof(wc.sta.password) - 1);
#endif
			esp_wifi_set_config(WIFI_IF_STA, &wc);
		}
		e = esp_wifi_start();
		if (e != ESP_OK)
			return esp_err_to_name(e);
	}
#endif
	/* the clock, once the network is up (SNTP retries meanwhile) */
	if (*CONFIG_ESH_NTP_SERVER) {
#if CONFIG_IDF_TARGET_ESP8266
		sntp_setoperatingmode(SNTP_OPMODE_POLL);
		sntp_setservername(0, CONFIG_ESH_NTP_SERVER);
		sntp_init();
#else
		esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
		esp_sntp_setservername(0, CONFIG_ESH_NTP_SERVER);
		esp_sntp_init();
#endif
	}
	return NULL;
}

/* ---- file system of the flash (espux) ---- */

static int fs_info(const char *path, long *total, long *used)
{
	return ux_flash_info(FS_LABEL, total, used) == UX_OK ? 0 : -1;
}

/* 0 if mounted, -1 without a "storage" partition, -2 if it fails */
static int fs_init(void)
{
	switch (ux_flash_mount(FS_DIR, FS_LABEL, 8)) {
	case UX_OK:
		break;
	case UX_ENOENT:
		return -1;
	default:
		return -2;
	}
	return esh_mount("", FS_DIR, ux_flash_flat() ? ESH_FLAT : 0, fs_info, NULL);
}

/* ---- SD card (espux), mounted at SD_DIR and seen as "sd" ----
 *
 * The card may be removed, inserted or swapped at any time between two
 * commands: espux checks it is still the same before it is used, and
 * mounts what is in the slot then.
 */

#if UX_HAVE_SD && (CONFIG_UX_SD_SDMMC || CONFIG_UX_SD_SPI)
#define HAVE_SD 1

static int sd_fs_info(const char *path, long *total, long *used)
{
	return ux_sd_df(total, used) == UX_OK ? 0 : -1;
}

/* 0 if a card is mounted and still answers, after mounting it if needed */
static int sd_check(void)
{
	return ux_sd_check() == UX_OK ? 0 : -1;
}

static int sd_info(struct sh_ctx *c, int argc, char **argv)
{
	struct ux_sd_info i;

	if (ux_sd_info(&i) != UX_OK) {
		sh_puts(c, "no card\n");
		return 1;
	}
	sh_printf(c, "%s, %s, %lu MB\n", i.name, i.type, i.mb);
	return 0;
}

static int sd_cmd_mount(struct sh_ctx *c, int argc, char **argv)
{
	if (sd_check()) {
		sh_eprintf(c, "sd: no card, or not FAT formatted\n");
		return 1;
	}
	return 0;
}

/* the card is mounted again when used next */
static int sd_cmd_unmount(struct sh_ctx *c, int argc, char **argv)
{
	return ux_sd_unmount() == UX_OK ? 0 : 1;
}

static const struct sh_cmd sd_sub[] = {
	{ "info",    sd_info,        "info - the card's name, type and size" },
	{ "mount",   sd_cmd_mount,   "mount - use the card inserted now, as /sd" },
	{ "unmount", sd_cmd_unmount, "unmount - before removing the card (close its files first)" },
};

static int c_sd(struct sh_ctx *c, int argc, char **argv)
{
	if (argc == 1)
		return sd_info(c, argc, argv);
	return sh_subcmd(c, argc, argv, sd_sub, sizeof(sd_sub) / sizeof(sd_sub[0]));
}

SH_CMD_TABLE(sd_cmds,
	{ "sd", c_sd, "sd [info|mount|unmount] - the SD card, seen as /sd" },
);
#endif

#if UX_ESP_IDF
/* "df" for the RAM disk: what its files hold, out of that plus the
 * memory left for them
 */
static int ram_info(const char *path, long *total, long *used)
{
	long bytes, avail;
	int files;

	ux_ramfs_usage(&files, &bytes, &avail);
	*used = bytes >> 10;
	*total = (bytes + avail) >> 10;
	return 0;
}
#endif

void app_main(void)
{
	const char *err;

#if CONFIG_UX_LCD_ILI9341
	/* before the SD card, which it would disturb otherwise */
	if (lcd_init())
		printf("esh: the LCD cannot be set up\n");
#endif
	switch (fs_init()) {
	case -1:
		printf("esh: no \"storage\" partition, so no files: flash the whole firmware\n"
		       "     with \"idf.py flash\" (not \"app-flash\") to get the partition table\n");
		break;
	case -2:
		printf("esh: the file system cannot be mounted\n");
		break;
	}
#if HAVE_SD
	if (ux_sd_init(SD_DIR, 5, NULL) != UX_OK)
		printf("esh: the SD card cannot be set up\n");
	else {
		sh_register(&sd_cmds);
		esh_mount("sd", SD_DIR, 0, sd_fs_info, sd_check);
		if (sd_check())
			printf("esh: no SD card (it is used when inserted)\n");
	}
#endif
#if UX_ESP_IDF
	/* espux's RAM disk, for temporary files which need not wear the
	 * flash out (in PSRAM when there is some)
	 */
	if (ux_ramfs_mount("/ram") == UX_OK)
		esh_mount("ram", "/ram", ESH_FLAT, ram_info, NULL);
#endif
	err = net_init();
	if (err)
		printf("esh: no network: %s\n", err);
	struct esh_config cfg = ESH_CONFIG_DEFAULT();

	cfg.version = ESH_VERSION;
	esh_start(&cfg);
}
