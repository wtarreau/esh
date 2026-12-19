/*
 * esh - the port over espux (ESP-IDF, ESP8266_RTOS_SDK, the Wio
 * Terminal): time, the file systems mounted by the application, seen as
 * one tree, and sockets. Nothing here depends on the platform: espux's
 * calls do (espux_sys.h, espux_fs.h, espux_sock.h, espux_rtos.h).
 */
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/time.h>
#include "espux_rtos.h"
#include "espux_sys.h"
#include "espux_fs.h"
#include "espux_net.h"           /* UX_HAVE_NET */
#include "espux_sock.h"
#if ESH_OTA
#include "espux_ota.h"
#endif
#if UX_ESP_IDF
#include "esp_heap_caps.h"
#endif
#include "esh.h"
#include "esh_priv.h"

/* ---- time ---- */

unsigned long esh_port_ms(void)
{
	return ux_ms();
}

void esh_port_sleep_ms(unsigned long ms)
{
	ux_sleep_ms(ms);
}

long long esh_port_time(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec;
}

int esh_port_settime(long long t)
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

int esh_port_spawn(const char *name, void (*fn)(void *arg), void *arg, int stack)
{
	struct spawn *sp = malloc(sizeof(*sp));

	if (!sp)
		return -1;
	sp->fn = fn;
	sp->arg = arg;
	/* a shell's task: its stack, and the priority of the others */
	if (xTaskCreate(spawn_task, name, UX_STACK(stack ? stack : esh_stack()), sp,
	                stack ? 4 : 1, NULL) != pdPASS) {
		free(sp);
		return -1;
	}
	return 0;
}

/* lets the idle task run now and then for the task watchdog */
void esh_port_yield(void)
{
	static unsigned long last;
	unsigned long now = esh_port_ms();

	if (now - last >= 500) {
		last = now;
		ux_sleep_ms(0);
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
#if ESH_NET
static SemaphoreHandle_t plock;
#endif

/* at start, before the shells: the locks */
void esh_fs_init(void)
{
	if (!mlock)
		mlock = xSemaphoreCreateMutex();
#if ESH_NET
	if (!plock)
		plock = xSemaphoreCreateRecursiveMutex();
#endif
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
	unsigned long now = esh_port_ms();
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
		mounts[m].ok_at = esh_port_ms();
	}
	xSemaphoreGive(mlock);
	return r;
}

#define PATH_SZ (ESH_PATH_MAX + MPATH_MAX + 1)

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
		r = esh_snprintf(buf, size, "%s%s%s", mounts[m].path, *rest ? "/" : "", rest);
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

void *esh_port_fs_open(const char *name, const char *mode)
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
	fd = ux_open(path, flags, 0666);
	if (fd < 0)
		return NULL;
	return (void *)((intptr_t)FD2H(fd) | (flags == O_RDONLY ? RO : 0));
}

int esh_port_fs_read(void *f, void *buf, int len)
{
	return ux_read(H2FD(f), buf, len);
}

int esh_port_fs_write(void *f, const void *buf, int len)
{
	if ((intptr_t)f & RO)
		return -1;
	return ux_write(H2FD(f), buf, len);
}

long esh_port_fs_seek(void *f, long off, int whence)
{
	return ux_lseek(H2FD(f), off, whence == ESH_SEEK_SET ? SEEK_SET : whence == ESH_SEEK_CUR ? SEEK_CUR : SEEK_END);
}

void esh_port_fs_close(void *f)
{
	ux_close(H2FD(f));
}

int esh_port_fs_remove(const char *name)
{
	char path[PATH_SZ];

	return fs_path(name, path, sizeof(path), 0, NULL, NULL) ? ux_unlink(path) : -1;
}

int esh_port_fs_rename(const char *from, const char *to)
{
	char a[PATH_SZ], b[PATH_SZ];

	if (!fs_path(from, a, sizeof(a), 0, NULL, NULL) || !fs_path(to, b, sizeof(b), 0, NULL, NULL))
		return -1;
	return ux_rename(a, b);
}

int esh_port_fs_mkdir(const char *name)
{
	char path[PATH_SZ];
	int flags;

	if (!fs_path(name, path, sizeof(path), 0, &flags, NULL) || (flags & ESH_FLAT))
		return -1;
	return ux_mkdir(path, 0777);
}

int esh_port_fs_rmdir(const char *name)
{
	char path[PATH_SZ];
	int flags;

	if (!fs_path(name, path, sizeof(path), 0, &flags, NULL) || (flags & ESH_FLAT))
		return -1;
	return ux_rmdir(path);
}

int esh_port_fs_stat(const char *name, long *size)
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
	if (ux_stat(path, &st))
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

