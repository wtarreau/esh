/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK port: time, the file systems mounted
 * by the application, seen as one tree, and lwIP sockets.
 */
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "esh.h"
#include "esh_priv.h"

/* ---- time ---- */

unsigned long port_ms(void)
{
	return (unsigned long)(esp_timer_get_time() / 1000);
}

void port_sleep_ms(unsigned long ms)
{
	vTaskDelay(ms ? pdMS_TO_TICKS(ms) : 1);
}

long long port_time(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec;
}

int port_settime(long long t)
{
	struct timeval tv = { .tv_sec = t };

	return settimeofday(&tv, NULL);
}

struct spawn {
	void (*fn)(void *arg);
	void *arg;
};

static void spawn_task(void *arg)
{
	struct spawn sp = *(struct spawn *)arg;

	free(arg);
	sp.fn(sp.arg);
	vTaskDelete(NULL);
}

int port_spawn(const char *name, void (*fn)(void *arg), void *arg, int stack)
{
	struct spawn *sp = malloc(sizeof(*sp));

	if (!sp)
		return -1;
	sp->fn = fn;
	sp->arg = arg;
	if (xTaskCreate(spawn_task, name, stack, sp, 4, NULL) != pdPASS) {
		free(sp);
		return -1;
	}
	return 0;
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

/* ---- file systems: the mounts given by the application ---- */

#define MOUNTS   4
#define NAME_MAX_ 16
#define MPATH_MAX 24

static struct mount {
	char name[NAME_MAX_];   /* "" for the root */
	char path[MPATH_MAX];   /* VFS mount point */
	int flags;
	int (*info)(const char *path, long *total_kb, long *used_kb);
	int (*check)(void);
	int ok;                 /* the last check succeeded, at ok_at */
	unsigned long ok_at;
} mounts[MOUNTS];
static int nmounts;
static SemaphoreHandle_t mlock;

void esh_fs_init(void)
{
	if (!mlock)
		mlock = xSemaphoreCreateMutex();
}

int esh_mount(const char *name, const char *path, int flags,
              int (*info)(const char *path, long *total_kb, long *used_kb),
              int (*check)(void))
{
	int i, r = -1;

	if (strchr(name, '/') || strlen(name) >= NAME_MAX_ || strlen(path) >= MPATH_MAX)
		return -1;
	esh_fs_init();
	xSemaphoreTake(mlock, portMAX_DELAY);
	for (i = 0; i < nmounts && strcmp(mounts[i].name, name); i++)
		;
	if (i < MOUNTS) {
		strcpy(mounts[i].name, name);
		strcpy(mounts[i].path, path);
		mounts[i].flags = flags;
		mounts[i].info = info;
		mounts[i].check = check;
		mounts[i].ok = 0;
		if (i == nmounts)
			nmounts++;
		r = 0;
	}
	xSemaphoreGive(mlock);
	return r;
}

int esh_unmount(const char *name)
{
	int i, r = -1;

	esh_fs_init();
	xSemaphoreTake(mlock, portMAX_DELAY);
	for (i = 0; i < nmounts; i++) {
		if (!strcmp(mounts[i].name, name)) {
			mounts[i] = mounts[--nmounts];
			r = 0;
			break;
		}
	}
	xSemaphoreGive(mlock);
	return r;
}

/* the mount holding name (with mlock held), -1 if none; *rest is what
 * follows the mount's name, "" at its root
 */
static int find_mount(const char *name, const char **rest)
{
	int i, l, root = -1;

	for (i = 0; i < nmounts; i++) {
		l = strlen(mounts[i].name);
		if (!l)
			root = i;
		else if (!strncmp(name, mounts[i].name, l) && (!name[l] || name[l] == '/')) {
			*rest = name[l] ? name + l + 1 : "";
			return i;
		}
	}
	*rest = name;
	return root;
}

/* runs the check of the mount holding name, without mlock which it may
 * need; force: even if it succeeded less than CHECK_MS ago. 0 if usable.
 */
#define CHECK_MS 250

static int check_mount(const char *name, int force)
{
	int (*check)(void) = NULL;
	unsigned long now = port_ms();
	const char *rest;
	int m, r;

	esh_fs_init();
	xSemaphoreTake(mlock, portMAX_DELAY);
	m = find_mount(name, &rest);
	if (m >= 0 && mounts[m].check &&
	    (force || !mounts[m].ok || now - mounts[m].ok_at >= CHECK_MS))
		check = mounts[m].check;
	xSemaphoreGive(mlock);
	if (!check)
		return 0;
	r = check();
	xSemaphoreTake(mlock, portMAX_DELAY);
	m = find_mount(name, &rest);
	if (m >= 0 && mounts[m].check == check) {
		mounts[m].ok = !r;
		mounts[m].ok_at = port_ms();
	}
	xSemaphoreGive(mlock);
	return r;
}

#define PATH_SZ (SH_PATH_MAX + MPATH_MAX + 1)

/* where the path from the core is in the VFS, into buf; a mount's root only
 * when root_ok. *flags: the mount's flags, *top: 1 at a mount's root.
 */
static const char *fs_path(const char *name, char *buf, int size, int root_ok, int *flags, int *top)
{
	const char *rest;
	int m, r = -1;

	if (name[0] == '/' || strstr(name, "//") || (*name && name[strlen(name) - 1] == '/'))
		return NULL;
	if (check_mount(name, 0))
		return NULL;
	xSemaphoreTake(mlock, portMAX_DELAY);
	m = find_mount(name, &rest);
	if (m >= 0 && (*rest || root_ok)) {
		r = sh_snprintf(buf, size, "%s%s%s", mounts[m].path, *rest ? "/" : "", rest);
		if (flags)
			*flags = mounts[m].flags;
		if (top)
			*top = !*rest;
	}
	xSemaphoreGive(mlock);
	return r < 0 || r >= size ? NULL : buf;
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

	if (!fs_path(name, path, sizeof(path), 0, NULL, NULL))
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

	return fs_path(name, path, sizeof(path), 0, NULL, NULL) ? unlink(path) : -1;
}

int port_fs_rename(const char *from, const char *to)
{
	char a[PATH_SZ], b[PATH_SZ];

	if (!fs_path(from, a, sizeof(a), 0, NULL, NULL) || !fs_path(to, b, sizeof(b), 0, NULL, NULL))
		return -1;
	return rename(a, b);
}

int port_fs_mkdir(const char *name)
{
	char path[PATH_SZ];
	int flags;

	if (!fs_path(name, path, sizeof(path), 0, &flags, NULL) || (flags & ESH_FLAT))
		return -1;
	return mkdir(path, 0777);
}

int port_fs_rmdir(const char *name)
{
	char path[PATH_SZ];
	int flags;

	if (!fs_path(name, path, sizeof(path), 0, &flags, NULL) || (flags & ESH_FLAT))
		return -1;
	return rmdir(path);
}

int port_fs_stat(const char *name, long *size)
{
	char path[PATH_SZ];
	struct stat st;
	int top;

	/* the root lists the mounts even without a root file system */
	if (!*name)
		return 1;
	if (!fs_path(name, path, sizeof(path), 1, NULL, &top))
		return -1;
	/* mount points cannot be stat()ed on SPIFFS nor FAT */
	if (top)
		return 1;
	if (stat(path, &st))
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

/* adds a copy of s to the list, 0 if OK */
static int add_name(char ***names, int *n, const char *s)
{
	char **nn = realloc(*names, (*n + 1) * sizeof(**names));

	if (!nn)
		return -1;
	*names = nn;
	nn[*n] = strdup(s);
	if (!nn[*n])
		return -1;
	(*n)++;
	return 0;
}

int port_fs_list(const char *dir, int (*cb)(void *arg, const char *name, long size), void *arg)
{
	char path[PATH_SZ], **names = NULL;
	struct dirent *de;
	long size;
	int n = 0, i, j, r, flags, top;
	DIR *d;

	if (port_fs_stat(dir, &size) != 1)
		return -1;
	if (fs_path(dir, path, sizeof(path), 1, &flags, &top)) {
		if ((flags & ESH_FLAT) && !top)
			return -1;
		d = opendir(path);
		if (!d && *dir)
			return -1;
		while (d && (de = readdir(d)))
			if (de->d_name[0] != '.' && add_name(&names, &n, de->d_name))
				break;
		if (d)
			closedir(d);
	} else if (*dir)
		return -1;
	/* the mounts appear as directories at the root, above directories of
	 * the root file system of the same name
	 */
	if (!*dir) {
		char mnames[MOUNTS][NAME_MAX_];
		int nm = 0;

		xSemaphoreTake(mlock, portMAX_DELAY);
		for (j = 0; j < nmounts; j++)
			if (mounts[j].name[0])
				strcpy(mnames[nm++], mounts[j].name);
		xSemaphoreGive(mlock);
		for (j = 0; j < nm; j++) {
			for (i = 0; i < n && strcmp(names[i], mnames[j]); i++)
				;
			if (i == n && !check_mount(mnames[j], 0) && add_name(&names, &n, mnames[j]))
				break;
		}
	}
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
	int (*info)(const char *path, long *total_kb, long *used_kb) = NULL;
	char path[MPATH_MAX];
	const char *rest;
	int m;

	if (check_mount(dir, 0))
		return -1;
	xSemaphoreTake(mlock, portMAX_DELAY);
	m = find_mount(dir, &rest);
	if (m >= 0) {
		info = mounts[m].info;
		strcpy(path, mounts[m].path);
	}
	xSemaphoreGive(mlock);
	return info ? info(path, total, used) : -1;
}

/* mount: checks every mount (a card inserted or swapped since is mounted
 * again) and lists them
 */
static int c_mount(struct sh_ctx *c, int argc, char **argv)
{
	char name[MOUNTS][NAME_MAX_], path[MOUNTS][MPATH_MAX];
	int (*info[MOUNTS])(const char *path, long *total_kb, long *used_kb);
	long total, used;
	int i, n;

	if (argc != 1)
		return sh_usage(c, argv[0]);
	esh_fs_init();
	xSemaphoreTake(mlock, portMAX_DELAY);
	for (n = 0; n < nmounts; n++) {
		strcpy(name[n], mounts[n].name);
		strcpy(path[n], mounts[n].path);
		info[n] = mounts[n].info;
	}
	xSemaphoreGive(mlock);
	for (i = 0; i < n; i++) {
		sh_printf(c, "/%-8s on %-10s ", name[i], path[i]);
		if (check_mount(name[i], 1))
			sh_puts(c, "not available\n");
		else if (info[i] && !info[i](path[i], &total, &used))
			sh_printf(c, "%ld kB, %ld kB used\n", total, used);
		else
			sh_puts(c, "ready\n");
	}
	return 0;
}

SH_CMD_TABLE(fs_cmds,
	{ "mount", c_mount, "mount - checks and lists the file systems (a card inserted is mounted)" },
);

void esh_fs_register(void)
{
	sh_register(&fs_cmds);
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

#if !CONFIG_IDF_TARGET_ESP8266
/* the buffer of file transfers (SH_XFER_MALLOC): DMA capable internal
 * memory, which the SD card drivers write without copying it
 */
void *esh_xfer_malloc(unsigned long size)
{
	return heap_caps_malloc(size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
}
#endif
