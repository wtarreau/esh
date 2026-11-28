/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK port: time, the file system of the
 * internal flash (LittleFS on ESP32, SPIFFS on ESP8266) and lwIP sockets.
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
#include "sh.h"
#include "port_esp.h"

#define FS_DIR   "/f"
#define FS_LABEL "storage"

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
	if (sh_snprintf(buf, size, FS_DIR "%s%s", *name ? "/" : "", name) >= size)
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

	if (!*name)
		return 1;	/* the mount point cannot be stat()ed on SPIFFS */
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

/* in kB, like the other ports */
int port_fs_info(const char *dir, long *total, long *used)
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
