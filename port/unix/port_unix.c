/*
 * esh - Unix port: time, file system below the current directory,
 * BSD sockets, and console streams for stdio and telnet clients. It
 * builds with a regular libc or with nolibc (see compat.h).
 */
#include "compat.h"
#include "sh.h"
#include "port_unix.h"
#include "espux_icmp.h"

/* ---- time ---- */

unsigned long esh_port_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000UL + ts.tv_nsec / 1000000;
}

void esh_port_sleep_ms(unsigned long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000;
	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

void esh_port_yield(void)
{
}

#ifndef NOLIBC
/* threads, for the commands in the background ("&") and "httpd -b" */
#include <pthread.h>

static pthread_mutex_t lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;

struct spawn {
	void (*fn)(void *arg);
	void *arg;
};

static void *spawn_thread(void *arg)
{
	struct spawn sp = *(struct spawn *)arg;

	free(arg);
	sp.fn(sp.arg);
	return NULL;
}

int esh_port_spawn(const char *name, void (*fn)(void *arg), void *arg, int stack)
{
	struct spawn *sp = malloc(sizeof(*sp));
	pthread_t t;

	(void)name, (void)stack;
	if (!sp)
		return -1;
	sp->fn = fn;
	sp->arg = arg;
	if (pthread_create(&t, NULL, spawn_thread, sp)) {
		free(sp);
		return -1;
	}
	pthread_detach(t);
	return 0;
}

/* only for "&": "httpd -b -e" has no console output to give its shell */
struct esh_ctx *esh_port_bg_shell(struct esh_stream *s)
{
	return s ? esh_new(s) : NULL;
}

void esh_port_lock(int take)
{
	if (take)
		pthread_mutex_lock(&lock);
	else
		pthread_mutex_unlock(&lock);
}
#else
/* no threads with nolibc */
int esh_port_spawn(const char *name, void (*fn)(void *arg), void *arg, int stack)
{
	(void)name, (void)fn, (void)arg, (void)stack;
	return -1;
}

struct esh_ctx *esh_port_bg_shell(struct esh_stream *s)
{
	(void)s;
	return NULL;
}
#endif

long long esh_port_time(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return ts.tv_sec;
}

int esh_port_settime(long long t)
{
	struct timespec ts = { .tv_sec = t };

	return clock_settime(CLOCK_REALTIME, &ts);
}

/* ---- file system: below the current directory (esh -d dir) ---- */

/* files are file descriptors stored as fd+1 so that 0 is never valid */
#define FD2H(fd) ((void *)(intptr_t)((fd) + 1))
#define H2FD(h)  ((int)(intptr_t)(h) - 1)

/* the core never passes "." nor "..", which would leave the directory;
 * the root "" is "." for the system
 */
static const char *sys_path(const char *n, int root_ok)
{
	const char *p;

	if (!*n)
		return root_ok ? "." : NULL;
	for (p = n; *p; p++) {
		if ((p == n || p[-1] == '/') &&
		    (*p == '/' || (p[0] == '.' && (!p[1] || p[1] == '/' || (p[1] == '.' && (!p[2] || p[2] == '/'))))))
			return NULL;
	}
	return p[-1] == '/' ? NULL : n;
}

void *esh_port_fs_open(const char *name, const char *mode)
{
	struct stat st;
	int flags, fd;

	if (!sys_path(name, 0))
		return NULL;
	switch (mode[0]) {
	case 'r': flags = O_RDONLY; break;
	case 'w': flags = O_WRONLY | O_CREAT | O_TRUNC; break;
	case 'a': flags = O_WRONLY | O_CREAT | O_APPEND; break;
	default: return NULL;
	}
	if (mode[1] == '+')
		flags = (flags & ~O_ACCMODE) | O_RDWR;
	fd = open(name, flags, 0666);
	if (fd < 0)
		return NULL;
	/* named pipes too, which cannot seek ("tail" then keeps lines) */
	if (fstat(fd, &st) || (!S_ISREG(st.st_mode) && !S_ISFIFO(st.st_mode))) {
		close(fd);
		return NULL;
	}
	return FD2H(fd);
}

int esh_port_fs_read(void *f, void *buf, int len)
{
	int n;

	do
		n = read(H2FD(f), buf, len);
	while (n < 0 && errno == EINTR);
	return n;
}

int esh_port_fs_write(void *f, const void *buf, int len)
{
	const char *p = buf;
	int done = 0, n;

	while (done < len) {
		n = write(H2FD(f), p + done, len - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return done ? done : -1;
		done += n;
	}
	return done;
}

long esh_port_fs_seek(void *f, long off, int whence)
{
	return lseek(H2FD(f), off, whence == ESH_SEEK_SET ? SEEK_SET : whence == ESH_SEEK_CUR ? SEEK_CUR : SEEK_END);
}

void esh_port_fs_close(void *f)
{
	close(H2FD(f));
}

int esh_port_fs_remove(const char *name)
{
	return sys_path(name, 0) ? unlink(name) : -1;
}

int esh_port_fs_rename(const char *from, const char *to)
{
	return (sys_path(from, 0) && sys_path(to, 0)) ? rename(from, to) : -1;
}

int esh_port_fs_mkdir(const char *name)
{
	return sys_path(name, 0) ? mkdir(name, 0777) : -1;
}

int esh_port_fs_rmdir(const char *name)
{
	return sys_path(name, 0) ? rmdir(name) : -1;
}

/* plain files and directories only */
int esh_port_fs_stat(const char *name, long *size)
{
	const char *p = sys_path(name, 1);
	struct stat st;

	if (!p || stat(p, &st))
		return -1;
	if (S_ISDIR(st.st_mode))
		return 1;
	if (!S_ISREG(st.st_mode))
		return -1;
	*size = st.st_size;
	return 0;
}

int esh_port_fs_list(const char *dir, int (*cb)(void *arg, const char *name, long size), void *arg)
{
	const char *dp = sys_path(dir, 1), *name;
	struct dir_it *d;
	char **names = NULL, **nn, *t, path[512];
	long size;
	int n = 0, i, j, r;

	if (!dp || esh_port_fs_stat(dir, &size) != 1 || !(d = dir_open(dp)))
		return -1;
	while ((name = dir_next(d))) {
		if (name[0] == '.')
			continue;
		nn = realloc(names, (n + 1) * sizeof(*names));
		if (!nn)
			break;
		names = nn;
		names[n] = malloc(strlen(name) + 1);
		if (!names[n])
			break;
		strcpy(names[n++], name);
	}
	dir_close(d);
	/* insertion sort: directories are small */
	for (i = 1; i < n; i++) {
		t = names[i];
		for (j = i; j > 0 && strcmp(names[j - 1], t) > 0; j--)
			names[j] = names[j - 1];
		names[j] = t;
	}
	for (i = 0; i < n; i++) {
		if (strlen(dir) + strlen(names[i]) + 2 > sizeof(path))
			continue;
		esh_snprintf(path, sizeof(path), "%s%s%s", dir, *dir ? "/" : "", names[i]);
		r = esh_port_fs_stat(path, &size);
		if (r >= 0 && cb(arg, names[i], r ? -1 : size))
			break;
	}
	for (i = 0; i < n; i++)
		free(names[i]);
	free(names);
	return 0;
}

int esh_port_fs_info(const char *dir, long *total, long *used)
{
	const char *p = sys_path(dir, 1);

	return p ? fs_usage(p, total, used) : -1;
}

/* ---- sockets (IPv4) ---- */

static int wait_fd(int fd, int timeout_ms)
{
	struct pollfd p;
	int r;

	p.fd = fd;
	p.events = POLLIN;
	p.revents = 0;
	do
		r = poll(&p, 1, timeout_ms);
	while (r < 0 && errno == EINTR);
	return r;
}

/* parses a dotted quad, also accepting "localhost" */
static int parse_ip4(const char *s, uint32_t *addr)
{
	unsigned long v = 0, b;
	int i;

	if (!strcmp(s, "localhost"))
		s = "127.0.0.1";
	for (i = 0; i < 4; i++) {
		if (*s < '0' || *s > '9')
			return -1;
		for (b = 0; *s >= '0' && *s <= '9'; s++)
			b = b * 10 + *s - '0';
		if (b > 255 || *s != (i < 3 ? '.' : 0))
			return -1;
		s++;
		v = (v << 8) | b;
	}
	*addr = htonl(v);
	return 0;
}

static int resolve(const char *host, int port, int type, struct sockaddr_in *sa)
{
	memset(sa, 0, sizeof(*sa));
	sa->sin_family = AF_INET;
	sa->sin_port = htons(port);
	if (!parse_ip4(host, &sa->sin_addr.s_addr))
		return 0;
#ifdef HAVE_DNS
	{
		struct addrinfo hints, *ai;

		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_INET;
		hints.ai_socktype = type;
		if (getaddrinfo(host, NULL, &hints, &ai))
			return -1;
		sa->sin_addr = ((struct sockaddr_in *)ai->ai_addr)->sin_addr;
		freeaddrinfo(ai);
		return 0;
	}
#else
	(void)type;
	return -1;
#endif
}

static void fmt_peer(const struct sockaddr_in *sa, char *buf, int len)
{
	uint32_t a = ntohl(sa->sin_addr.s_addr);

	esh_snprintf(buf, len, "%u.%u.%u.%u:%u", (unsigned)(a >> 24), (unsigned)(a >> 16) & 255,
	            (unsigned)(a >> 8) & 255, (unsigned)a & 255, (unsigned)ntohs(sa->sin_port));
}

/* until s can be written (connected, or room to send) or failed: 1,
 * else ESH_TIMEOUT after ms (< 0: never), ESH_BREAK as soon as brk(arg),
 * asked every 100 ms, says so, -1
 */
static int wait_wr(int s, long ms, int (*brk)(void *), void *arg)
{
	struct pollfd p;
	long t, sl;
	int r;

	for (t = 0;; t += sl) {
		sl = ms >= 0 && ms - t < 100 ? ms - t : 100;
		p.fd = s;
		p.events = POLLOUT;
		p.revents = 0;
		r = poll(&p, 1, brk || ms >= 0 ? (int)sl : -1);
		if (r > 0)
			return 1;
		if (r < 0 && errno != EINTR)
			return -1;
		if (brk && brk(arg))
			return ESH_BREAK;
		if (ms >= 0 && t + sl >= ms)
			return ESH_TIMEOUT;
	}
}

int esh_port_tcp_connect(const char *host, int port, long ms, int (*brk)(void *), void *arg)
{
	struct sockaddr_in sa;
	socklen_t el = sizeof(int);
	int s, fl, err = 0, r;

	if (resolve(host, port, SOCK_STREAM, &sa))
		return -1;
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		return -1;
	/* without blocking, so that it can be given up */
	fl = fcntl(s, F_GETFL, 0);
	fcntl(s, F_SETFL, fl | O_NONBLOCK);
	if (connect(s, (void *)&sa, sizeof(sa))) {
		r = errno == EINPROGRESS ? wait_wr(s, ms, brk, arg) : -1;
		if (r == 1 && (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) || err))
			r = -1;
		if (r != 1) {
			close(s);
			return r;
		}
	}
	fcntl(s, F_SETFL, fl);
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

int esh_port_tcp_listen(int port)
{
	int s = socket(AF_INET, SOCK_STREAM, 0);

	if (s < 0)
		return -1;
	if (bind_any(s, port) || listen(s, 4)) {
		close(s);
		return -1;
	}
	return s;
}

int esh_port_tcp_accept(int lsock, int timeout_ms, char *peer, int peerlen)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	int s, r = wait_fd(lsock, timeout_ms);

	if (r == 0)
		return ESH_TIMEOUT;
	if (r < 0)
		return -1;
	s = accept(lsock, (void *)&sa, &sl);
	if (s >= 0 && peer)
		fmt_peer(&sa, peer, peerlen);
	return s;
}

int esh_port_udp_open(int port)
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

int esh_port_sock_send(int s, const void *buf, int len, long ms, int (*brk)(void *), void *arg)
{
	const char *p = buf;
	int done = 0, n, fl = MSG_NOSIGNAL;

	/* what fits, waiting for room in between */
	if (brk || ms >= 0)
		fl |= MSG_DONTWAIT;
	while (done < len) {
		n = send(s, p + done, len - done, fl);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (fl & MSG_DONTWAIT) && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			n = wait_wr(s, ms, brk, arg);
			if (n == 1)
				continue;
			return done ? done : n;
		}
		if (n <= 0)
			return done ? done : -1;
		done += n;
	}
	return done;
}

