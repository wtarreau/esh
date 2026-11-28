/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK port: time, the file system of the
 * internal flash (LittleFS on ESP32, SPIFFS on ESP8266), the SD card seen
 * as directory "sd" at its root, and lwIP sockets.
 */
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#if CONFIG_IDF_TARGET_ESP8266
#include "esp_spiffs.h"
#else
#include "esp_littlefs.h"
#include "esp_partition.h"
#endif
#if CONFIG_ESH_SD_SDMMC || CONFIG_ESH_SD_SPI
#define HAVE_SD 1
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/gpio.h"
#if CONFIG_ESH_SD_SDMMC
#include "driver/sdmmc_host.h"
#else
#include "driver/sdspi_host.h"
#include "driver/spi_common.h"
#endif
#endif
#include "sh.h"
#include "port_esp.h"

#define FS_DIR   "/f"
#define FS_LABEL "storage"
#define SD_DIR   "/sdcard"

/* ---- time ---- */

unsigned long port_ms(void)
{
	return (unsigned long)(esp_timer_get_time() / 1000);
}

void port_sleep_ms(unsigned long ms)
{
	vTaskDelay(ms ? pdMS_TO_TICKS(ms) : 1);
}

/* lets the idle task run now and then for the task watchdog */
void port_yield(void)
{
	static unsigned long last;
	unsigned long now = port_ms();

	if (now - last >= 500) {
		last = now;
		vTaskDelay(1);
	}
}

/* ---- file system: directories on LittleFS, flat on SPIFFS ---- */

/* 0 if mounted, -1 without a "storage" partition, -2 if it fails */
int esp_fs_init(void)
{
#if CONFIG_IDF_TARGET_ESP8266
	esp_vfs_spiffs_conf_t conf = {
		.base_path = FS_DIR,
		.partition_label = FS_LABEL,
		.max_files = 8,
		.format_if_mount_failed = true,
	};

	esp_err_t e = esp_vfs_spiffs_register(&conf);

	return e == ESP_OK ? 0 : e == ESP_ERR_NOT_FOUND ? -1 : -2;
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
	return esp_vfs_littlefs_register(&conf) == ESP_OK ? 0 : -2;
#endif
}

/* ---- SD card, mounted at SD_DIR and seen as "sd" ---- */

#if HAVE_SD
static sdmmc_card_t *sd_card;

void *esp_sd_card(void)
{
	return sd_card;
}

int esp_sd_mount(void)
{
	esp_vfs_fat_sdmmc_mount_config_t mc = {
		.format_if_mount_failed = false,
		.max_files = 5,
		.allocation_unit_size = 16 * 1024,
	};
	esp_err_t e;

	if (sd_card)
		return 0;
	/* a missing card is not an error worth the driver's messages */
	esp_log_level_set("*", ESP_LOG_NONE);
#if CONFIG_ESH_SD_SDMMC
	sdmmc_host_t host = SDMMC_HOST_DEFAULT();
	sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();

	slot.width = CONFIG_ESH_SD_WIDTH;
	slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
	e = esp_vfs_fat_sdmmc_mount(SD_DIR, &host, &slot, &mc, &sd_card);
#else
	static int bus;
	sdmmc_host_t host = SDSPI_HOST_DEFAULT();
	sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();

	if (CONFIG_ESH_SD_OTHER_CS >= 0) {
		/* the other device must not answer on the bus */
		gpio_reset_pin(CONFIG_ESH_SD_OTHER_CS);
		gpio_set_direction(CONFIG_ESH_SD_OTHER_CS, GPIO_MODE_OUTPUT);
		gpio_set_level(CONFIG_ESH_SD_OTHER_CS, 1);
	}
	if (!bus) {
		spi_bus_config_t bc = {
			.mosi_io_num = CONFIG_ESH_SD_MOSI,
			.miso_io_num = CONFIG_ESH_SD_MISO,
			.sclk_io_num = CONFIG_ESH_SD_SCK,
			.quadwp_io_num = -1,
			.quadhd_io_num = -1,
			.max_transfer_sz = 4096,
		};

		if (spi_bus_initialize(host.slot, &bc, SDSPI_DEFAULT_DMA) != ESP_OK) {
			esp_log_level_set("*", ESP_LOG_ERROR);
			return -1;
		}
		bus = 1;
	}
	slot.gpio_cs = CONFIG_ESH_SD_CS;
	slot.host_id = host.slot;
	e = esp_vfs_fat_sdspi_mount(SD_DIR, &host, &slot, &mc, &sd_card);
#endif
	esp_log_level_set("*", ESP_LOG_ERROR);
	if (e != ESP_OK) {
		sd_card = NULL;
		return -1;
	}
	return 0;
}

