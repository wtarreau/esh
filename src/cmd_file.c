/*
 * esh - file commands. Like other commands, they work on the standard
 * input and output, so file descriptors opened with "exec" are used
 * through redirections:
 *
 *   exec 3<data.csv
 *   readline header <&3
 *   while read -F , name age; do ...; done <&3
 *   seek 0 <&3 ; tell pos <&3 ; exec 3<&-
 */
#include "sh_priv.h"

static int c_readline(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_strbuf b = { NULL, 0, 0 };
	int r;

	if (argc != 2)
		return sh_usage(c, argv[0]);
	r = sh_read_line(c, 0, &b, NULL, -1);
	sh_setvar(c, argv[1], sb_str(&b));
	sb_free(&b);
	return r != 0;
}

/* returns stdin's object if it is seekable, otherwise reports an error */
static struct sh_io *seekable_stdin(struct sh_ctx *c)
{
	struct sh_io *io = c->fd[0];

	if (!io) {
		sh_eprintf(c, "standard input is closed\n");
		return NULL;
	}
	if (!io->ops->seek) {
		sh_eprintf(c, "standard input is not seekable\n");
		return NULL;
	}
	return io;
}

static int c_eof(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io = c->fd[0];
	int ch;

	(void)argc; (void)argv;
	if (!io)
		return 0;
	ch = sh_io_getc(io, 0);
	if (ch >= 0)
		io->unget = ch;
	return ch != SH_EOF;
}

static int c_seek(struct sh_ctx *c, int argc, char **argv)
{
	sh_int pos;
	int wh = SH_SEEK_SET;
	struct sh_io *io;

	if (argc < 2 || argc > 3)
		return sh_usage(c, argv[0]);
	if (sh_arg_int(c, argv[1], &pos))
		return 2;
	if (argc > 2) {
		if (!strcmp(argv[2], "cur"))
			wh = SH_SEEK_CUR;
		else if (!strcmp(argv[2], "end"))
			wh = SH_SEEK_END;
		else if (strcmp(argv[2], "set"))
			return sh_usage(c, argv[0]);
	}
	if (!(io = seekable_stdin(c)))
		return 1;
	if (wh == SH_SEEK_CUR && io->unget >= 0)
		pos--;
	io->unget = -1;
	if (io->ops->seek(io, pos, wh) < 0) {
		sh_eprintf(c, "seek: cannot seek to %ld\n", (long)pos);
		return 1;
	}
	return 0;
}

static int c_tell(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io;
	long pos;
	int peeked;

	if (argc > 2)
		return sh_usage(c, argv[0]);
	if (!(io = seekable_stdin(c)))
		return 1;
	peeked = io->unget >= 0;
	if ((pos = io->ops->seek(io, 0, SH_SEEK_CUR)) < 0) {
		sh_eprintf(c, "tell: cannot get the position\n");
		return 1;
	}
	if (peeked) {
		/* a byte was peeked by 'eof': step back so it is read again */
		pos--;
		io->unget = -1;
		io->ops->seek(io, pos, SH_SEEK_SET);
	}
	if (argc > 1)
		return sh_setvar_int(c, argv[1], pos) != 0;
	sh_printf(c, "%ld\n", pos);
	return 0;
}

/* 0 for a file, 1 for a directory, <0 if missing or invalid */
static int fs_type(struct sh_ctx *c, const char *name, long *size)
{
	char path[SH_PATH_MAX];
	long sz;

	if (!sh_path(c, name, path, sizeof(path)))
		return -1;
	return port_fs_stat(path, size ? size : &sz);
}

struct lsarg {
	struct sh_ctx *c;
	const char *prefix;      /* printed before the names: "" or "dir/" */
	int n, npat;
	char **pat;              /* names to match, all without */
};

static int ls_cb(void *arg, const char *name, long size)
{
	struct lsarg *a = arg;
	int i, nl = strlen(name);

	for (i = 0; i < a->npat; i++)
		if (pmatch(a->pat[i], a->pat[i] + strlen(a->pat[i]), name, name + nl))
			break;
	if (a->npat && i == a->npat)
		return 0;
	if (size < 0)
		sh_printf(a->c, "     dir  %s%s/\n", a->prefix, name);
	else
		sh_printf(a->c, "%8ld  %s%s\n", size, a->prefix, name);
	a->n++;
	return sh_break(a->c);
}