int esh_port_sock_recv(int s, void *buf, int len, int timeout_ms)
{
	int r = wait_fd(s, timeout_ms);

	if (r == 0)
		return ESH_TIMEOUT;
	if (r < 0)
		return -1;
	do
		r = recv(s, buf, len, 0);
	while (r < 0 && errno == EINTR);
	return r;
}

int esh_port_udp_sendto(int s, const char *host, int port, const void *buf, int len)
{
	struct sockaddr_in sa;

	if (resolve(host, port, SOCK_DGRAM, &sa))
		return -1;
	return sendto(s, buf, len, 0, (void *)&sa, sizeof(sa));
}

int esh_port_udp_recvfrom(int s, void *buf, int len, int timeout_ms, char *from, int fromlen, int *fport)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	char *colon;
	int r = wait_fd(s, timeout_ms);

	if (r == 0)
		return ESH_TIMEOUT;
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

void esh_port_sock_close(int s)
{
	close(s);
}

#ifndef SOCK_RAW
#define SOCK_RAW 3      /* Linux's, which nolibc lacks */
#endif

/* one task: telnet sessions are served one after the other */
#ifdef NOLIBC
void esh_port_lock(int take)
{
	(void)take;
}
#endif

#if ESH_OTA
/* ---- firmware updates ---- */

