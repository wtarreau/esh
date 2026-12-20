/*
 * esh - Unix entry point.
 *
 *   esh [-d dir] [-x] [-c command | script [args...]]
 *   esh [-d dir] -l port        serve the shell to telnet clients
 */
#include "compat.h"
#include "sh.h"
#include "espux_proc.h"
#include "port_unix.h"

static struct ustream con_u;
static struct esh_stream con_s;

static void restore_tty(void)
{
	if (con_s.mode)
		con_s.mode(&con_s, 0);
}

static void usage(void)
{
	fprintf(stderr,
		"usage: esh [-d dir] [-x] [-c command | script [args...]]\n"
		"       esh [-d dir] -l port\n"
		"  -d dir   directory holding the flat file system (default: current)\n"
		"  -l port  serve sessions to telnet clients on this TCP port\n"
		"  -c cmd   run a command and exit\n"
		"  -x       trace commands\n");
	exit(2);
}

static char *load_file(const char *name, int *len)
{
	char *buf = NULL, *nb;
	int fd = open(name, O_RDONLY), n = 0, cap = 0, r;

	if (fd < 0)
		return NULL;
	do {
		if (n + 4096 > cap) {
			nb = realloc(buf, cap = (cap ? cap * 2 : 8192));
			if (!nb) {
				free(buf);
				close(fd);
				return NULL;
			}
			buf = nb;
		}
		r = read(fd, buf + n, cap - n);
		if (r > 0)
			n += r;
	} while (r > 0 || (r < 0 && errno == EINTR));
	close(fd);
	*len = n;
	return buf;
}

static int serve(int port, int xtrace)
{
	struct ustream u;
	struct esh_stream s;
	struct esh_ctx *c;
	char peer[64], name[80];
	int l = esh_port_tcp_listen(port), sock;

	if (l < 0) {
		perror("listen");
		return 1;
	}
	fprintf(stderr, "esh: listening on port %d\n", port);
	unix_session_fds[0] = l;
	for (;;) {
		sock = esh_port_tcp_accept(l, -1, peer, sizeof(peer));
		if (sock < 0)
			continue;
		fprintf(stderr, "esh: session from %s\n", peer);
		unix_session_fds[1] = sock;
		ustream_init_telnet(&u, &s, sock);
		c = esh_new(&s);
		if (c) {
			snprintf(name, sizeof(name), "telnet %s", peer);
			esh_set_name(c, name);
			esh_set_notfound(c, unix_exec);
			if (xtrace)
				esh_run(c, "set -x", 6);
			esh_puts(c, "esh ready. Type 'help' for commands.\n");
			esh_repl(c);
			esh_destroy(c);
		}
		esh_port_sock_close(sock);
		unix_session_fds[1] = -1;
		fprintf(stderr, "esh: session from %s closed\n", peer);
	}
}

int main(int argc, char **argv)
{
	const char *dir = NULL, *cmd = NULL;
	struct esh_ctx *c;
	int opt, port = -1, xtrace = 0, st, len;
	char *text;

	/* what "ps" shows of esh: the line it runs (argv's room) */
	ux_proc_init(argc, argv);
	while ((opt = getopt(argc, argv, "+d:l:c:xh")) != -1) {
		switch (opt) {
		case 'd': dir = optarg; break;
		case 'l': port = atoi(optarg); break;
		case 'c': cmd = optarg; break;
		case 'x': xtrace = 1; break;
		default: usage();
		}
	}
	sig_set(SIGPIPE, SIG_IGN);
	unix_cmds_register();
	/* load the script before changing directory */
	text = NULL;
	if (!cmd && optind < argc) {
		text = load_file(argv[optind], &len);
		if (!text) {
			perror(argv[optind]);
			return 127;
		}
	}
	if (dir && chdir(dir)) {
		perror(dir);
		return 1;
	}
	if (port >= 0)
		return serve(port, xtrace);

	ustream_init_stdio(&con_u, &con_s);
	unix_stdio_stream = &con_s;
	if (con_u.tty)
		con_s.mode(&con_s, 1);
	c = esh_new(&con_s);
	if (!c)
		return 1;
	esh_set_name(c, "console");
	esh_set_notfound(c, unix_exec);
	if (xtrace)
		esh_run(c, "set -x", 6);
	if (cmd) {
		esh_set_args(c, "esh", argc - optind, argv + optind);
		st = esh_run(c, cmd, strlen(cmd));
	} else if (text) {
		esh_set_args(c, argv[optind], argc - optind - 1, argv + optind + 1);
		st = esh_run(c, text, len);
		free(text);
	} else {
		if (con_u.tty)
			esh_puts(c, "esh ready. Type 'help' for commands.\n");
		st = esh_repl(c);
	}
	esh_destroy(c);
	restore_tty();
	return st;
}