/* lists directory dir (as typed, "" for the current one) and returns the
 * number of entries shown, or -1 if dir is not a directory
 */
static int ls_dir(struct sh_ctx *c, const char *dir, int dl, char **pat, int npat)
{
	char path[SH_PATH_MAX], prefix[SH_PATH_MAX];
	struct lsarg a = { c, prefix, 0, npat, pat };

	while (dl > 1 && dir[dl - 1] == '/')
		dl--;
	if (dl >= (int)sizeof(prefix) - 1)
		return -1;
	memcpy(prefix, dir, dl);
	prefix[dl] = 0;
	if (dl && !sh_path(c, prefix, path, sizeof(path)))
		return -1;
	if (dl && prefix[dl - 1] != '/')
		strcpy(prefix + dl, "/");
	if (port_fs_list(dl ? path : c->cwd, ls_cb, &a) < 0)
		return -1;
	return a.n;
}

static int is_wild(const char *s)
{
	for (; *s; s++)
		if (*s == '*' || *s == '?' || *s == '[')
			return 1;
	return 0;
}
/* "ls" lists the current directory, "ls *.txt x" the names matching any
 * of these patterns there, "ls dir" another directory, and "ls dir/a*"
 * the names matching "a*" there
 */
static int c_ls(struct sh_ctx *c, int argc, char **argv)
{
	char **pat = NULL, *s;
	int i, n, np = 0, r = 0;

	if (argc > 1 && !(pat = sh_malloc(argc * sizeof(*pat))))
		return 1;
	for (i = 1; i < argc; i++)
		if (!strchr(argv[i], '/') && (is_wild(argv[i]) || fs_type(c, argv[i], NULL) != 1))
			pat[np++] = argv[i];
	if (argc == 1 || np) {
		n = ls_dir(c, "", 0, pat, np);
		if (n < 0)
			sh_eprintf(c, "ls: failed\n");
		r = n <= 0 && np;
	}
	for (i = 1; i < argc && !sh_break(c); i++) {
		s = argv[i];
		if (!strchr(s, '/') && (is_wild(s) || fs_type(c, s, NULL) != 1))
			continue;
		if (!is_wild(s) && fs_type(c, s, NULL) == 1) {
			n = ls_dir(c, s, strlen(s), NULL, 0);
		} else {
			/* the last component is a pattern */
			char *slash = strrchr(s, '/'), *p = slash + 1;

			n = slash ? ls_dir(c, s, slash == s ? 1 : slash - s, &p, 1) : -1;
			if (n == 0) {
				sh_eprintf(c, "%s: not found\n", s);
				r = 1;
				continue;
			}
		}
		if (n < 0) {
			sh_eprintf(c, "%s: no such directory\n", s);
			r = 1;
		}
	}
	sh_free(pat);
	return r;
}

/* "to", or "to/<last component of from>" when to is a directory */
static const char *dest_name(struct sh_ctx *c, const char *from, const char *to, char *buf, int size)
{
	const char *b = strrchr(from, '/');

	if (fs_type(c, to, NULL) != 1)
		return to;
	b = b ? b + 1 : from;
	if (!*b || (int)(strlen(to) + 1 + strlen(b)) >= size)
		return NULL;
	sh_snprintf(buf, size, "%s/%s", to, b);
	return buf;
}

static int c_cd(struct sh_ctx *c, int argc, char **argv)
{
	char path[SH_PATH_MAX];
	long size;

	if (argc > 2)
		return sh_usage(c, argv[0]);
	if (argc == 1) {
		c->cwd[0] = 0;
		return 0;
	}
	if (!sh_path(c, argv[1], path, sizeof(path)) || port_fs_stat(path, &size) != 1) {
		sh_eprintf(c, "cd: %s: no such directory\n", argv[1]);
		return 1;
	}
	strcpy(c->cwd, path);
	return 0;
}

static int c_pwd(struct sh_ctx *c, int argc, char **argv)
{
	(void)argc; (void)argv;
	sh_printf(c, "/%s\n", c->cwd);
	return 0;
}

