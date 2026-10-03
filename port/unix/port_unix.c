/*
 * esh - Unix/libc port: time, flat file system in the current directory,
 * BSD sockets, and console streams for stdio and telnet clients.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <poll.h>
#include <dirent.h>
#include <termios.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include "sh.h"
#include "port_unix.h"

/* ---- time ---- */

unsigned long port_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000UL + ts.tv_nsec / 1000000;
}

void port_sleep_ms(unsigned long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };

	while (nanosleep(&ts, &ts) && errno == EINTR)
		;
}

void port_yield(void)
{
}

/* ---- flat file system: plain files of the current directory ---- */

static int bad_name(const char *n)
{
	return !*n || strchr(n, '/') || !strcmp(n, ".") || !strcmp(n, "..");
}

void *port_fs_open(const char *name, const char *mode)
{
	struct stat st;
	FILE *f;

	if (bad_name(name))
		return NULL;
	f = fopen(name, mode);
	if (f && (fstat(fileno(f), &st) || !S_ISREG(st.st_mode))) {
		fclose(f);
		return NULL;
	}
	return f;
}

int port_fs_read(void *f, void *buf, int len)
{
	return fread(buf, 1, len, f);
}

int port_fs_write(void *f, const void *buf, int len)
{
	return fwrite(buf, 1, len, f);
}

long port_fs_seek(void *f, long off, int whence)
{
	if (fseek(f, off, whence == SH_SEEK_SET ? SEEK_SET : whence == SH_SEEK_CUR ? SEEK_CUR : SEEK_END))
		return -1;
	return ftell(f);
}

void port_fs_close(void *f)
{
	fclose(f);
}

int port_fs_remove(const char *name)
{
	return bad_name(name) ? -1 : unlink(name);
}

int port_fs_rename(const char *from, const char *to)
{
	return (bad_name(from) || bad_name(to)) ? -1 : rename(from, to);
}

static int cmp_names(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

int port_fs_list(int (*cb)(void *arg, const char *name, long size), void *arg)
{
	DIR *d = opendir(".");
	struct dirent *de;
	struct stat st;
	char **names = NULL;
	int n = 0, i;

	if (!d)
		return -1;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.' || stat(de->d_name, &st) || !S_ISREG(st.st_mode))
			continue;
		names = realloc(names, (n + 1) * sizeof(*names));
		names[n++] = strdup(de->d_name);
	}
	closedir(d);
	qsort(names, n, sizeof(*names), cmp_names);
	for (i = 0; i < n; i++) {
		if (!stat(names[i], &st) && cb(arg, names[i], st.st_size))
			break;
	}
	for (i = 0; i < n; i++)
		free(names[i]);
	free(names);
	return 0;
}

int port_fs_info(long *total, long *used)
{
	struct statvfs sv;

	if (statvfs(".", &sv))
		return -1;
	*total = (long)(sv.f_blocks * sv.f_frsize / 1024);
	*used = (long)((sv.f_blocks - sv.f_bfree) * sv.f_frsize / 1024);
	return 0;
}

/* ---- sockets ---- */

static int wait_fd(int fd, int timeout_ms)
{
	struct pollfd p = { fd, POLLIN, 0 };
	int r;

	do
		r = poll(&p, 1, timeout_ms);
	while (r < 0 && errno == EINTR);
	return r;
}

static int resolve(const char *host, int port, int type, struct addrinfo **res)
{
	struct addrinfo hints;
	char ps[8];

	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = type;
	snprintf(ps, sizeof(ps), "%d", port);
	return getaddrinfo(host, ps, &hints, res);
}

int port_tcp_connect(const char *host, int port)
{
	struct addrinfo *ai;
	int s;

	if (resolve(host, port, SOCK_STREAM, &ai))
		return -1;
	s = socket(ai->ai_family, SOCK_STREAM, 0);
	if (s >= 0 && connect(s, ai->ai_addr, ai->ai_addrlen)) {
		close(s);
		s = -1;
	}
	freeaddrinfo(ai);
	return s;
}

int port_tcp_listen(int port)
{
	struct sockaddr_in sa;
	int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;

	if (s < 0)
		return -1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) || listen(s, 4)) {
		close(s);
		return -1;
	}
	return s;
}

int port_tcp_accept(int lsock, int timeout_ms, char *peer, int peerlen)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	char ip[32];
	int s, r = wait_fd(lsock, timeout_ms);

	if (r == 0)
		return SH_TIMEOUT;
	if (r < 0)
		return -1;
	s = accept(lsock, (struct sockaddr *)&sa, &sl);
	if (s >= 0 && peer)
		snprintf(peer, peerlen, "%s:%d", inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof(ip)), ntohs(sa.sin_port));
	return s;
}

int port_udp_open(int port)
{
	struct sockaddr_in sa;
	int s = socket(AF_INET, SOCK_DGRAM, 0), one = 1;

	if (s < 0 || !port)
		return s;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(port);
	if (bind(s, (struct sockaddr *)&sa, sizeof(sa))) {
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
	do
		r = recv(s, buf, len, 0);
	while (r < 0 && errno == EINTR);
	return r;
}

int port_udp_sendto(int s, const char *host, int port, const void *buf, int len)
{
	struct addrinfo *ai;
	int r;

	if (resolve(host, port, SOCK_DGRAM, &ai))
		return -1;
	r = sendto(s, buf, len, 0, ai->ai_addr, ai->ai_addrlen);
	freeaddrinfo(ai);
	return r;
}

int port_udp_recvfrom(int s, void *buf, int len, int timeout_ms, char *from, int fromlen, int *fport)
{
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	int r = wait_fd(s, timeout_ms);

	if (r == 0)
		return SH_TIMEOUT;
	if (r < 0)
		return -1;
	r = recvfrom(s, buf, len, 0, (struct sockaddr *)&sa, &sl);
	if (r >= 0) {
		inet_ntop(AF_INET, &sa.sin_addr, from, fromlen);
		*fport = ntohs(sa.sin_port);
	}
	return r;
}

void port_sock_close(int s)
{
	close(s);
}

/* ---- console streams ---- */

static int us_getc(struct sh_stream *s, int timeout_ms)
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
			return SH_TIMEOUT;
		if (n < 0)
			return SH_EOF;
		n = read(u->in, u->buf, sizeof(u->buf));
		if (n <= 0)
			return SH_EOF;
		u->len = n;
		u->pos = 0;
	}
}

static int us_write(struct sh_stream *s, const void *buf, int len)
{
	struct ustream *u = s->priv;
	const char *p = buf;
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

static void us_mode(struct sh_stream *s, int raw)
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

void ustream_init_stdio(struct ustream *u, struct sh_stream *s)
{
	memset(u, 0, sizeof(*u));
	memset(s, 0, sizeof(*s));
	u->in = 0;
	u->out = 1;
	u->tty = isatty(0) && isatty(1) && !tcgetattr(0, &u->saved);
	s->getch = us_getc;
	s->write = us_write;
	s->mode = us_mode;
	s->flags = u->tty ? SH_STREAM_TTY : 0;
	s->priv = u;
}

void ustream_init_telnet(struct ustream *u, struct sh_stream *s, int sock)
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
	s->flags = SH_STREAM_TTY | SH_STREAM_CRLF;
	s->priv = u;
	us_write(s, nego, sizeof(nego));
}