/* the slot is the file named by $ESH_OTA_SLOT, 1 MB at most, written as
 * NAME.part and renamed when complete: no firmware, but the command's
 * course can be tested
 */
#define OTA_SLOT (1024L * 1024)

struct uota {
	int fd;
	long off;
	char part[ESH_PATH_MAX + 8];
};

void *esh_port_ota_begin(long size, const char **why)
{
	const char *slot = getenv("ESH_OTA_SLOT");
	struct uota *o;

	if (!slot || !*slot) {
		*why = "no second slot for the firmware ($ESH_OTA_SLOT may name a file)";
		return NULL;
	}
	if (size > OTA_SLOT) {
		*why = "the image is larger than the slot";
		return NULL;
	}
	o = malloc(sizeof(*o));
	if (!o || esh_snprintf(o->part, sizeof(o->part), "%s.part", slot) >= (int)sizeof(o->part) ||
	    (o->fd = open(o->part, O_WRONLY | O_CREAT | O_TRUNC, 0666)) < 0) {
		free(o);
		*why = "cannot write the slot";
		return NULL;
	}
	o->off = 0;
	return o;
}

int esh_port_ota_write(void *ota, const void *buf, int len, const char **why)
{
	struct uota *o = ota;
	const unsigned char *b = buf;

	if (!o->off && len < 64) {
		*why = "too short for a firmware image";
		return -1;
	}
	if (!o->off && b[0] != 0xe9) {
		*why = "not a firmware image";
		return -1;
	}
	if (len > OTA_SLOT - o->off) {
		*why = "the image is larger than the slot";
		return -1;
	}
	if (esh_port_fs_write(FD2H(o->fd), buf, len) != len) {
		*why = "cannot write the slot";
		return -1;
	}
	o->off += len;
	return 0;
}