/* mkdir and rmdir */
static int c_mkdir(struct sh_ctx *c, int argc, char **argv)
{
	int mk = argv[0][0] == 'm', i, r = 0;
	char path[SH_PATH_MAX];

	if (argc < 2)
		return sh_usage(c, argv[0]);
	for (i = 1; i < argc; i++) {
		if (!sh_path(c, argv[i], path, sizeof(path)) || !*path ||
		    (mk ? port_fs_mkdir(path) : port_fs_rmdir(path))) {
			sh_eprintf(c, "%s: cannot %s\n", argv[i], mk ? "create" : "remove");
			r = 1;
		}
	}
	return r;
}

static int copy_io(struct sh_ctx *c, struct sh_io *in, int fd)
{
	int interactive = in == &c->conio.io;

	if (!in)
		return 0;
	char buf[128];
	int n = 0, ch;

	for (;;) {
		ch = sh_io_getc(in, -1);
		if (ch >= 0)
			buf[n++] = ch;
		if (n && (ch < 0 || n == (int)sizeof(buf) || (interactive && ch == '\n'))) {
			if (sh_write(c, fd, buf, n) < 0)
				return -1;
			n = 0;
			if (sh_break(c))
				return -1;
		}
		if (ch < 0)
			return 0;
	}
}

static int c_cat(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io;
	int i, r = 0;

	if (argc == 1)
		return copy_io(c, c->fd[0], 1) < 0;
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-")) {
			if (copy_io(c, c->fd[0], 1) < 0)
				r = 1;
			continue;
		}
		io = sh_file_open(c, argv[i], "r");
		if (!io) {
			sh_eprintf(c, "%s: cannot open\n", argv[i]);
			r = 1;
			continue;
		}
		if (copy_io(c, io, 1) < 0)
			r = 1;
		sh_io_unref(io);
	}
	return r;
}

static int c_rm(struct sh_ctx *c, int argc, char **argv)
{
	int i, r = 0;

	char path[SH_PATH_MAX];

	for (i = 1; i < argc; i++) {
		if (fs_type(c, argv[i], NULL) == 1) {
			sh_eprintf(c, "%s: is a directory (rmdir)\n", argv[i]);
			r = 1;
		} else if (!sh_path(c, argv[i], path, sizeof(path)) || port_fs_remove(path)) {
			sh_eprintf(c, "%s: cannot remove\n", argv[i]);
			r = 1;
		}
	}
	return r;
}

/* copies file from to file to (both as typed), 0 on success */
static int copy_file(struct sh_ctx *c, const char *from, const char *to)
{
	struct sh_io *in, *out;
	char buf[128];
	int n = 0, ch, r = 0;

	in = sh_file_open(c, from, "r");
	if (!in) {
		sh_eprintf(c, "%s: cannot open\n", from);
		return 1;
	}
	out = sh_file_open(c, to, "w");
	if (!out) {
		sh_eprintf(c, "%s: cannot create\n", to);
		sh_io_unref(in);
		return 1;
	}
	do {
		ch = sh_io_getc(in, -1);
		if (ch >= 0)
			buf[n++] = ch;
		if (n && (ch < 0 || n == (int)sizeof(buf))) {
			if (out->ops->write(out, buf, n) != n) {
				sh_eprintf(c, "%s: write error\n", to);
				r = 1;
				break;
			}
			n = 0;
		}
	} while (ch >= 0);
	sh_io_unref(in);
	sh_io_unref(out);
	return r;
}

/* a file that cannot be renamed, e.g. to another file system (the SD
 * card), is copied then removed
 */
static int c_mv(struct sh_ctx *c, int argc, char **argv)
{
	char a[SH_PATH_MAX], b[SH_PATH_MAX], buf[SH_PATH_MAX];
	const char *to;

	if (argc != 3)
		return sh_usage(c, argv[0]);
	to = dest_name(c, argv[1], argv[2], buf, sizeof(buf));
	if (!to || !sh_path(c, argv[1], a, sizeof(a)) || !sh_path(c, to, b, sizeof(b))) {
		sh_eprintf(c, "%s: cannot rename\n", argv[1]);
		return 1;
	}
	if (!port_fs_rename(a, b))
		return 0;
	if (fs_type(c, argv[1], NULL) != 0 || fs_type(c, to, NULL) == 1) {
		sh_eprintf(c, "%s: cannot rename\n", argv[1]);
		return 1;
	}
	if (copy_file(c, argv[1], to)) {
		port_fs_remove(b);
		return 1;
	}
	if (port_fs_remove(a)) {
		sh_eprintf(c, "%s: copied but cannot remove\n", argv[1]);
		return 1;
	}
	return 0;
}

