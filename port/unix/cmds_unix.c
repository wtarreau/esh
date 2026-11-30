/*
 * esh - Unix-specific commands, also serving as examples of extensions:
 * mem (guarded against bad addresses), peek/poke and msr (not with
 * nolibc), and execution of external programs for names that are not
 * builtins.
 */
#include "compat.h"
#ifndef NOLIBC
#include <setjmp.h>
#endif
#include "sh.h"
#include "port_unix.h"

struct esh_stream *unix_stdio_stream;

/* ---- memory access, with bad addresses turned into errors ---- */

#ifndef NOLIBC

static sigjmp_buf mem_jb;
static volatile sig_atomic_t mem_guard;

static void mem_fault(int sig)
{
	if (mem_guard)
		siglongjmp(mem_jb, 1);
	signal(sig, SIG_DFL);
	raise(sig);
}

/* copies len bytes from src to dst, one of which may be a bad address */
static int mem_copy(volatile unsigned char *dst, volatile const unsigned char *src, int width, int len)
{
	struct sigaction sa, o1, o2;
	int ok = 0, i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = mem_fault;
	sigaction(SIGSEGV, &sa, &o1);
	sigaction(SIGBUS, &sa, &o2);
	if (!sigsetjmp(mem_jb, 1)) {
		mem_guard = 1;
		/* use the exact access width for device registers */
		switch (width) {
		case 2: *(volatile uint16_t *)dst = *(volatile const uint16_t *)src; break;
		case 4: *(volatile uint32_t *)dst = *(volatile const uint32_t *)src; break;
		case 8: *(volatile uint64_t *)dst = *(volatile const uint64_t *)src; break;
		default:
			for (i = 0; i < len; i++)
				dst[i] = src[i];
		}
		ok = 1;
	}
	mem_guard = 0;
	sigaction(SIGSEGV, &o1, NULL);
	sigaction(SIGBUS, &o2, NULL);
	return ok ? 0 : -1;
}

#else /* NOLIBC */

/* Without setjmp nor signal handlers, let the kernel do the copy: it
 * fails with EFAULT on a bad address, on either side. The access width
 * is not guaranteed, which only matters for device registers.
 */
static int mem_copy(void *dst, const void *src, int width, int len)
{
	struct iovec l, r;

	(void)width;
	l.iov_base = dst;
	l.iov_len = len;
	r.iov_base = (void *)src;
	r.iov_len = len;
	return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == len ? 0 : -1;
}

#endif

union mval {
	uint8_t b;
	uint16_t h;
	uint32_t w;
	uint64_t q;
	unsigned char raw[8];
};

static int width_arg(struct esh_ctx *c, int argc, char **argv, int i, int *w)
{
	esh_int v = sizeof(long);

	if (argc > i && esh_arg_int(c, argv[i], &v))
		return -1;
	if (v != 1 && v != 2 && v != 4 && v != 8) {
		esh_eprintf(c, "width must be 1, 2, 4 or 8\n");
		return -1;
	}
	*w = v;
	return 0;
}

static int m_read(struct esh_ctx *c, int argc, char **argv)
{
	union mval u;
	uint64_t v;
	esh_int a;
	int w;

	if (argc < 2 || esh_arg_int(c, argv[1], &a) || width_arg(c, argc, argv, 2, &w))
		return esh_usage(c, "mem");
	if (mem_copy(u.raw, (void *)a, w, w)) {
		esh_eprintf(c, "mem: bad address 0x%lx\n", a);
		return 1;
	}
	v = w == 1 ? u.b : w == 2 ? u.h : w == 4 ? u.w : u.q;
	esh_printf(c, "0x%0*llx\n", w * 2, (unsigned long long)v);
	return 0;
}

static int m_write(struct esh_ctx *c, int argc, char **argv)
{
	esh_int a, v;
	union mval u;
	int w;

	if (argc < 3 || esh_arg_int(c, argv[1], &a) || esh_arg_int(c, argv[2], &v) || width_arg(c, argc, argv, 3, &w))
		return esh_usage(c, "mem");
	switch (w) {
	case 1: u.b = v; break;
	case 2: u.h = v; break;
	case 4: u.w = v; break;
	default: u.q = v;
	}
	if (mem_copy((void *)a, u.raw, w, w)) {
		esh_eprintf(c, "mem: bad address 0x%lx\n", a);
		return 1;
	}
	return 0;
}

static int m_dump(struct esh_ctx *c, int argc, char **argv)
{
	unsigned char buf[16];
	esh_int a, len = 64;
	int n;

	if (argc < 2 || esh_arg_int(c, argv[1], &a) || (argc > 2 && esh_arg_int(c, argv[2], &len)))
		return esh_usage(c, "mem");
	for (; len > 0; len -= n, a += n) {
		n = len > 16 ? 16 : len;
		if (mem_copy(buf, (void *)a, 0, n)) {
			esh_eprintf(c, "mem: bad address 0x%lx\n", a);
			return 1;
		}
		esh_hexdump(c, a, buf, n);
		if (esh_break(c))
			return 130;
	}
	return 0;
}

