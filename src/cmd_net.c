/*
 * esh - tcp and udp commands. TCP connections are file descriptors used
 * through redirections like files:
 *
 *   exec 3<>/dev/tcp/192.168.1.1/80   (or: tcp connect 3 192.168.1.1 80)
 *   echo "GET / HTTP/1.0" >&3 ; echo >&3 ; cat <&3 ; exec 3<&-
 */
#include "sh_priv.h"

#if SH_NET

struct sockio {
	struct sh_io io;
	int s, rlen, rpos;
	unsigned char rb[128];
};

static int so_getc(struct sh_io *io, int timeout_ms)
{
	struct sockio *so = (struct sockio *)io;
	int n;

	if (so->rpos < so->rlen)
		return so->rb[so->rpos++];
	n = port_sock_recv(so->s, so->rb, sizeof(so->rb), timeout_ms);
	if (n == SH_TIMEOUT)
		return SH_TIMEOUT;
	if (n <= 0)
		return SH_EOF;
	so->rlen = n;
	so->rpos = 1;
	return so->rb[0];
}

static int so_write(struct sh_io *io, const char *buf, int len)
{
	return port_sock_send(((struct sockio *)io)->s, buf, len);
}

static void so_close(struct sh_io *io)
{
	port_sock_close(((struct sockio *)io)->s);
	sh_free(io);
}

static const struct sh_io_ops so_ops = { so_getc, so_write, NULL, so_close };

static struct sh_io *sock_io(int s)
{
	struct sockio *so = sh_malloc(sizeof(*so));

	if (!so) {
		port_sock_close(s);
		return NULL;
	}
	memset(so, 0, sizeof(*so));
	sh_io_init(&so->io, &so_ops);
	so->s = s;
	return &so->io;
}

static int port_arg(struct sh_ctx *c, const char *s, int *port)
{
	sh_int v;

	if (sh_arg_int(c, s, &v) || v < 0 || v > 65535) {
		sh_eprintf(c, "%s: bad port\n", s);
		return -1;
	}
	*port = v;
	return 0;
}

static struct sh_io *tcp_connect(struct sh_ctx *c, const char *host, const char *ps)
{
	int port, s;

	if (port_arg(c, ps, &port))
		return NULL;
	s = port_tcp_connect(host, port);
	if (s < 0) {
		sh_eprintf(c, "tcp: cannot connect to %s:%d\n", host, port);
		return NULL;
	}
	return sock_io(s);
}

/* target of a "/dev/tcp/host/port" redirection, spec is "host/port" */
struct sh_io *sh_tcp_open(struct sh_ctx *c, const char *spec)
{
	const char *slash = strrchr(spec, '/');
	struct sh_io *io;
	char *host;

	if (!slash || slash == spec) {
		sh_eprintf(c, "/dev/tcp/%s: expected /dev/tcp/host/port\n", spec);
		return NULL;
	}
	host = sh_strndup(spec, slash - spec);
	if (!host)
		return NULL;
	io = tcp_connect(c, host, slash + 1);
	sh_free(host);
	return io;
}

static int t_connect(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io;

	if (argc != 4)
		return sh_usage(c, "tcp");
	io = tcp_connect(c, argv[2], argv[3]);
	return !io || sh_fd_new(c, argv[1], io) < 0;
}

static int t_listen(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io;
	int port, s;

	if (argc != 3)
		return sh_usage(c, "tcp");
	if (port_arg(c, argv[2], &port))
		return 2;
	s = port_tcp_listen(port);
	if (s < 0) {
		sh_eprintf(c, "tcp: cannot listen on port %d\n", port);
		return 1;
	}
	io = sock_io(s);
	return !io || sh_fd_new(c, argv[1], io) < 0;
}

static int t_accept(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io;
	char peer[64];
	sh_int to = -1;
	int fd, s;

	if (argc < 3 || argc > 4)
		return sh_usage(c, "tcp");
	if ((fd = sh_fd_arg(c, argv[2])) < 0)
		return 2;
	if (c->fd[fd]->ops != &so_ops) {
		sh_eprintf(c, "%s: not a socket\n", argv[2]);
		return 2;
	}
	if (argc > 3 && sh_arg_int(c, argv[3], &to))
		return 2;
	for (;;) {
		/* wait in small steps to remain interruptible */
		s = port_tcp_accept(((struct sockio *)c->fd[fd])->s,
		                    (to < 0 || to > 100) ? 100 : (int)to, peer, sizeof(peer));
		if (s != SH_TIMEOUT)
			break;
		if (sh_break(c))
			return 130;
		if (to >= 0 && (to -= 100) <= 0)
			return 1;
	}
	if (s < 0) {
		sh_eprintf(c, "tcp: accept failed\n");
		return 1;
	}
	sh_setvar(c, "TCP_PEER", peer);
	io = sock_io(s);
	return !io || sh_fd_new(c, argv[1], io) < 0;
}