static int c_cp(struct sh_ctx *c, int argc, char **argv)
{
	char name[SH_PATH_MAX];
	const char *to;

	if (argc != 3)
		return sh_usage(c, argv[0]);
	to = dest_name(c, argv[1], argv[2], name, sizeof(name));
	if (!to) {
		sh_eprintf(c, "%s: cannot copy\n", argv[1]);
		return 1;
	}
	return copy_file(c, argv[1], to);
}

/* counts the bytes readable from io, -1 if interrupted */
static long count_bytes(struct sh_ctx *c, struct sh_io *io)
{
	long n = 0;

	while (io && sh_io_getc(io, -1) >= 0) {
		if (!(++n & 1023) && sh_break(c))
			return -1;
	}
	return n;
}

/* "size" (seeks to the end) and "wc" (reads): byte counts. A single
 * result is printed alone, so that n=$(size file) works.
 */
static int c_size(struct sh_ctx *c, int argc, char **argv)
{
	int wc = argv[0][0] == 'w', i, r = 0;
	struct sh_io *io;
	long n;

	if (argc == 1) {
		if (!wc)
			return sh_usage(c, argv[0]);
		if ((n = count_bytes(c, c->fd[0])) < 0)
			return 130;
		sh_printf(c, "%ld\n", n);
		return 0;
	}
	for (i = 1; i < argc; i++) {
		io = sh_file_open(c, argv[i], "r");
		if (!io) {
			sh_eprintf(c, "%s: cannot open\n", argv[i]);
			r = 1;
			continue;
		}
		n = wc ? count_bytes(c, io) : io->ops->seek(io, 0, SH_SEEK_END);
		sh_io_unref(io);
		if (n < 0)
			return wc ? 130 : 1;
		if (argc == 2)
			sh_printf(c, "%ld\n", n);
		else
			sh_printf(c, "%ld %s\n", n, argv[i]);
	}
	return r;
}

/* df [dir]: the file system holding dir, the current directory by default */
static int c_df(struct sh_ctx *c, int argc, char **argv)
{
	char path[SH_PATH_MAX];
	long total, used, size;

	if (argc > 2)
		return sh_usage(c, argv[0]);
	if (argc == 2 && !sh_path(c, argv[1], path, sizeof(path)))
		return 1;
	/* not the file system that would hold it, e.g. an SD card removed */
	if (argc == 2 && port_fs_stat(path, &size) != 1) {
		sh_eprintf(c, "df: %s: no such directory\n", argv[1]);
		return 1;
	}
	if (port_fs_info(argc == 2 ? path : c->cwd, &total, &used) < 0) {
		sh_eprintf(c, "df: not supported\n");
		return 1;
	}
	sh_printf(c, "total %ld kB, used %ld kB, free %ld kB\n", total, used, total - used);
	return 0;
}

static int c_hexdump(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io;
	unsigned char buf[16];
	sh_int off = 0, len = -1;
	int n, ch, own = 0;

	if (argc < 2 || !strcmp(argv[1], "-")) {
		io = c->fd[0];
		if (!io)
			return 1;
	} else {
		io = sh_file_open(c, argv[1], "r");
		if (!io) {
			sh_eprintf(c, "%s: cannot open\n", argv[1]);
			return 1;
		}
		own = 1;
	}
	if ((argc > 2 && sh_arg_int(c, argv[2], &off)) || (argc > 3 && sh_arg_int(c, argv[3], &len)))
		goto out;
	if (off && (!io->ops->seek || io->ops->seek(io, off, SH_SEEK_SET) < 0)) {
		sh_eprintf(c, "hexdump: cannot seek\n");
		goto out;
	}
	/* one row at a time so that interactive input is shown progressively */
	while (len) {
		for (n = 0; n < 16 && n != len && (ch = sh_io_getc(io, -1)) >= 0; n++)
			buf[n] = ch;
		if (!n)
			break;
		sh_hexdump(c, off, buf, n);
		off += n;
		if (len > 0)
			len -= n;
		if (n < 16 || sh_break(c))
			break;
	}
out:
	if (own)
		sh_io_unref(io);
	return 0;
}

/* ---- head: the first lines ---- */

