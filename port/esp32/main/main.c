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
 *     the root of the shell's files, and the SD card its directory "sd".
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
#include "esp_spiffs.h"
#include "lwip/apps/sntp.h"
#else
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_littlefs.h"
#include "esp_partition.h"
#if CONFIG_ESH_QEMU_ETH
#include "esp_eth.h"
#endif
#endif
#include "espux_hw.h"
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

/* ---- file system of the flash ---- */

static int fs_info(const char *path, long *total, long *used)
{
	size_t t, u;

#if CONFIG_IDF_TARGET_ESP8266
	if (esp_spiffs_info(FS_LABEL, &t, &u) != ESP_OK)
#else
	if (esp_littlefs_info(FS_LABEL, &t, &u) != ESP_OK)
#endif
		return -1;
	*total = t >> 10;
	*used = u >> 10;
	return 0;
}

/* 0 if mounted, -1 without a "storage" partition, -2 if it fails */
static int fs_init(void)
{
#if CONFIG_IDF_TARGET_ESP8266
	esp_vfs_spiffs_conf_t conf = {
		.base_path = FS_DIR,
		.partition_label = FS_LABEL,
		.max_files = 8,
		.format_if_mount_failed = true,
	};
	esp_err_t e = esp_vfs_spiffs_register(&conf);

	if (e != ESP_OK)
		return e == ESP_ERR_NOT_FOUND ? -1 : -2;
	return esh_mount("", FS_DIR, ESH_FLAT, fs_info, NULL);
#else
	esp_vfs_littlefs_conf_t conf = {
		.base_path = FS_DIR,
		.partition_label = FS_LABEL,
		.format_if_mount_failed = true,
	};

	if (!esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, FS_LABEL))
		return -1;
	/* a blank flash is reported as corrupted before being formatted */
	esp_log_level_set("esp_littlefs", ESP_LOG_NONE);
	if (esp_vfs_littlefs_register(&conf) != ESP_OK)
		return -2;
	return esh_mount("", FS_DIR, 0, fs_info, NULL);
#endif
}

/* ---- SD card, mounted at SD_DIR and seen as "sd" ----
 *
 * The card may be removed, inserted or swapped at any time between two
 * commands: before it is used, sd_check() reads its first sector again and
 * compares it with the one read at mount time. A card inserted since is
 * not initialized and cannot return data (on SPI, it is not even in SPI
 * mode, and its silence reads as a valid status, so that a status command
 * does not tell), and a different card has a different first sector (its
 * partition table or boot sector, which writing files does not change).
 * What is in the slot is then mounted again.
 */

#if CONFIG_ESH_SD_SDMMC || CONFIG_ESH_SD_SPI
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "esp_heap_caps.h"
#include "driver/gpio.h"
#if CONFIG_ESH_SD_SDMMC
#include "driver/sdmmc_host.h"
#else
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#endif

static sdmmc_card_t *sd_card;
static uint8_t *sd_sec0, *sd_buf;	/* sector 0 at mount time, read buffer */
static SemaphoreHandle_t sd_lock;	/* shells may check it at once */

static int sd_fs_info(const char *path, long *total, long *used)
{
	uint64_t tb, fb;

	if (esp_vfs_fat_info(path, &tb, &fb) != ESP_OK)
		return -1;
	*total = tb >> 10;
	*used = (tb - fb) >> 10;
	return 0;
}

