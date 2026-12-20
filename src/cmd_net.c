/*
 * esh - tcp, udp, ping and mqtt commands. TCP connections are file descriptors used
 * through redirections like files:
 *
 *   exec 3<>/dev/tcp/192.168.1.1/80   (or: tcp connect 3 192.168.1.1 80)
 *   echo "GET / HTTP/1.0" >&3 ; echo >&3 ; cat <&3 ; exec 3<&-
 */
#include "sh_priv.h"
#include "espux_mqtt.h"

#if ESH_NET

struct sockio {
	struct esh_io io;
	int s, rlen, rpos;
	unsigned char rb[128];
};

static int so_getc(struct esh_io *io, int timeout_ms)
{
	struct sockio *so = (struct sockio *)io;
	int n;

	if (so->rpos < so->rlen)
		return so->rb[so->rpos++];
	n = esh_port_sock_recv(so->s, so->rb, sizeof(so->rb), timeout_ms);
	if (n == ESH_TIMEOUT)
		return ESH_TIMEOUT;
	if (n <= 0)
		return ESH_EOF;
	so->rlen = n;
	so->rpos = 1;
	return so->rb[0];
}

static int so_write(struct esh_io *io, const char *buf, int len)
{
	return esh_port_sock_send(((struct sockio *)io)->s, buf, len, -1, NULL, NULL);
}

static void so_close(struct esh_io *io)
{
	esh_port_sock_close(((struct sockio *)io)->s);
	esh_free(io);
}

static const struct esh_io_ops so_ops = { so_getc, so_write, NULL, so_close };

static struct esh_io *sock_io(int s)
{
	struct sockio *so = esh_malloc(sizeof(*so));

	if (!so) {
		esh_port_sock_close(s);
		return NULL;
	}
	memset(so, 0, sizeof(*so));
	esh_io_init(&so->io, &so_ops);
	so->s = s;
	return &so->io;
}

static int esh_port_arg(struct esh_ctx *c, const char *s, int *port)
{
	esh_int v;

	if (esh_arg_int(c, s, &v) || v < 0 || v > 65535) {
		esh_eprintf(c, "%s: bad port\n", s);
		return -1;
	}
	*port = v;
	return 0;
}

/* ^C, for the waits of a connection */
static int net_brk(void *c)
{
	return esh_break(c);
}

static struct esh_io *tcp_connect(struct esh_ctx *c, const char *host, const char *ps)
{
	int port, s;

	if (esh_port_arg(c, ps, &port))
		return NULL;
	/* as long as the system tries, unless ^C */
	s = esh_port_tcp_connect(host, port, -1, net_brk, c);
	if (s < 0) {
		if (s != ESH_BREAK)
			esh_eprintf(c, "tcp: cannot connect to %s:%d\n", host, port);
		return NULL;
	}
	return sock_io(s);
}

/* target of a "/dev/tcp/host/port" redirection, spec is "host/port" */
struct esh_io *esh_tcp_open(struct esh_ctx *c, const char *spec)
{
	const char *slash = strrchr(spec, '/');
	struct esh_io *io;
	char *host;

	if (!slash || slash == spec) {
		esh_eprintf(c, "/dev/tcp/%s: expected /dev/tcp/host/port\n", spec);
		return NULL;
	}
	host = esh_strndup(spec, slash - spec);
	if (!host)
		return NULL;
	io = tcp_connect(c, host, slash + 1);
	esh_free(host);
	return io;
}

static int t_connect(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_io *io;

	if (argc != 4)
		return esh_usage(c, "tcp");
	io = tcp_connect(c, argv[2], argv[3]);
	return !io || esh_fd_new(c, argv[1], io) < 0;
}

static int t_listen(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_io *io;
	int port, s;

	if (argc != 3)
		return esh_usage(c, "tcp");
	if (esh_port_arg(c, argv[2], &port))
		return 2;
	s = esh_port_tcp_listen(port);
	if (s < 0) {
		esh_eprintf(c, "tcp: cannot listen on port %d\n", port);
		return 1;
	}
	io = sock_io(s);
	return !io || esh_fd_new(c, argv[1], io) < 0;
}