static int m_alloc(struct esh_ctx *c, int argc, char **argv)
{
	esh_int n;
	void *p;

	if (argc != 2 || esh_arg_int(c, argv[1], &n) || n <= 0)
		return esh_usage(c, "mem");
	p = calloc(1, n);
	if (!p)
		return 1;
	esh_printf(c, "0x%lx\n", (unsigned long)p);
	return 0;
}

static int m_free(struct esh_ctx *c, int argc, char **argv)
{
	esh_int a;

	if (argc != 2 || esh_arg_int(c, argv[1], &a))
		return esh_usage(c, "mem");
	free((void *)a);
	return 0;
}

static const struct esh_subcmd mem_sub[] = {
	{ "read",  m_read,  "read addr [width]" },
	{ "write", m_write, "write addr value [width]" },
	{ "dump",  m_dump,  "dump addr [len]" },
	{ "alloc", m_alloc, "alloc size  (prints the address)" },
	{ "free",  m_free,  "free addr" },
};

static int c_mem(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

#ifndef NOLIBC

/* BASIC style */
static int c_peek(struct esh_ctx *c, int argc, char **argv)
{
	unsigned char v;
	esh_int a;

	if (argc != 2 || esh_arg_int(c, argv[1], &a))
		return esh_usage(c, argv[0]);
	if (mem_copy(&v, (void *)a, 1, 1)) {
		esh_eprintf(c, "peek: bad address 0x%lx\n", a);
		return 1;
	}
	esh_printf(c, "%d\n", v);
	return 0;
}

static int c_poke(struct esh_ctx *c, int argc, char **argv)
{
	unsigned char b;
	esh_int a, v;

	if (argc != 3 || esh_arg_int(c, argv[1], &a) || esh_arg_int(c, argv[2], &v))
		return esh_usage(c, argv[0]);
	b = v;
	if (mem_copy((void *)a, &b, 1, 1)) {
		esh_eprintf(c, "poke: bad address 0x%lx\n", a);
		return 1;
	}
	return 0;
}

/* ---- x86 model specific registers through /dev/cpu/N/msr ---- */

static int msr_open(struct esh_ctx *c, int argc, char **argv, int i, int mode)
{
	char path[64];
	esh_int cpu = 0;
	int fd;

	if (argc > i && esh_arg_int(c, argv[i], &cpu))
		return -1;
	snprintf(path, sizeof(path), "/dev/cpu/%ld/msr", cpu);
	fd = open(path, mode);
	if (fd < 0)
		esh_eprintf(c, "%s: %s\n", path, strerror(errno));
	return fd;
}

static int r_read(struct esh_ctx *c, int argc, char **argv)
{
	uint64_t v;
	esh_int reg;
	int fd, r;

	if (argc < 2 || esh_arg_int(c, argv[1], &reg))
		return esh_usage(c, "msr");
	if ((fd = msr_open(c, argc, argv, 2, O_RDONLY)) < 0)
		return 1;
	r = pread(fd, &v, 8, reg) != 8;
	close(fd);
	if (r) {
		esh_eprintf(c, "msr: cannot read 0x%lx\n", reg);
		return 1;
	}
	esh_printf(c, "0x%016llx\n", (unsigned long long)v);
	return 0;
}

static int r_write(struct esh_ctx *c, int argc, char **argv)
{
	esh_int reg, val;
	uint64_t v;
	int fd, r;

	if (argc < 3 || esh_arg_int(c, argv[1], &reg) || esh_arg_int(c, argv[2], &val))
		return esh_usage(c, "msr");
	if ((fd = msr_open(c, argc, argv, 3, O_WRONLY)) < 0)
		return 1;
	v = val;
	r = pwrite(fd, &v, 8, reg) != 8;
	close(fd);
	if (r) {
		esh_eprintf(c, "msr: cannot write 0x%lx\n", reg);
		return 1;
	}
	return 0;
}

static const struct esh_subcmd msr_sub[] = {
	{ "read",  r_read,  "read reg [cpu]" },
	{ "write", r_write, "write reg value [cpu]" },
};

static int c_msr(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

#endif /* !NOLIBC */

ESH_CMD_TABLE(unix_cmds,
	{ "mem",  c_mem,  "mem read|write|dump|alloc|free ... - access process memory", ESH_SUB(mem_sub) },
#ifndef NOLIBC
	{ "peek", c_peek, "peek addr - read a byte (decimal)" },
	{ "poke", c_poke, "poke addr value - write a byte" },
	{ "msr",  c_msr,  "msr read|write reg [value] [cpu] - x86 model specific registers", ESH_SUB(msr_sub) },
#endif
);

void unix_cmds_register(void)
{
	esh_register(&unix_cmds);
}

/* ---- external programs ---- */

static int find_exe(const char *name, char *path, size_t size)
{
	const char *p, *q, *env;

	if (strchr(name, '/')) {
		esh_snprintf(path, size, "%s", name);
		return access(path, X_OK) == 0;
	}
	env = getenv("PATH");
	for (p = env ? env : "/bin:/usr/bin"; *p; p = *q ? q + 1 : q) {
		q = strchr(p, ':');
		if (!q)
			q = p + strlen(p);
		esh_snprintf(path, size, "%.*s/%s", (int)(q - p), q > p ? p : ".", name);
		if (!access(path, X_OK))
			return 1;
	}
	return 0;
}

/*
 * The child inherits the terminal when the shell's stdin/stdout/stderr are
 * the real console. Otherwise its input comes from a temporary file filled
 * with the shell's stdin, and its output and errors go through pipes to the
 * shell's fd 1 and 2 (which may be redirections, captures or sockets).
 */
int unix_exec(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_stream *con = esh_console(c);
	int real = con == unix_stdio_stream;
	int in_con = esh_fd_is_console(c, 0), out_con = real && esh_fd_is_console(c, 1);
	int err_con = real && esh_fd_is_console(c, 2), tty = real && (con->flags & ESH_STREAM_TTY);
	int pp[2][2] = { { -1, -1 }, { -1, -1 } }, st, ch, n, i, open_fds;
	struct pollfd pf[2];
	int tin = -1;
	char ibuf[512];
	char path[512], buf[512];
	pid_t pid;

	(void)argc;
	if (!find_exe(argv[0], path, sizeof(path)))
		return -1;
	if (!in_con) {
		/* the input is fully collected first: no deadlock with the output pipes */
		tin = memfd_create("esh-stdin", 0);
		if (tin < 0) {
			esh_eprintf(c, "%s: cannot create input file\n", argv[0]);
			return 1;
		}
		n = 0;
		do {
			ch = esh_getc(c, 0, -1);
			if (ch >= 0)
				ibuf[n++] = ch;
			if (n && (ch < 0 || n == (int)sizeof(ibuf))) {
				if (write(tin, ibuf, n) != n)
					break;
				n = 0;
			}
		} while (ch >= 0);
		lseek(tin, 0, SEEK_SET);
	}
	if ((!out_con && pipe(pp[0])) || (!err_con && pipe(pp[1]))) {
		esh_eprintf(c, "%s: %s\n", argv[0], strerror(errno));
		st = 1;
		goto out;
	}
	if (tty && (in_con || out_con))
		con->mode(con, 0);
	sig_set(SIGINT, SIG_IGN);
	sig_set(SIGQUIT, SIG_IGN);
	pid = fork();
	if (pid == 0) {
		sig_set(SIGINT, SIG_DFL);
		sig_set(SIGQUIT, SIG_DFL);
		if (tin >= 0)
			dup2(tin, 0);
		else if (!real)
			dup2(open("/dev/null", O_RDONLY), 0);
		for (i = 0; i < 2; i++) {
			if (pp[i][1] < 0)
				continue;
			dup2(pp[i][1], i + 1);
			close(pp[i][0]);
			close(pp[i][1]);
		}
		execv(path, argv);
		_exit(127);
	}
	open_fds = 0;
	for (i = 0; i < 2; i++) {
		pf[i].fd = pp[i][0];
		pf[i].events = POLLIN;
		if (pp[i][1] >= 0) {
			close(pp[i][1]);
			pp[i][1] = -1;
			open_fds++;
		}
	}
	while (pid > 0 && open_fds) {
		n = poll(pf, 2, 100);
		if (n < 0 && errno != EINTR)
			break;
		for (i = 0; n > 0 && i < 2; i++) {
			if (pf[i].fd < 0 || !pf[i].revents)
				continue;
			n = read(pf[i].fd, buf, sizeof(buf));
			if (n > 0) {
				esh_write(c, i + 1, buf, n);
				n = 1;
				continue;
			}
			pf[i].fd = -1;
			open_fds--;
			n = 1;
		}
		if (esh_break(c))
			kill(pid, SIGINT);
	}
	st = 127;
	if (pid > 0) {
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
		st = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
	}
	sig_set(SIGINT, SIG_DFL);
	sig_set(SIGQUIT, SIG_DFL);
	if (tty && (in_con || out_con))
		con->mode(con, 1);
out:
	for (i = 0; i < 2; i++) {
		if (pp[i][0] >= 0)
			close(pp[i][0]);
		if (pp[i][1] >= 0)
			close(pp[i][1]);
	}
	if (tin >= 0)
		close(tin);
	return st;
}
