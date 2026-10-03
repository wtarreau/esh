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

struct lsarg {
	struct sh_ctx *c;
	int n, npat;
	char **pat;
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
	sh_printf(a->c, "%8ld  %s\n", size, name);
	a->n++;
	return sh_break(a->c);
}

static int c_ls(struct sh_ctx *c, int argc, char **argv)
{
	struct lsarg a = { c, 0, argc - 1, argv + 1 };

	if (port_fs_list(ls_cb, &a) < 0) {
		sh_eprintf(c, "ls: failed\n");
		return 1;
	}
	return a.npat && !a.n;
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
		io = sh_file_open(argv[i], "r");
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

	for (i = 1; i < argc; i++) {
		if (port_fs_remove(argv[i])) {
			sh_eprintf(c, "%s: cannot remove\n", argv[i]);
			r = 1;
		}
	}
	return r;
}

static int c_mv(struct sh_ctx *c, int argc, char **argv)
{
	if (argc != 3)
		return sh_usage(c, argv[0]);
	if (port_fs_rename(argv[1], argv[2])) {
		sh_eprintf(c, "%s: cannot rename\n", argv[1]);
		return 1;
	}
	return 0;
}

static int c_cp(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *in, *out;
	char buf[128];
	int n = 0, ch, r = 0;

	if (argc != 3)
		return sh_usage(c, argv[0]);
	in = sh_file_open(argv[1], "r");
	if (!in) {
		sh_eprintf(c, "%s: cannot open\n", argv[1]);
		return 1;
	}
	out = sh_file_open(argv[2], "w");
	if (!out) {
		sh_eprintf(c, "%s: cannot create\n", argv[2]);
		sh_io_unref(in);
		return 1;
	}
	do {
		ch = sh_io_getc(in, -1);
		if (ch >= 0)
			buf[n++] = ch;
		if (n && (ch < 0 || n == (int)sizeof(buf))) {
			if (out->ops->write(out, buf, n) != n) {
				sh_eprintf(c, "%s: write error\n", argv[2]);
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
		io = sh_file_open(argv[i], "r");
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

static int c_df(struct sh_ctx *c, int argc, char **argv)
{
	long total, used;

	(void)argc; (void)argv;
	if (port_fs_info(&total, &used) < 0) {
		sh_eprintf(c, "df: not supported\n");
		return 1;
	}
	sh_printf(c, "total %ld, used %ld, free %ld\n", total, used, total - used);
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
		io = sh_file_open(argv[1], "r");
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

SH_CMD_TABLE(sh_file_cmds,
	{ "readline", c_readline, "readline var - read a whole line from stdin" },
	{ "eof",      c_eof,      "eof - succeed if stdin is at its end" },
	{ "seek",     c_seek,     "seek pos [set|cur|end] - move in the file on stdin (seek 0 <&3)" },
	{ "tell",     c_tell,     "tell [var] - position in the file on stdin" },
	{ "ls",       c_ls,       "ls [pattern...] - list files (with sizes)" },
	{ "cat",      c_cat,      "cat [file|-...] - print files (or stdin)" },
	{ "rm",       c_rm,       "rm file... - remove files" },
	{ "mv",       c_mv,       "mv from to - rename a file" },
	{ "cp",       c_cp,       "cp from to - copy a file" },
	{ "df",       c_df,       "df - file system usage" },
	{ "size",     c_size,     "size file... - file sizes in bytes" },
	{ "wc",       c_size,     "wc [file...] - count the bytes of files or stdin" },
	{ "hexdump",  c_hexdump,  "hexdump [file|-] [offset [len]] - hex dump (default: stdin)" },
);