/* mounts the card in the slot, with sd_lock held */
static int sd_mount(void)
{
	esp_vfs_fat_sdmmc_mount_config_t mc = {
		.format_if_mount_failed = false,
		.max_files = 5,
		.allocation_unit_size = 16 * 1024,
	};
	esp_err_t e;

	/* a missing card is not an error worth the driver's messages */
	esp_log_level_set("*", ESP_LOG_NONE);
#if CONFIG_ESH_SD_SDMMC
	sdmmc_host_t host = SDMMC_HOST_DEFAULT();
	sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();

	slot.width = CONFIG_ESH_SD_WIDTH;
	slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
	e = esp_vfs_fat_sdmmc_mount(SD_DIR, &host, &slot, &mc, &sd_card);
#else
	sdmmc_host_t host = SDSPI_HOST_DEFAULT();
	sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();

	/* the other device must not answer on the bus (the LCD's driver
	 * already keeps its chip select high)
	 */
#if CONFIG_ESH_LCD_ILI9341
	if (CONFIG_ESH_SD_OTHER_CS >= 0 && CONFIG_ESH_SD_OTHER_CS != CONFIG_ESH_LCD_CS) {
#else
	if (CONFIG_ESH_SD_OTHER_CS >= 0) {
#endif
		gpio_reset_pin(CONFIG_ESH_SD_OTHER_CS);
		gpio_set_direction(CONFIG_ESH_SD_OTHER_CS, GPIO_MODE_OUTPUT);
		gpio_set_level(CONFIG_ESH_SD_OTHER_CS, 1);
	}
	if (spi_bus() < 0) {
		esp_log_level_set("*", ESP_LOG_ERROR);
		return -1;
	}
	slot.gpio_cs = CONFIG_ESH_SD_CS;
	slot.host_id = spi_bus();
	e = esp_vfs_fat_sdspi_mount(SD_DIR, &host, &slot, &mc, &sd_card);
#endif
	if (e == ESP_OK && sdmmc_read_sectors(sd_card, sd_sec0, 0, 1) != ESP_OK) {
		esp_vfs_fat_sdcard_unmount(SD_DIR, sd_card);
		e = ESP_FAIL;
	}
	esp_log_level_set("*", ESP_LOG_ERROR);
	if (e != ESP_OK) {
		sd_card = NULL;
		return -1;
	}
	return 0;
}

/* 1 if the mounted card is still there and the same, with sd_lock held */
static int sd_same(void)
{
	esp_err_t e;

	esp_log_level_set("*", ESP_LOG_NONE);
	e = sdmmc_read_sectors(sd_card, sd_buf, 0, 1);
	esp_log_level_set("*", ESP_LOG_ERROR);
	return e == ESP_OK && !memcmp(sd_buf, sd_sec0, 512);
}

/* 0 if a card is mounted and still answers, after mounting it if needed */
static int sd_check(void)
{
	int r;

	xSemaphoreTake(sd_lock, portMAX_DELAY);
	if (sd_card && !sd_same()) {
		/* removed or swapped: the old card's state must go */
		esp_vfs_fat_sdcard_unmount(SD_DIR, sd_card);
		sd_card = NULL;
	}
	r = sd_card ? 0 : sd_mount();
	xSemaphoreGive(sd_lock);
	return r;
}

static int sd_info(struct sh_ctx *c, int argc, char **argv)
{
	if (sd_check()) {
		sh_puts(c, "no card\n");
		return 1;
	}
	sh_printf(c, "%s, %s, %lu MB\n", sd_card->cid.name,
	          sd_card->is_mmc ? "MMC" : (sd_card->ocr & (1 << 30)) ? "SDHC/SDXC" : "SDSC",
	          (unsigned long)((uint64_t)sd_card->csd.capacity * sd_card->csd.sector_size >> 20));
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
	int r = 1;

	xSemaphoreTake(sd_lock, portMAX_DELAY);
	if (sd_card) {
		esp_vfs_fat_sdcard_unmount(SD_DIR, sd_card);
		sd_card = NULL;
		r = 0;
	}
	xSemaphoreGive(sd_lock);
	return r;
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

#if CONFIG_IDF_TARGET_ESP32
#include "soc/dport_reg.h"

/* What a previous firmware left in the SPI controllers and their DMA
 * survives a software restart, which older IDFs did not reset: the
 * ODROID-GO launcher, after flashing, restarts with its HSPI still in use
 * and connected to DMA channel 1. The driver only enables the clocks and
 * connects its host to a channel without disconnecting the others, so
 * that a host other than the launcher's would share its channel and no
 * transfer would work until a power cycle (as ebasic on VSPI saw). All of
 * it is reset before any use, as recent IDFs do when restarting.
 */
static void spi_reset(void)
{
	DPORT_SET_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG,
	                        DPORT_SPI2_RST | DPORT_SPI3_RST | DPORT_SPI_DMA_RST);
	DPORT_CLEAR_PERI_REG_MASK(DPORT_PERIP_RST_EN_REG,
	                          DPORT_SPI2_RST | DPORT_SPI3_RST | DPORT_SPI_DMA_RST);
	DPORT_REG_WRITE(DPORT_SPI_DMA_CHAN_SEL_REG, 0);
}
#else
static void spi_reset(void)
{
}
#endif

#if CONFIG_ESH_SD_SPI || CONFIG_ESH_LCD_ILI9341
int spi_bus(void)
{
	static int state;               /* 0: not tried, 1: ready, -1: failed */
	spi_bus_config_t bc = {
		.mosi_io_num = CONFIG_ESH_SD_MOSI,
		.miso_io_num = CONFIG_ESH_SD_MISO,
		.sclk_io_num = CONFIG_ESH_SD_SCK,
		.quadwp_io_num = -1,
		.quadhd_io_num = -1,
		.max_transfer_sz = 4096,
	};

	if (!state)
		state = spi_bus_initialize(SPI2_HOST, &bc, SPI_DMA_CH_AUTO) == ESP_OK ? 1 : -1;
	return state > 0 ? SPI2_HOST : -1;
}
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

#define BIT_IF(n) ((n) >= 0 && (n) < 64 ? 1ULL << (n) : 0)

/* the pins of the board's devices, refused by the shell's hardware
 * commands (espux) so that they cannot break the application's display
 * or SD card; the backlight stays free, for "pwm" to dim it
 */
static void pins_reserve(void)
{
	uint64_t r = 0;

#if CONFIG_ESH_SD_SPI || CONFIG_ESH_LCD_ILI9341
	r |= BIT_IF(CONFIG_ESH_SD_MOSI) | BIT_IF(CONFIG_ESH_SD_MISO) | BIT_IF(CONFIG_ESH_SD_SCK);
#endif
#if CONFIG_ESH_SD_SPI
	r |= BIT_IF(CONFIG_ESH_SD_CS) | BIT_IF(CONFIG_ESH_SD_OTHER_CS);
#elif CONFIG_ESH_SD_SDMMC && CONFIG_IDF_TARGET_ESP32
	/* the SD/MMC host's fixed pins: CLK, CMD, D0, then D1-D3 */
	r |= BIT_IF(14) | BIT_IF(15) | BIT_IF(2);
	if (CONFIG_ESH_SD_WIDTH == 4)
		r |= BIT_IF(4) | BIT_IF(12) | BIT_IF(13);
#endif
#if CONFIG_ESH_LCD_ILI9341
	r |= BIT_IF(CONFIG_ESH_LCD_CS) | BIT_IF(CONFIG_ESH_LCD_DC);
#endif
	ux_pin_reserve(r);
}

void app_main(void)
{
	const char *err;

	spi_reset();
#if CONFIG_ESH_LCD_ILI9341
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
#if CONFIG_ESH_SD_SDMMC || CONFIG_ESH_SD_SPI
	sd_lock = xSemaphoreCreateMutex();
	/* DMA capable, for the SD/MMC and SPI hosts */
	sd_sec0 = heap_caps_malloc(512, MALLOC_CAP_DMA);
	sd_buf = heap_caps_malloc(512, MALLOC_CAP_DMA);
	if (!sd_lock || !sd_sec0 || !sd_buf)
		printf("esh: out of memory for the SD card\n");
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
	pins_reserve();
	esh_start(&cfg);
}