int esh_port_ota_end(void *ota, int ok, const char **why)
{
	struct uota *o = ota;
	int r = 0;

	close(o->fd);
	if (ok && !o->off) {
		*why = "the image is empty";
		r = -1;
	} else if (ok && rename(o->part, getenv("ESH_OTA_SLOT"))) {
		*why = "cannot write the slot";
		r = -1;
	}
	if (!ok || r)
		unlink(o->part);
	free(o);
	return r;
}

int esh_port_ota_info(char *buf, int size)
{
	const char *slot = getenv("ESH_OTA_SLOT");

	if (!slot || !*slot) {
		esh_snprintf(buf, size, "no second slot for the firmware ($ESH_OTA_SLOT may name a file)");
		return -1;
	}
	esh_snprintf(buf, size, "updates go to %s (%ld kB)", slot, OTA_SLOT / 1024);
	return 0;
}
#endif

static long now_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000L + ts.tv_nsec / 1000;
}

/* Linux's ICMP sockets need no privilege when net.ipv4.ping_group_range
 * holds the user's group, and put their own id; else a raw socket, for
 * root
 */
int esh_port_ping(const char *host, int timeout_ms, long *us)
{
	static uint16_t seq;
	struct sockaddr_in sa;
	uint8_t pkt[UX_ICMP_LEN], buf[128];
	long t0, left;
	int s, n, raw = 0, r = ESH_TIMEOUT;

	*us = 0;
	if (resolve(host, 0, SOCK_DGRAM, &sa))
		return -3;
	s = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
	if (s < 0) {
		s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
		raw = 1;
	}
	if (s < 0)
		return -4;
	ux_icmp_echo(pkt, 0x5578, ++seq);
	t0 = now_us();
	/* a send refused (no route...): no reply either */
	if (sendto(s, pkt, sizeof(pkt), 0, (void *)&sa, sizeof(sa)) != sizeof(pkt)) {
		close(s);
		return ESH_TIMEOUT;
	}
	/* other ICMP packets may come first: until ours or the time is out */
	while ((left = timeout_ms - (now_us() - t0) / 1000) > 0 && wait_fd(s, left) > 0) {
		n = recv(s, buf, sizeof(buf), 0);
		if (n > 0 && ux_icmp_reply(buf, n, raw ? 0x5578 : -1, seq)) {
			*us = now_us() - t0;
			r = 0;
			break;
		}
	}
	close(s);
	return r;
}

