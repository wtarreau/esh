/*
 * esh firmware for ESP-IDF and ESP8266_RTOS_SDK, and for the Wio Terminal
 * and the RP2040 (port/wio, port/rp2040, whose sketches call app_main()
 * and give the CONFIG_* values menuconfig gives here): an application
 * whose only job is the shell.
 * It sets up what an application would (NVS, network, file system of the
 * flash, SD card), shows it to the shell and starts it (see
 * components/esh/include/esh.h).
 *
 *   - Wi-Fi (espux's station) joins the network saved by "wifi connect"
 *     or, the first time, the one of the configuration, and joins it
 *     again after losing it; SNTP sets the clock. With
 *     CONFIG_ESH_QEMU_ETH, QEMU's Ethernet is used instead.
 *   - LittleFS (ESP32) or SPIFFS (ESP8266) on the "storage" partition is
 *     the root of the shell's files, the SD card its directory "sd" and
 *     the RAM disk "ram", all of them espux's, as is the display (an
 *     LCD or an OLED, see "espux board").
 */
#include <stdio.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#include "espux_hw.h"
#include "espux_storage.h"
#include "espux_net.h"
#include "espux_ramfs.h"
#include "esh.h"
#include "board.h"
#include "esh_version.h"

#define FS_DIR   "/f"
#define FS_LABEL "storage"
#define SD_DIR   "/sdcard"

/* ---- network, where espux has one ---- */

#if UX_HAVE_NET
/* NULL if the network is set up (espux's), otherwise what failed */
static const char *net_init(void)
{
	ux_err_t e = ux_nvs_init(1);

	/* Wi-Fi keeps its calibration and settings there */
	if (e == UX_ENOENT)
		return "no \"nvs\" partition";
	if (e != UX_OK)
		return "NVS cannot be used";
#if CONFIG_ESH_QEMU_ETH
	if (ux_eth_qemu_start() != UX_OK)
		return "no Ethernet";
#else
	e = ux_wifi_start();
	if (e != UX_OK)
		return e == UX_ENOMEM ? "out of memory" : "Wi-Fi cannot start";
	/* the network saved by "wifi connect", or the configured one */
	if (ux_wifi_join(NULL, NULL) == UX_ENOENT && CONFIG_ESH_WIFI_SSID[0]) {
#ifdef CONFIG_ESH_WIFI_PASSWORD
		ux_wifi_join(CONFIG_ESH_WIFI_SSID, CONFIG_ESH_WIFI_PASSWORD);
#else
		ux_wifi_join(CONFIG_ESH_WIFI_SSID, NULL);
#endif
	}
#endif
	/* the clock, once the network is up (SNTP retries meanwhile) */
	if (*CONFIG_ESH_NTP_SERVER)
		ux_ntp_start(CONFIG_ESH_NTP_SERVER);
	return NULL;
}
#endif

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

static int sd_info(struct esh_ctx *c, int argc, char **argv)
{
	struct ux_sd_info i;

	if (ux_sd_info(&i) != UX_OK) {
		esh_puts(c, "no card\n");
		return 1;
	}
	esh_printf(c, "%s, %s, %lu MB\n", i.name, i.type, i.mb);
	return 0;
}

static int sd_cmd_mount(struct esh_ctx *c, int argc, char **argv)
{
	if (sd_check()) {
		esh_eprintf(c, "sd: no card, or not FAT formatted\n");
		return 1;
	}
	return 0;
}

/* the card is mounted again when used next */
static int sd_cmd_unmount(struct esh_ctx *c, int argc, char **argv)
{
	return ux_sd_unmount() == UX_OK ? 0 : 1;
}

static const struct esh_subcmd sd_sub[] = {
	{ "info",    sd_info,        "info - the card's name, type and size" },
	{ "mount",   sd_cmd_mount,   "mount - use the card inserted now, as /sd" },
	{ "unmount", sd_cmd_unmount, "unmount - before removing the card (close its files first)" },
};

static int c_sd(struct esh_ctx *c, int argc, char **argv)
{
	if (argc == 1)
		return sd_info(c, argc, argv);
	return esh_subcmd(c, argc, argv);
}

ESH_CMD_TABLE(esh_sd_cmds,
	{ "sd", c_sd, "sd [info|mount|unmount] - the SD card, seen as /sd", ESH_SUB(sd_sub) },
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
	if (esh_lcd_init())
		printf("esh: the LCD cannot be set up\n");
#endif
#if CONFIG_UX_OLED_SSD1306 && ESH_DISP
	if (oled_init())
		printf("esh: no OLED on I2C (SDA %d, SCL %d)\n", CONFIG_UX_OLED_SDA, CONFIG_UX_OLED_SCL);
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
		esh_register(&esh_sd_cmds);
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
#if UX_HAVE_NET
	err = net_init();
	if (err)
		printf("esh: no network: %s\n", err);
#else
	(void)err;
#endif
	/* the firmware is the shell: every command group and service, as
	 * set in menuconfig ("esh")
	 */
	struct esh_config cfg = ESH_CONFIG_DEFAULT();

	cfg.version = ESH_VERSION;
	/* for "version": two images of the same version told apart */
	esh_build = ESH_BUILD;
	esh_init(&cfg);
	esh_register_board_cmds();
	if (cfg.console != ESH_CONSOLE_NONE && esh_console_open(cfg.console, cfg.uart_baud))
		printf("esh: the console cannot be opened\n");
	if (cfg.telnet_port)
		esh_telnet_start(cfg.telnet_port, cfg.sessions);
	esh_bt_start();
	esh_buttons_follow(cfg.buttons);
	esh_console_shell();
}