/* the first n lines of io: 0, -1 on a write error or a break */
static int head_io(struct sh_ctx *c, struct sh_io *io, long n)
{
	char buf[128];
	int len = 0, ch = 0;

	while (n > 0 && (ch = sh_io_getc(io, -1)) >= 0) {
		buf[len++] = ch;
		if (ch == '\n')
			n--;
		if (len == (int)sizeof(buf) || ch == '\n') {
			if (sh_write(c, 1, buf, len) < 0 || sh_break(c))
				return -1;
			len = 0;
		}
	}
	return len && sh_write(c, 1, buf, len) < 0 ? -1 : 0;
}

/* the line count of head and tail: "-n 5", "-n5" or "-5" (10 by
 * default); the index of the first file, -1 if wrong
 */
static int lines_opt(struct sh_ctx *c, int argc, char **argv, sh_int *n)
{
	const char *v = NULL;
	int i = 1;

	*n = 10;
	if (i < argc && !strcmp(argv[i], "-n") && i + 1 < argc)
		v = argv[i + 1], i += 2;
	else if (i < argc && !strncmp(argv[i], "-n", 2) && argv[i][2])
		v = argv[i++] + 2;
	else if (i < argc && argv[i][0] == '-' && argv[i][1] >= '0' && argv[i][1] <= '9')
		v = argv[i++] + 1;
	if (v && sh_arg_int(c, v, n))
		return -1;
	return *n < 0 ? -1 : i;
}

/* head or tail's files (or stdin), each under a "==> name <==" line when
 * there are several
 */
static int lines_files(struct sh_ctx *c, int argc, char **argv, int i, long n,
                       int (*fn)(struct sh_ctx *c, struct sh_io *io, long n))
{
	struct sh_io *io;
	int first = i, many = argc - i > 1, r = 0;

	if (i == argc)
		return c->fd[0] && fn(c, c->fd[0], n) < 0;
	for (; i < argc; i++) {
		if (!strcmp(argv[i], "-"))
			io = c->fd[0] ? sh_io_ref(c->fd[0]) : NULL;
		else if (!(io = sh_file_open(c, argv[i], "r"))) {
			sh_eprintf(c, "%s: cannot open\n", argv[i]);
			r = 1;
			continue;
		}
		if (many)
			sh_printf(c, "%s==> %s <==\n", i > first ? "\n" : "", argv[i]);
		if (io && fn(c, io, n) < 0) {
			sh_io_unref(io);
			return 1;
		}
		if (io)
			sh_io_unref(io);
	}
	return r;
}

/* head [-n lines | -lines] [file|-...]: 10 lines by default */
static int c_head(struct sh_ctx *c, int argc, char **argv)
{
	sh_int n;
	int i = lines_opt(c, argc, argv, &n);

	if (i < 0)
		return sh_usage(c, argv[0]);
	return lines_files(c, argc, argv, i, n, head_io);
}

/* ---- tail: the last lines ---- */

#define TAIL_PIPE 10    /* lines kept from the console or a socket... */
#define TAIL_W    80    /* ...of up to that many bytes */

/* from a file: read backwards up to the n-th last line feed, then
 * copied from there, whatever the length of the lines
 */
static int tail_seek(struct sh_ctx *c, struct sh_io *io, long n)
{
	char buf[64];
	long size, pos, start = 0;
	int len, k;

	io->unget = -1;
	size = pos = io->ops->seek(io, 0, SH_SEEK_END);
	if (size < 0)
		return -1;
	if (!n)
		return 0;
	/* a line feed ending the file only ends the last line */
	if (size > 0 && io->ops->seek(io, size - 1, SH_SEEK_SET) >= 0 &&
	    sh_io_getc(io, -1) == '\n')
		pos = size - 1;
	while (pos > 0) {
		len = pos > (long)sizeof(buf) ? (int)sizeof(buf) : (int)pos;
		pos -= len;
		if (io->ops->seek(io, pos, SH_SEEK_SET) < 0)
			return -1;
		for (k = 0; k < len; k++)
			buf[k] = sh_io_getc(io, -1);
		for (k = len - 1; k >= 0; k--)
			if (buf[k] == '\n' && --n == 0)
				break;
		if (k >= 0) {
			start = pos + k + 1;
			break;
		}
	}
	if (io->ops->seek(io, start, SH_SEEK_SET) < 0)
		return -1;
	return copy_io(c, io, 1);
}

/* from what cannot seek (the console, a socket; pipes are buffers which
 * can): the last TAIL_PIPE lines at most, cut at TAIL_W bytes
 */