int esp_sd_unmount(void)
{
	if (!sd_card)
		return -1;
	esp_vfs_fat_sdcard_unmount(SD_DIR, sd_card);
	sd_card = NULL;
	return 0;
}

/* "sd" or "sd/..." while a card is mounted */
static int on_sd(const char *name)
{
	return sd_card && name[0] == 's' && name[1] == 'd' && (!name[2] || name[2] == '/');
}
#else
#define on_sd(name) 0
#endif

#define PATH_SZ (SH_PATH_MAX + sizeof(FS_DIR) + 1)

/* path from the core, mapped below the mount point into buf; the root ""
 * only when root_ok. SPIFFS takes '/' as part of flat names.
 */
static const char *fs_path(const char *name, char *buf, int size, int root_ok)
{
	if (!*name && !root_ok)
		return NULL;
	if (name[0] == '/' || strstr(name, "//") || (*name && name[strlen(name) - 1] == '/'))
		return NULL;
	if (on_sd(name)) {
		if (sh_snprintf(buf, size, SD_DIR "%s", name + 2) >= size)
			return NULL;
	} else if (sh_snprintf(buf, size, FS_DIR "%s%s", *name ? "/" : "", name) >= size)
		return NULL;
	return buf;
}

/* handles are fd + 1, plus RO for files opened read-only: LittleFS
 * asserts instead of failing when they are written to
 */
#define RO       0x10000
#define FD2H(fd) ((void *)(intptr_t)((fd) + 1))
#define H2FD(h)  ((int)((intptr_t)(h) & (RO - 1)) - 1)

void *port_fs_open(const char *name, const char *mode)
{
	char path[PATH_SZ];
	int flags, fd;

	if (!fs_path(name, path, sizeof(path), 0))
		return NULL;
	switch (mode[0]) {
	case 'r': flags = O_RDONLY; break;
	case 'w': flags = O_WRONLY | O_CREAT | O_TRUNC; break;
	case 'a': flags = O_WRONLY | O_CREAT | O_APPEND; break;
	default: return NULL;
	}
	if (mode[1] == '+')
		flags = (flags & ~O_ACCMODE) | O_RDWR;
	fd = open(path, flags, 0666);
	if (fd < 0)
		return NULL;
	return (void *)((intptr_t)FD2H(fd) | (flags == O_RDONLY ? RO : 0));
}

int port_fs_read(void *f, void *buf, int len)
{
	return read(H2FD(f), buf, len);
}

int port_fs_write(void *f, const void *buf, int len)
{
	if ((intptr_t)f & RO)
		return -1;
	return write(H2FD(f), buf, len);
}

long port_fs_seek(void *f, long off, int whence)
{
	return lseek(H2FD(f), off, whence == SH_SEEK_SET ? SEEK_SET : whence == SH_SEEK_CUR ? SEEK_CUR : SEEK_END);
}

void port_fs_close(void *f)
{
	close(H2FD(f));
}

int port_fs_remove(const char *name)
{
	char path[PATH_SZ];

	return fs_path(name, path, sizeof(path), 0) ? unlink(path) : -1;
}