/* <fd> is a descriptor number, or a variable receiving a free one */
static const struct sh_subcmd tcp_sub[] = {
	{ "connect", t_connect, "connect fd|var host port" },
	{ "listen",  t_listen,  "listen fd|var port" },
	{ "accept",  t_accept,  "accept fd|var listen_fd [timeout_ms]  (sets TCP_PEER)" },
};

static int c_tcp(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv);
}

static int u_send(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_strbuf b = { NULL, 0, 0 };
	int port, s, i, r;

	if (argc < 4)
		return sh_usage(c, "udp");
	if (port_arg(c, argv[2], &port))
		return 2;
	for (i = 3; i < argc; i++) {
		if (i > 3)
			sb_addc(&b, ' ');
		sb_adds(&b, argv[i]);
	}
	s = port_udp_open(0);
	r = s < 0 || port_udp_sendto(s, argv[1], port, sb_str(&b), b.len) != b.len;
	if (s >= 0)
		port_sock_close(s);
	if (r)
		sh_eprintf(c, "udp: cannot send to %s:%d\n", argv[1], port);
	sb_free(&b);
	return r;
}

#define UDP_MAX 1500

static int u_recv(struct sh_ctx *c, int argc, char **argv)
{
	char *buf, from[64];
	sh_int to = -1;
	int port, fport = 0, s, n;

	if (argc < 3 || argc > 4)
		return sh_usage(c, "udp");
	if (port_arg(c, argv[1], &port) || (argc > 3 && sh_arg_int(c, argv[3], &to)))
		return 2;
	s = port_udp_open(port);
	if (s < 0) {
		sh_eprintf(c, "udp: cannot bind port %d\n", port);
		return 1;
	}
	buf = sh_malloc(UDP_MAX);
	if (!buf) {
		port_sock_close(s);
		return 1;
	}
	for (;;) {
		n = port_udp_recvfrom(s, buf, UDP_MAX, (to < 0 || to > 100) ? 100 : (int)to,
		                      from, sizeof(from), &fport);
		if (n != SH_TIMEOUT)
			break;
		if (sh_break(c) || (to >= 0 && (to -= 100) <= 0))
			break;
	}
	port_sock_close(s);
	if (n >= 0)
		sh_setvarn(c, argv[2], strlen(argv[2]), buf, n);
	sh_free(buf);
	if (n < 0) {
		sh_setvar(c, argv[2], "");
		return c->brk ? 130 : 1;
	}
	sh_setvar(c, "UDP_FROM", from);
	sh_setvar_int(c, "UDP_PORT", fport);
	return 0;
}

static const struct sh_subcmd udp_sub[] = {
	{ "send", u_send, "send host port data..." },
	{ "recv", u_recv, "recv port var [timeout_ms]  (sets UDP_FROM, UDP_PORT)" },
};

static int c_udp(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv);
}

/* ping host [ms]: one echo, its time in $PINGMS (rounded up, so that a
 * reply is never 0); status 1 without reply in ms (2000), 2 on an error
 */
static int c_ping(struct sh_ctx *c, int argc, char **argv)
{
	sh_int ms = 2000;
	long us;
	int r;

	if (argc < 2 || argc > 3 || (argc == 3 && sh_arg_int(c, argv[2], &ms)))
		return sh_usage(c, argv[0]);
	if (ms < 1 || ms > 60000) {
		sh_eprintf(c, "ping: 1 to 60000 ms\n");
		return 2;
	}
	r = port_ping(argv[1], ms, &us);
	if (r == -3 || r == -4) {
		sh_eprintf(c, r == -3 ? "ping: %s: unknown host\n" :
		           "ping: cannot send to %s (not permitted?)\n", argv[1]);
		return 2;
	}
	if (r) {
		/* SH_TIMEOUT */
		sh_printf(c, "no reply from %s\n", argv[1]);
		sh_unsetvar(c, "PINGMS");
		return 1;
	}
	sh_printf(c, "reply from %s: %ld.%03ld ms\n", argv[1], us / 1000, us % 1000);
	sh_setvar_int(c, "PINGMS", (us + 999) / 1000);
	return 0;
}

SH_CMD_TABLE(sh_net_cmds,
	{ "ping", c_ping, "ping host [ms] - one ICMP echo: its time, also in $PINGMS; status 1 "
	                  "without reply in ms (2000)" },
	{ "tcp", c_tcp, "tcp connect|listen|accept ... - TCP connections as file descriptors (close: exec 3<&-)", SH_SUB(tcp_sub) },
	{ "udp", c_udp, "udp send|recv ... - UDP datagrams", SH_SUB(udp_sub) },
);

#endif