static int t_accept(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_io *io;
	char peer[64];
	esh_int to = -1;
	int fd, s;

	if (argc < 3 || argc > 4)
		return esh_usage(c, "tcp");
	if ((fd = esh_fd_arg(c, argv[2])) < 0)
		return 2;
	if (c->fd[fd]->ops != &so_ops) {
		esh_eprintf(c, "%s: not a socket\n", argv[2]);
		return 2;
	}
	if (argc > 3 && esh_arg_int(c, argv[3], &to))
		return 2;
	for (;;) {
		/* wait in small steps to remain interruptible */
		s = esh_port_tcp_accept(((struct sockio *)c->fd[fd])->s,
		                    (to < 0 || to > 100) ? 100 : (int)to, peer, sizeof(peer));
		if (s != ESH_TIMEOUT)
			break;
		if (esh_break(c))
			return 130;
		if (to >= 0 && (to -= 100) <= 0)
			return 1;
	}
	if (s < 0) {
		esh_eprintf(c, "tcp: accept failed\n");
		return 1;
	}
	esh_setvar(c, "TCP_PEER", peer);
	io = sock_io(s);
	return !io || esh_fd_new(c, argv[1], io) < 0;
}

/* <fd> is a descriptor number, or a variable receiving a free one */
static const struct esh_subcmd tcp_sub[] = {
	{ "connect", t_connect, "connect fd|var host port" },
	{ "listen",  t_listen,  "listen fd|var port" },
	{ "accept",  t_accept,  "accept fd|var listen_fd [timeout_ms]  (sets TCP_PEER)" },
};