int esh_port_fs_list(const char *dir, int (*cb)(void *arg, const char *name, long size), void *arg)
{
	char path[PATH_SZ], **names = NULL;
	const char *de;
	long size;
	int n = 0, i, j, r, flags, top;
	ux_dir_t *d;

	if (esh_port_fs_stat(dir, &size) != 1)
		return -1;
	if (fs_path(dir, path, sizeof(path), 1, &flags, &top)) {
		if ((flags & ESH_FLAT) && !top)
			return -1;
		d = ux_opendir(path);
		if (!d && *dir)
			return -1;
		while (d && (de = ux_readdir(d)))
			if (de[0] != '.' && add_name(&names, &n, de))
				break;
		if (d)
			ux_closedir(d);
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
		if (esh_snprintf(path, sizeof(path), "%s%s%s", dir, *dir ? "/" : "", names[i]) >= (int)sizeof(path))
			continue;
		r = esh_port_fs_stat(path, &size);
		if (r >= 0 && cb(arg, names[i], r ? -1 : size))
			break;
	}
	for (i = 0; i < n; i++)
		free(names[i]);
	free(names);
	return 0;
}

/* in kB, as SD cards are larger than a long */
int esh_port_fs_info(const char *dir, long *total, long *used)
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
static int c_mount(struct esh_ctx *c, int argc, char **argv)
{
	char name[MOUNTS][NAME_MAX_], path[MOUNTS][MPATH_MAX];
	int (*info[MOUNTS])(const char *path, long *total_kb, long *used_kb);
	long total, used;
	int i, n;

	if (argc != 1)
		return esh_usage(c, argv[0]);
	esh_fs_init();
	xSemaphoreTake(mlock, portMAX_DELAY);
	for (n = 0; n < nmounts; n++) {
		strcpy(name[n], mounts[n].name);
		strcpy(path[n], mounts[n].path);
		info[n] = mounts[n].info;
	}
	xSemaphoreGive(mlock);
	for (i = 0; i < n; i++) {
		esh_printf(c, "/%-8s on %-10s ", name[i], path[i]);
		if (check_mount(name[i], 1))
			esh_puts(c, "not available\n");
		else if (info[i] && !info[i](path[i], &total, &used))
			esh_printf(c, "%ld kB, %ld kB used\n", total, used);
		else
			esh_puts(c, "ready\n");
	}
	return 0;
}

ESH_CMD_TABLE(esh_fs_cmds,
	{ "mount", c_mount, "mount - checks and lists the file systems (a card inserted is mounted)" },
);

/* ---- sockets: espux's, ESH_TIMEOUT for its UX_ETIMEOUT (none without
 * a network: build with ESH_NET 0 then)
 */

#if UX_HAVE_NET

static int sock_ret(int r)
{
	return r == UX_ETIMEOUT ? ESH_TIMEOUT : r == UX_EINTR ? ESH_BREAK : r < 0 ? -1 : r;
}

int esh_port_tcp_connect(const char *host, int port, long ms, int (*brk)(void *), void *arg)
{
	return sock_ret(ux_tcp_connect_wait(host, port, ms, brk, arg));
}

int esh_port_tcp_listen(int port)
{
	return sock_ret(ux_tcp_listen(port));
}

int esh_port_tcp_accept(int lsock, int timeout_ms, char *peer, int peerlen)
{
	return sock_ret(ux_tcp_accept(lsock, timeout_ms, peer, peerlen));
}

int esh_port_udp_open(int port)
{
	return sock_ret(ux_udp_open(port));
}

int esh_port_sock_send(int s, const void *buf, int len, long ms, int (*brk)(void *), void *arg)
{
	return sock_ret(ux_sock_send_wait(s, buf, len, ms, brk, arg));
}

int esh_port_sock_recv(int s, void *buf, int len, int timeout_ms)
{
	return sock_ret(ux_sock_recv(s, buf, len, timeout_ms));
}

int esh_port_udp_sendto(int s, const char *host, int port, const void *buf, int len)
{
	return sock_ret(ux_udp_sendto(s, host, port, buf, len));
}

int esh_port_udp_recvfrom(int s, void *buf, int len, int timeout_ms, char *from, int fromlen, int *fport)
{
	return sock_ret(ux_udp_recvfrom(s, buf, len, timeout_ms, from, fromlen, fport));
}

void esh_port_sock_close(int s)
{
	ux_sock_close(s);
}

void esh_port_lock(int take)
{
	if (take)
		xSemaphoreTakeRecursive(plock, portMAX_DELAY);
	else
		xSemaphoreGiveRecursive(plock);
}

int esh_port_ping(const char *host, int timeout_ms, long *us)
{
	ux_err_t e = ux_ping(host, timeout_ms, us);

	return e == UX_OK ? 0 : e == UX_ETIMEOUT ? ESH_TIMEOUT : e == UX_ENOENT ? -3 : -4;
}
#endif

#if ESH_OTA
/* ---- firmware updates: espux's, into the other application slot ---- */

void *esh_port_ota_begin(long size, const char **why)
{
	return ux_ota_begin(size, why);
}

int esh_port_ota_write(void *ota, const void *buf, int len, const char **why)
{
	return ux_ota_write(ota, buf, len, why) ? -1 : 0;
}

int esh_port_ota_end(void *ota, int ok, const char **why)
{
	return ux_ota_end(ota, ok, why) ? -1 : 0;
}

int esh_port_ota_info(char *buf, int size)
{
	return ux_ota_info(buf, size) ? -1 : 0;
}
#endif

#if UX_ESP_IDF
/* the buffer of file transfers (ESH_XFER_MALLOC): DMA capable internal
 * memory, which the SD card drivers write without copying it
 */
void *esh_xfer_malloc(unsigned long size)
{
	return heap_caps_malloc(size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
}
#endif