static int tail_ring(struct sh_ctx *c, struct sh_io *io, long n)
{
	char *ring;
	short *lens;
	long lines = 0, i;
	int ch, len = 0, cur, r = 0;

	if (n > TAIL_PIPE) {
		sh_eprintf(c, "tail: %d lines at most from the console or a socket\n", TAIL_PIPE);
		return -1;
	}
	if (!n)
		return 0;
	ring = sh_malloc(n * TAIL_W + n * sizeof(*lens));
	if (!ring)
		return -1;
	lens = (short *)(ring + n * TAIL_W);
	for (;;) {
		ch = sh_io_getc(io, -1);
		if (ch < 0 && !len)
			break;
		cur = lines % n;
		if (ch >= 0 && ch != '\n') {
			if (len < TAIL_W)
				ring[cur * TAIL_W + len] = ch;
			len++;
			continue;
		}
		lens[cur] = len < TAIL_W ? len : TAIL_W;
		lines++;
		len = 0;
		if (ch < 0)
			break;
	}
	for (i = lines > n ? lines - n : 0; i < lines && r >= 0; i++) {
		cur = i % n;
		r = sh_write(c, 1, ring + cur * TAIL_W, lens[cur]);
		if (r >= 0)
			r = sh_write(c, 1, "\n", 1);
	}
	sh_free(ring);
	return r < 0 ? -1 : 0;
}

static int tail_io(struct sh_ctx *c, struct sh_io *io, long n)
{
	return io->ops->seek && io->ops->seek(io, 0, SH_SEEK_CUR) >= 0 ? tail_seek(c, io, n) :
	       tail_ring(c, io, n);
}

/* tail [-n lines | -lines] [file|-...]: 10 lines by default */
static int c_tail(struct sh_ctx *c, int argc, char **argv)
{
	sh_int n;
	int i = lines_opt(c, argc, argv, &n);

	if (i < 0)
		return sh_usage(c, argv[0]);
	return lines_files(c, argc, argv, i, n, tail_io);
}

/* ---- fgrep: lines holding a fixed string ---- */

#define FG_V 1          /* the lines without it */
#define FG_W 2          /* as a whole word */
#define FG_C 4          /* only the count */
#define FG_N 8          /* line numbers */
#define FG_I 16         /* any case */
#define FG_H 32         /* no file names */

static int fg_word(int ch)
{
	return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
	       (ch >= '0' && ch <= '9') || ch == '_';
}

static int fg_lower(int ch)
{
	return ch >= 'A' && ch <= 'Z' ? ch + 'a' - 'A' : ch;
}

/* the line l (len bytes) holds the string p (plen bytes) */
static int fg_match(const char *l, int len, const char *p, int plen, int flags)
{
	int i, k;

	for (i = 0; i + plen <= len; i++) {
		for (k = 0; k < plen; k++)
			if (flags & FG_I ? fg_lower((unsigned char)l[i + k]) !=
			                   fg_lower((unsigned char)p[k]) : l[i + k] != p[k])
				break;
		if (k < plen)
			continue;
		if (!(flags & FG_W) ||
		    ((!i || !fg_word((unsigned char)l[i - 1])) &&
		     (i + plen == len || !fg_word((unsigned char)l[i + plen]))))
			return 1;
	}
	return 0;
}

/* the matching lines of io, prefixed by name if not NULL: their number,
 * -1 on a write error or a break
 */
static long fg_io(struct sh_ctx *c, struct sh_io *io, const char *name, const char *p,
                  int flags)
{
	struct sh_strbuf b = { NULL, 0, 0 };
	long n = 0, line = 0;
	int ch, eof = 0;

	while (!eof) {
		b.len = 0;
		while ((ch = sh_io_getc(io, -1)) >= 0 && ch != '\n')
			if (sb_addc(&b, ch) < 0)
				break;
		if (ch < 0) {
			eof = 1;
			if (!b.len)
				break;
		}
		line++;
		if (fg_match(b.s ? b.s : "", b.len, p, strlen(p), flags) == !(flags & FG_V)) {
			n++;
			if (!(flags & FG_C)) {
				if (name)
					sh_printf(c, "%s:", name);
				if (flags & FG_N)
					sh_printf(c, "%ld:", line);
				if ((b.len && sh_write(c, 1, b.s, b.len) < 0) ||
				    sh_write(c, 1, "\n", 1) < 0) {
					n = -1;
					break;
				}
			}
		}
		if (sh_break(c)) {
			n = -1;
			break;
		}
	}
	sb_free(&b);
	return n;
}