int port_fs_rename(const char *from, const char *to)
{
	char a[PATH_SZ], b[PATH_SZ];

	if (!fs_path(from, a, sizeof(a), 0) || !fs_path(to, b, sizeof(b), 0))
		return -1;
	return rename(a, b);
}

int port_fs_mkdir(const char *name)
{
#if CONFIG_IDF_TARGET_ESP8266
	return -1;
#else
	char path[PATH_SZ];

	return fs_path(name, path, sizeof(path), 0) ? mkdir(path, 0777) : -1;
#endif
}

int port_fs_rmdir(const char *name)
{
#if CONFIG_IDF_TARGET_ESP8266
	return -1;
#else
	char path[PATH_SZ];

	return fs_path(name, path, sizeof(path), 0) ? rmdir(path) : -1;
#endif
}

int port_fs_stat(const char *name, long *size)
{
	char path[PATH_SZ];
	struct stat st;

	/* mount points cannot be stat()ed on SPIFFS nor FAT */
	if (!*name || (on_sd(name) && !name[2]))
		return 1;
	if (!fs_path(name, path, sizeof(path), 0) || stat(path, &st))
		return -1;
	if (S_ISDIR(st.st_mode))
		return 1;
	*size = st.st_size;
	return 0;
}

static int name_cmp(const void *a, const void *b)
{
	return strcmp(*(char * const *)a, *(char * const *)b);
}

int port_fs_list(const char *dir, int (*cb)(void *arg, const char *name, long size), void *arg)
{
	char path[PATH_SZ], **names = NULL, **nn;
	struct dirent *de;
	long size;
	int n = 0, i, r;
	DIR *d;

#if CONFIG_IDF_TARGET_ESP8266
	if (*dir)
		return -1;
#endif
	if (!fs_path(dir, path, sizeof(path), 1) || port_fs_stat(dir, &size) != 1 || !(d = opendir(path)))
		return -1;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		nn = realloc(names, (n + 1) * sizeof(*names));
		if (!nn)
			break;
		names = nn;
		names[n] = strdup(de->d_name);
		if (!names[n])
			break;
		n++;
	}
	closedir(d);
#if HAVE_SD
	/* the card appears as directory "sd" at the root, above a directory of
	 * the flash of the same name
	 */
	if (!*dir && sd_card) {
		for (i = 0; i < n && strcmp(names[i], "sd"); i++)
			;
		if (i == n && (nn = realloc(names, (n + 1) * sizeof(*names)))) {
			names = nn;
			if ((names[n] = strdup("sd")))
				n++;
		}
	}
#endif
	if (n)
		qsort(names, n, sizeof(*names), name_cmp);
	for (i = 0; i < n; i++) {
		if (sh_snprintf(path, sizeof(path), "%s%s%s", dir, *dir ? "/" : "", names[i]) >= (int)sizeof(path))
			continue;
		r = port_fs_stat(path, &size);
		if (r >= 0 && cb(arg, names[i], r ? -1 : size))
			break;
	}
	for (i = 0; i < n; i++)
		free(names[i]);
	free(names);
	return 0;
}