/* ---- console streams ---- */

static int us_getc(struct esh_stream *s, int timeout_ms)
{
	struct ustream *u = s->priv;
	unsigned char ch;
	int n;

	for (;;) {
		while (u->pos < u->len) {
			ch = u->buf[u->pos++];
			if (!u->telnet)
				return ch;
			/* strip telnet commands */
			switch (u->tstate) {
			case 0:
				if (ch != 255)
					return ch;
				u->tstate = 1;
				break;
			case 1:
				if (ch == 255) {
					u->tstate = 0;
					return ch;
				}
				u->tstate = ch == 250 ? 3 : (ch >= 251 ? 2 : 0);
				break;
			case 2:
				u->tstate = 0;
				break;
			case 3:
				if (ch == 255)
					u->tstate = 4;
				break;
			case 4:
				u->tstate = ch == 240 ? 0 : 3;
				break;
			}
		}
		n = wait_fd(u->in, timeout_ms);
		if (n == 0)
			return ESH_TIMEOUT;
		if (n < 0)
			return ESH_EOF;
		n = read(u->in, u->buf, sizeof(u->buf));
		if (n <= 0)
			return ESH_EOF;
		u->len = n;
		u->pos = 0;
	}
}

static int us_write_raw(struct ustream *u, const char *p, int len);

static int us_write(struct esh_stream *s, const void *buf, int len)
{
	struct ustream *u = s->priv;
	const char *p = buf;
	int n;

	if (u->telnet && u->binary) {
		/* 255 is telnet's IAC: sent twice */
		const char *e = memchr(p, 255, len);

		if (e) {
			n = e - p + 1;
			if (us_write_raw(u, p, n) < 0 || us_write_raw(u, e, 1) < 0)
				return -1;
			return us_write(s, e + 1, len - n) < 0 ? -1 : len;
		}
	}
	return us_write_raw(u, p, len);
}