/* one file of fgrep (name as typed, "-": stdin), its name printed first
 * if named: 0, 1 if it cannot be read, -1 to stop
 */
static int fg_file(struct sh_ctx *c, const char *f, const char *p, int flags, int named,
                   long *total)
{
	struct sh_io *io;
	long n;

	if (!strcmp(f, "-"))
		io = c->fd[0] ? sh_io_ref(c->fd[0]) : NULL;
	else if (!(io = sh_file_open(c, f, "r"))) {
		sh_eprintf(c, "%s: cannot open\n", f);
		return 1;
	}
	n = io ? fg_io(c, io, named ? f : NULL, p, flags) : 0;
	if (io)
		sh_io_unref(io);
	if (n < 0)
		return -1;
	if ((flags & FG_C) && named)
		sh_printf(c, "%s:%ld\n", f, n);
	else if (flags & FG_C)
		sh_printf(c, "%ld\n", n);
	*total += n;
	return 0;
}

/* fgrep [-vwcnih] string [file|-...]: status 0 if a line matched, 1 if
 * none, 2 on an error
 */
static int c_fgrep(struct sh_ctx *c, int argc, char **argv)
{
	static const char opts[] = "vwcnih";
	const char *p, *o;
	int i, flags = 0, r = 0, named;
	long total = 0;

	for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		if (!strcmp(argv[i], "--")) {
			i++;
			break;
		}
		for (o = argv[i] + 1; *o; o++) {
			p = strchr(opts, *o);
			if (!p)
				return sh_usage(c, argv[0]);
			flags |= 1 << (p - opts);
		}
	}
	if (i >= argc)
		return sh_usage(c, argv[0]);
	p = argv[i++];
	if (i == argc)
		return fg_file(c, "-", p, flags, 0, &total) < 0 ? 2 : !total;
	named = argc - i > 1 && !(flags & FG_H);
	for (; i < argc && r >= 0; i++)
		r |= fg_file(c, argv[i], p, flags, named, &total);
	return r ? 2 : !total;
}

SH_CMD_TABLE(sh_file_cmds,
	{ "readline", c_readline, "readline var - read a whole line from stdin" },
	{ "eof",      c_eof,      "eof - succeed if stdin is at its end" },
	{ "seek",     c_seek,     "seek pos [set|cur|end] - move in the file on stdin (seek 0 <&3)" },
	{ "tell",     c_tell,     "tell [var] - position in the file on stdin" },
	{ "ls",       c_ls,       "ls [pattern|dir|dir/pattern...] - list files (with sizes)" },
	{ "cat",      c_cat,      "cat [file|-...] - print files (or stdin)" },
	{ "rm",       c_rm,       "rm file... - remove files" },
	{ "mv",       c_mv,       "mv from to|dir - rename or move a file or directory" },
	{ "cp",       c_cp,       "cp from to|dir - copy a file" },
	{ "cd",       c_cd,       "cd [dir] - change the current directory (default: /)" },
	{ "pwd",      c_pwd,      "pwd - print the current directory" },
	{ "mkdir",    c_mkdir,    "mkdir dir... - create directories" },
	{ "rmdir",    c_mkdir,    "rmdir dir... - remove empty directories" },
	{ "df",       c_df,       "df [dir] - size and use of the file system (in kB)" },
	{ "size",     c_size,     "size file... - file sizes in bytes" },
	{ "wc",       c_size,     "wc [file...] - count the bytes of files or stdin" },
	{ "head",     c_head,     "head [-n lines | -lines] [file|-...] - the first lines (10)" },
	{ "tail",     c_tail,     "tail [-n lines | -lines] [file|-...] - the last lines (10; "
	                          "from the console 10 at most, cut at 80 bytes)" },
	{ "fgrep",    c_fgrep,    "fgrep [-vwcnih] string [file|-...] - lines holding the "
	                          "string (-v without, -w as a word, -c count, -n numbers, "
	                          "-i any case, -h no file names)" },
	{ "hexdump",  c_hexdump,  "hexdump [file|-] [offset [len]] - hex dump (default: stdin)" },
);