/* in kB, as SD cards are larger than a long */
int port_fs_info(const char *dir, long *total, long *used)
{
	size_t t, u;

#if HAVE_SD
	if (on_sd(dir)) {
		uint64_t tb, fb;

		if (esp_vfs_fat_info(SD_DIR, &tb, &fb) != ESP_OK)
			return -1;
		*total = tb >> 10;
		*used = (tb - fb) >> 10;
		return 0;
	}
#endif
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

/* ---- lwIP sockets (IPv4) ---- */

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* 1 if readable, 0 on timeout, <0 on error */
static int wait_fd(int fd, int timeout_ms)
{
	struct timeval tv, *tp = NULL;
	fd_set rd;

	FD_ZERO(&rd);
	FD_SET(fd, &rd);
	if (timeout_ms >= 0) {
		tv.tv_sec = timeout_ms / 1000;
		tv.tv_usec = timeout_ms % 1000 * 1000;
		tp = &tv;
	}
	return select(fd + 1, &rd, NULL, NULL, tp);
}

static int resolve(const char *host, int port, int type, struct sockaddr_in *sa)
{
	struct addrinfo hints, *ai;

	memset(sa, 0, sizeof(*sa));
	sa->sin_family = AF_INET;
	sa->sin_port = htons(port);
	if (!strcmp(host, "localhost"))
		host = "127.0.0.1";
	if (inet_aton(host, &sa->sin_addr))
		return 0;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = type;
	if (getaddrinfo(host, NULL, &hints, &ai) || !ai)
		return -1;
	sa->sin_addr = ((struct sockaddr_in *)ai->ai_addr)->sin_addr;
	freeaddrinfo(ai);
	return 0;
}

static void fmt_peer(const struct sockaddr_in *sa, char *buf, int len)
{
	uint32_t a = ntohl(sa->sin_addr.s_addr);

	sh_snprintf(buf, len, "%u.%u.%u.%u:%u", (unsigned)(a >> 24), (unsigned)(a >> 16) & 255,
	            (unsigned)(a >> 8) & 255, (unsigned)a & 255, (unsigned)ntohs(sa->sin_port));
}

int port_tcp_connect(const char *host, int port)
{
	struct sockaddr_in sa;
	int s;

	if (resolve(host, port, SOCK_STREAM, &sa))
		return -1;
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s >= 0 && connect(s, (void *)&sa, sizeof(sa))) {
		close(s);
		s = -1;
	}
	return s;
}

static int bind_any(int s, int port)
{
	struct sockaddr_in sa;
	int one = 1;

	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	return bind(s, (void *)&sa, sizeof(sa));
}

int port_tcp_listen(int port)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);

	if (s < 0)
		return -1;
	if (bind_any(s, port) || listen(s, 2)) {
		close(s);
		return -1;
	}
	return s;
}

int port_tcp_accept(int lsock, int timeout_ms, char *peer, int peerlen)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	int s, r = wait_fd(lsock, timeout_ms);

	if (r == 0)
		return SH_TIMEOUT;
	if (r < 0)
		return -1;
	s = accept(lsock, (void *)&sa, &sl);
	if (s >= 0 && peer)
		fmt_peer(&sa, peer, peerlen);
	return s;
}

int port_udp_open(int port)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);

	if (s < 0 || !port)
		return s;
	if (bind_any(s, port)) {
		close(s);
		return -1;
	}
	return s;
}

int port_sock_send(int s, const void *buf, int len)
{
	const char *p = buf;
	int done = 0, n;

	while (done < len) {
		n = send(s, p + done, len - done, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return done ? done : -1;
		done += n;
	}
	return done;
}

int port_sock_recv(int s, void *buf, int len, int timeout_ms)
{
	int r = wait_fd(s, timeout_ms);

	if (r == 0)
		return SH_TIMEOUT;
	if (r < 0)
		return -1;
	return recv(s, buf, len, 0);
}

int port_udp_sendto(int s, const char *host, int port, const void *buf, int len)
{
	struct sockaddr_in sa;

	if (resolve(host, port, SOCK_DGRAM, &sa))
		return -1;
	return sendto(s, buf, len, 0, (void *)&sa, sizeof(sa));
}

int port_udp_recvfrom(int s, void *buf, int len, int timeout_ms, char *from, int fromlen, int *fport)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	char *colon;
	int r = wait_fd(s, timeout_ms);

	if (r == 0)
		return SH_TIMEOUT;
	if (r < 0)
		return -1;
	r = recvfrom(s, buf, len, 0, (void *)&sa, &sl);
	if (r >= 0) {
		fmt_peer(&sa, from, fromlen);
		colon = strchr(from, ':');
		if (colon)
			*colon = 0;
		*fport = ntohs(sa.sin_port);
	}
	return r;
}

void port_sock_close(int s)
{
	close(s);
}