static int us_write_raw(struct ustream *u, const char *p, int len)
{
	int done = 0, n;

	while (done < len) {
		n = u->telnet ? send(u->out, p + done, len - done, MSG_NOSIGNAL) : write(u->out, p + done, len - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return -1;
		done += n;
	}
	return done;
}

static void us_mode(struct esh_stream *s, int raw)
{
	struct ustream *u = s->priv;
	struct termios t;

	if (!u->tty)
		return;
	if (!raw) {
		tcsetattr(u->in, TCSAFLUSH, &u->saved);
		return;
	}
	t = u->saved;
	/* keep OPOST so that "\n" is output as "\r\n" */
	t.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
	t.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
	t.c_cflag |= CS8;
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	tcsetattr(u->in, TCSAFLUSH, &t);
}

static const struct { long baud; speed_t code; } speeds[] = {
	{ 50, B50 }, { 75, B75 }, { 110, B110 }, { 134, B134 }, { 150, B150 },
	{ 200, B200 }, { 300, B300 }, { 600, B600 }, { 1200, B1200 },
	{ 1800, B1800 }, { 2400, B2400 }, { 4800, B4800 }, { 9600, B9600 },
	{ 19200, B19200 }, { 38400, B38400 }, { 57600, B57600 },
	{ 115200, B115200 }, { 230400, B230400 },
#ifdef B460800
	{ 460800, B460800 }, { 500000, B500000 }, { 576000, B576000 },
	{ 921600, B921600 }, { 1000000, B1000000 }, { 1152000, B1152000 },
	{ 1500000, B1500000 }, { 2000000, B2000000 },
#endif
};

/* every byte as is: OPOST off on a terminal, TRANSMIT-BINARY asked to a
 * telnet client
 */
static int us_binary(struct ustream *u, int on)
{
	unsigned char nego[6] = { 255, 251, 0, 255, 253, 0 };
	struct termios t;

	if (u->telnet) {
		if (!on) {
			nego[1] = 252;
			nego[4] = 254;
		}
		u->binary = 0;
		us_write_raw(u, (char *)nego, sizeof(nego));
		u->binary = on;
		return 0;
	}
	if (!u->tty)
		return 0;
	if (tcgetattr(u->in, &t))
		return -1;
	if (on)
		t.c_oflag &= ~OPOST;
	else
		t.c_oflag |= OPOST;
	return tcsetattr(u->in, TCSADRAIN, &t);
}

/* "stty" on a terminal: get or set the line speed; binary mode */
static int us_ctl(struct esh_stream *s, int op, long *val)
{
	struct ustream *u = s->priv;
	struct termios t;
	unsigned int i;

	if (op == ESH_CTL_BINARY)
		return us_binary(u, *val != 0);
	if (!u->tty || tcgetattr(u->in, &t))
		return -1;
#ifdef TIOCGWINSZ
	if (op == ESH_CTL_GET_COLS) {
		struct winsize ws;

		if (ioctl(u->out, TIOCGWINSZ, &ws) || !ws.ws_col)
			return -1;
		*val = ws.ws_col;
		return 0;
	}
#endif
	if (op == ESH_CTL_GET_SPEED) {
		for (i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
			if (speeds[i].code == cfgetospeed(&t)) {
				*val = speeds[i].baud;
				return 0;
			}
		}
		return -1;
	}
	if (op != ESH_CTL_SET_SPEED)
		return -1;
	for (i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++)
		if (speeds[i].baud == *val)
			break;
	if (i == sizeof(speeds) / sizeof(speeds[0]))
		return -1;
	cfsetispeed(&t, speeds[i].code);
	cfsetospeed(&t, speeds[i].code);
	if (tcsetattr(u->in, TCSADRAIN, &t))
		return -1;
	/* keep it when the terminal settings are restored */
	cfsetispeed(&u->saved, speeds[i].code);
	cfsetospeed(&u->saved, speeds[i].code);
	return 0;
}

void ustream_init_stdio(struct ustream *u, struct esh_stream *s)
{
	memset(u, 0, sizeof(*u));
	memset(s, 0, sizeof(*s));
	u->in = 0;
	u->out = 1;
	u->tty = isatty(0) && isatty(1) && !tcgetattr(0, &u->saved);
	s->getch = us_getc;
	s->write = us_write;
	s->mode = us_mode;
	s->ctl = us_ctl;
	s->flags = u->tty ? ESH_STREAM_TTY : 0;
	s->priv = u;
}

void ustream_init_telnet(struct ustream *u, struct esh_stream *s, int sock)
{
	/* IAC WILL ECHO, IAC WILL SUPPRESS-GO-AHEAD: character mode */
	static const unsigned char nego[] = { 255, 251, 1, 255, 251, 3 };

	memset(u, 0, sizeof(*u));
	memset(s, 0, sizeof(*s));
	u->in = u->out = sock;
	u->telnet = 1;
	s->getch = us_getc;
	s->write = us_write;
	s->mode = NULL;
	s->ctl = us_ctl;
	s->flags = ESH_STREAM_TTY | ESH_STREAM_CRLF;
	s->priv = u;
	us_write(s, nego, sizeof(nego));
}