static int c_tcp(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

static int u_send(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_strbuf b = { NULL, 0, 0 };
	int port, s, i, r;

	if (argc < 4)
		return esh_usage(c, "udp");
	if (esh_port_arg(c, argv[2], &port))
		return 2;
	for (i = 3; i < argc; i++) {
		if (i > 3)
			esh_sb_addc(&b, ' ');
		esh_sb_adds(&b, argv[i]);
	}
	s = esh_port_udp_open(0);
	r = s < 0 || esh_port_udp_sendto(s, argv[1], port, esh_sb_str(&b), b.len) != b.len;
	if (s >= 0)
		esh_port_sock_close(s);
	if (r)
		esh_eprintf(c, "udp: cannot send to %s:%d\n", argv[1], port);
	esh_sb_free(&b);
	return r;
}

#define UDP_MAX 1500

static int u_recv(struct esh_ctx *c, int argc, char **argv)
{
	char *buf, from[64];
	esh_int to = -1;
	int port, fport = 0, s, n;

	if (argc < 3 || argc > 4)
		return esh_usage(c, "udp");
	if (esh_port_arg(c, argv[1], &port) || (argc > 3 && esh_arg_int(c, argv[3], &to)))
		return 2;
	s = esh_port_udp_open(port);
	if (s < 0) {
		esh_eprintf(c, "udp: cannot bind port %d\n", port);
		return 1;
	}
	buf = esh_malloc(UDP_MAX);
	if (!buf) {
		esh_port_sock_close(s);
		return 1;
	}
	for (;;) {
		n = esh_port_udp_recvfrom(s, buf, UDP_MAX, (to < 0 || to > 100) ? 100 : (int)to,
		                      from, sizeof(from), &fport);
		if (n != ESH_TIMEOUT)
			break;
		if (esh_break(c) || (to >= 0 && (to -= 100) <= 0))
			break;
	}
	esh_port_sock_close(s);
	if (n >= 0)
		esh_setvarn(c, argv[2], strlen(argv[2]), buf, n);
	esh_free(buf);
	if (n < 0) {
		esh_setvar(c, argv[2], "");
		return c->brk ? 130 : 1;
	}
	esh_setvar(c, "UDP_FROM", from);
	esh_setvar_int(c, "UDP_PORT", fport);
	return 0;
}

static const struct esh_subcmd udp_sub[] = {
	{ "send", u_send, "send host port data..." },
	{ "recv", u_recv, "recv port var [timeout_ms]  (sets UDP_FROM, UDP_PORT)" },
};

static int c_udp(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

/* ping host [ms]: one echo, its time in $PINGMS (rounded up, so that a
 * reply is never 0); status 1 without reply in ms (2000), 2 on an error
 */
static int c_ping(struct esh_ctx *c, int argc, char **argv)
{
	esh_int ms = 2000;
	long us;
	int r;

	if (argc < 2 || argc > 3 || (argc == 3 && esh_arg_int(c, argv[2], &ms)))
		return esh_usage(c, argv[0]);
	if (ms < 1 || ms > 60000) {
		esh_eprintf(c, "ping: 1 to 60000 ms\n");
		return 2;
	}
	r = esh_port_ping(argv[1], ms, &us);
	if (r == -3 || r == -4) {
		esh_eprintf(c, r == -3 ? "ping: %s: unknown host\n" :
		           "ping: cannot send to %s (not permitted?)\n", argv[1]);
		return 2;
	}
	if (r) {
		/* ESH_TIMEOUT */
		esh_printf(c, "no reply from %s\n", argv[1]);
		esh_unsetvar(c, "PINGMS");
		return 1;
	}
	esh_printf(c, "reply from %s: %ld.%03ld ms\n", argv[1], us / 1000, us % 1000);
	esh_setvar_int(c, "PINGMS", (us + 999) / 1000);
	return 0;
}

/* ---- mqtt: one connection to a broker, shared by the shells ---- */

static struct ux_mqtt mq;
static struct {
	int set, port, keep, has_user, has_pass, will_retain;
	char host[64], id[32], user[32], pass[64], will[64], will_msg[32];
} mqc;

#define MQ_MS 5000              /* for the broker's answers */

/* espux's codes for a time out or a ^C */
static int mq_ux(int r)
{
	return r == ESH_TIMEOUT ? UX_ETIMEOUT : r == ESH_BREAK ? UX_EINTR : r;
}

/* a is the shell of the command (mq_lock()): ^C stops the waits, and a
 * broker which vanished is given up after MQ_MS, not lwIP's minutes
 */
static int mq_connect(void *a, const char *host, int port)
{
	return mq_ux(esh_port_tcp_connect(host, port, MQ_MS, net_brk, a));
}

static int mq_recv(void *a, int s, void *buf, int len, int ms)
{
	int r, t, sl;

	for (t = 0;; t += sl) {
		sl = ms - t < 100 ? ms - t : 100;
		r = esh_port_sock_recv(s, buf, len, sl);
		if (r != ESH_TIMEOUT || t + sl >= ms)
			return mq_ux(r);
		if (net_brk(a))
			return UX_EINTR;
	}
}

static int mq_send(void *a, int s, const void *buf, int len)
{
	return mq_ux(esh_port_sock_send(s, buf, len, MQ_MS, net_brk, a));
}

static void mq_close(void *a, int s)
{
	(void)a;
	esh_port_sock_close(s);
}

/* the lock taken, mq set up the first time, for shell c */
static void mq_lock(struct esh_ctx *c)
{
	esh_port_lock(1);
	if (!mq.connect) {
		ux_mqtt_init(&mq);
		mq.connect = mq_connect, mq.recv = mq_recv, mq.send = mq_send, mq.close = mq_close;
	}
	mq.arg = c;
}

/* with mqc, the lock held: 0, or 1 with a message */
static int mq_open(struct esh_ctx *c)
{
	static const char *const why[] = { "", "protocol version", "client id", "unavailable",
	                                   "user name or password", "not authorized" };
	ux_err_t e;

	/* the last will, also when connecting again */
	mq.will_topic = *mqc.will ? mqc.will : NULL;
	mq.will_msg = mqc.will_msg;
	mq.will_retain = mqc.will_retain;
	e = ux_mqtt_connect(&mq, mqc.host, mqc.port, mqc.id, mqc.has_user ? mqc.user : NULL,
	                    mqc.has_pass ? mqc.pass : NULL, mqc.keep, MQ_MS);
	if (e == UX_OK)
		return 0;
	if (esh_break(c))       /* ^C: nothing to say */
		return 130;
	if (mq.rc)
		esh_eprintf(c, "mqtt: refused by %s: %s\n", mqc.host,
		           mq.rc < 6 ? why[mq.rc] : "unknown reason");
	else
		esh_eprintf(c, "mqtt: %s %s:%d\n", e == UX_ENOENT ? "cannot connect to" :
		           e == UX_ETIMEOUT ? "no answer from" : "not an MQTT broker:", mqc.host, mqc.port);
	return 1;
}

/* connected again if the broker closed it, the lock held */
static int mq_up(struct esh_ctx *c)
{
	if (!mqc.set) {
		esh_eprintf(c, "mqtt: not connected (mqtt connect first)\n");
		return 1;
	}
	return ux_mqtt_alive(&mq) ? 0 : mq_open(c);
}

static int mq_str(struct esh_ctx *c, char *dst, int size, const char *src)
{
	if ((int)strlen(src) >= size) {
		esh_eprintf(c, "mqtt: %d characters at most: %s\n", size - 1, src);
		return 1;
	}
	strcpy(dst, src);
	return 0;
}

static int mq_conn(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_getopt g = ESH_GETOPT_INIT;
	char *colon;
	esh_int v;
	int r, o;

	mq_lock(c);
	ux_mqtt_close(&mq);
	memset(&mqc, 0, sizeof(mqc));
	mqc.port = 1883;
	while ((o = esh_getopt(c, &g, argc, argv, "i:u:P:k:w:W:r")) != -1) {
		if (o == 'i')
			r = mq_str(c, mqc.id, sizeof(mqc.id), g.arg);
		else if (o == 'u')
			r = mq_str(c, mqc.user, sizeof(mqc.user), g.arg), mqc.has_user = 1;
		else if (o == 'P')
			r = mq_str(c, mqc.pass, sizeof(mqc.pass), g.arg), mqc.has_pass = 1;
		else if (o == 'k') {
			r = esh_arg_int(c, g.arg, &v) || v < 0 || v > 65535;
			mqc.keep = v;
		} else if (o == 'w')
			r = mq_str(c, mqc.will, sizeof(mqc.will), g.arg) || !*g.arg;
		else if (o == 'W')
			r = mq_str(c, mqc.will_msg, sizeof(mqc.will_msg), g.arg);
		else if (o == 'r')
			r = 0, mqc.will_retain = 1;
		else
			r = 2;
		if (r)
			goto bad;
	}
	if (g.ind != argc - 1 || mq_str(c, mqc.host, sizeof(mqc.host), argv[g.ind]))
		goto bad;
	colon = strchr(mqc.host, ':');
	if (colon) {
		*colon = 0;
		if (esh_port_arg(c, colon + 1, &mqc.port))
			goto bad;
	}
	r = mq_open(c);
	/* kept even if the broker is not there yet: "pub" tries again */
	mqc.set = 1;
	esh_port_lock(0);
	return r;
bad:
	esh_port_lock(0);
	return esh_usage(c, "mqtt");
}

static int mq_pub(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_strbuf b = { NULL, 0, 0 };
	struct esh_getopt g = ESH_GETOPT_INIT;
	int i, qos = 0, retain = 0, r, o;
	ux_err_t e;

	while ((o = esh_getopt(c, &g, argc, argv, "rq:")) != -1) {
		if (o == 'r')
			retain = 1;
		else if (o == 'q' && (!strcmp(g.arg, "0") || !strcmp(g.arg, "1")))
			qos = g.arg[0] - '0';
		else
			return esh_usage(c, "mqtt");
	}
	i = g.ind;
	if (argc - i < 2 || !*argv[i])
		return esh_usage(c, "mqtt");
	for (r = i + 1; r < argc; r++) {
		if (r > i + 1)
			esh_sb_addc(&b, ' ');
		esh_sb_adds(&b, argv[r]);
	}
	mq_lock(c);
	r = mq_up(c);
	if (!r) {
		e = ux_mqtt_publish(&mq, argv[i], esh_sb_str(&b), b.len, qos, retain, MQ_MS);
		/* lost meanwhile: once more on a new connection, unless ^C */
		if (e == UX_EIO && !esh_break(c) && !mq_open(c))
			e = ux_mqtt_publish(&mq, argv[i], esh_sb_str(&b), b.len, qos, retain, MQ_MS);
		if (e != UX_OK && esh_break(c)) {
			r = 130;
		} else if (e != UX_OK) {
			esh_eprintf(c, "mqtt: %s\n", e == UX_ETIMEOUT ? "no acknowledgement" :
			           "connection lost");
			r = 1;
		}
	}
	esh_port_lock(0);
	esh_sb_free(&b);
	return r;
}

static int mq_ping(struct esh_ctx *c, int argc, char **argv)
{
	int r;

	(void)argv;
	if (argc != 1)
		return esh_usage(c, "mqtt");
	mq_lock(c);
	r = mq_up(c);
	/* lost meanwhile: once more on a new connection */
	if (!r && ux_mqtt_ping(&mq, MQ_MS) != UX_OK) {
		r = esh_break(c) ? 130 : mq_open(c);
		if (!r && ux_mqtt_ping(&mq, MQ_MS) != UX_OK) {
			r = esh_break(c) ? 130 : 1;
			if (r == 1)
				esh_eprintf(c, "mqtt: no answer to ping\n");
		}
	}
	esh_port_lock(0);
	return r;
}

static int mq_state(struct esh_ctx *c, int argc, char **argv)
{
	int up;

	(void)argv;
	if (argc != 1)
		return esh_usage(c, "mqtt");
	mq_lock(c);
	up = mqc.set && ux_mqtt_alive(&mq);
	if (!mqc.set)
		esh_printf(c, "not connected\n");
	else
		esh_printf(c, "%s %s:%d%s, id \"%s\"%s%s, keepalive %d s\n",
		          up ? "connected to" : "disconnected from", mqc.host, mqc.port,
		          up ? "" : " (again at the next pub)", mqc.id, mqc.has_user ? ", user " : "",
		          mqc.has_user ? mqc.user : "", mqc.keep);
	esh_port_lock(0);
	return !up;
}

static int mq_disc(struct esh_ctx *c, int argc, char **argv)
{
	(void)argv;
	if (argc != 1)
		return esh_usage(c, "mqtt");
	mq_lock(c);
	ux_mqtt_close(&mq);
	mqc.set = 0;
	esh_port_lock(0);
	return 0;
}

static const struct esh_subcmd mqtt_sub[] = {
	{ "connect", mq_conn,  "connect [-i id] [-u user] [-P pass] [-k keepalive_s] [-w will_topic [-W will_msg] [-r]] host[:port]" },
	{ "pub",     mq_pub,   "pub [-r] [-q 0|1] topic message...  (-r retained, -q 1 acknowledged)" },
	{ "ping",    mq_ping,  "ping  (checks the connection, reopens it; keeps a keepalive)" },
	{ "state",   mq_state, "state  (status 1 when disconnected)" },
	{ "close",   mq_disc,  "close" },
};

static int c_mqtt(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

ESH_CMD_TABLE(esh_net_cmds,
	{ "mqtt", c_mqtt, "mqtt connect|pub|ping|state|close ... - publishes to an MQTT broker over "
	                  "one connection, kept open", ESH_SUB(mqtt_sub) },
	{ "ping", c_ping, "ping host [ms] - one ICMP echo: its time, also in $PINGMS; status 1 "
	                  "without reply in ms (2000)" },
	{ "tcp", c_tcp, "tcp connect|listen|accept ... - TCP connections as file descriptors (close: exec 3<&-)", ESH_SUB(tcp_sub) },
	{ "udp", c_udp, "udp send|recv ... - UDP datagrams", ESH_SUB(udp_sub) },
);

#endif
