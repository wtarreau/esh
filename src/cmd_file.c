/*
 * esh - BASIC-like file handles and flat file system commands.
 *
 *   open #3 data.csv r        or   open h data.csv r   (h receives "#3")
 *   readline #3 line ; read #3 -F , name age ; print #3 text ; close #3
 */
#include "sh_priv.h"

static const char *fs_mode(const char *m)
{
	if (!strcmp(m, "r") || !strcmp(m, "w") || !strcmp(m, "a"))
		return m;
	if (!strcmp(m, "rw") || !strcmp(m, "r+"))
		return "r+";
	return NULL;
}

static int c_open(struct sh_ctx *c, int argc, char **argv)
{
	const char *mode = argc > 3 ? fs_mode(argv[3]) : "r";
	struct sh_io *io;

	if (argc < 3 || argc > 4 || !mode)
		return sh_usage(c, argv[0]);
	io = sh_file_open(argv[2], mode);
	if (!io && !strcmp(mode, "r+"))
		io = sh_file_open(argv[2], "w+");
	if (!io) {
		sh_eprintf(c, "%s: cannot open\n", argv[2]);
		return 1;
	}
	return sh_handle_new(c, argv[1], io) < 0;
}

static int c_close(struct sh_ctx *c, int argc, char **argv)
{
	int i, fd, r = 0;

	for (i = 1; i < argc; i++) {
		fd = sh_handle(c, argv[i]);
		if (fd < 0) {
			r = 1;
			continue;
		}
		if (fd < 3) {
			sh_eprintf(c, "%s: standard handles cannot be closed\n", argv[i]);
			r = 1;
			continue;
		}
		sh_handle_close(c, fd);
	}
	return r;
}

static int c_print(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_strbuf b = { NULL, 0, 0 };
	int i = 1, fd = 1, nl = 1, first, r;

	if (i < argc && argv[i][0] == '#') {
		if ((fd = sh_handle(c, argv[i++])) < 0)
			return 2;
	}
	if (i < argc && !strcmp(argv[i], "-n")) {
		nl = 0;
		i++;
	}
	for (first = i; i < argc; i++) {
		if (i > first)
			sb_addc(&b, ' ');
		sb_adds(&b, argv[i]);
	}
	if (nl)
		sb_addc(&b, '\n');
	r = sh_write(c, fd, sb_str(&b), b.len) != b.len;
	if (r && fd != 1)
		sh_eprintf(c, "#%d: write error\n", fd);
	sb_free(&b);
	return r;
}

static int c_readline(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_strbuf b = { NULL, 0, 0 };
	int i = 1, fd = 0, r;

	if (i < argc && argv[i][0] == '#') {
		if ((fd = sh_handle(c, argv[i++])) < 0)
			return 2;
	}
	if (i != argc - 1)
		return sh_usage(c, argv[0]);
	r = sh_read_line(c, fd, &b, NULL, -1);
	sh_setvar(c, argv[i], sb_str(&b));
	sb_free(&b);
	return r != 0;
}

static int c_eof(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io;
	int fd = 0, ch;

	if (argc > 1 && (fd = sh_handle(c, argv[1])) < 0)
		return 2;
	io = c->fd[fd];
	ch = sh_io_getc(io, 0);
	if (ch >= 0)
		io->unget = ch;
	return ch != SH_EOF;
}

static int c_seek(struct sh_ctx *c, int argc, char **argv)
{
	sh_int pos;
	int fd, wh = SH_SEEK_SET;
	struct sh_io *io;

	if (argc < 3 || argc > 4)
		return sh_usage(c, argv[0]);
	if ((fd = sh_handle(c, argv[1])) < 0 || sh_arg_int(c, argv[2], &pos))
		return 2;
	if (argc > 3) {
		if (!strcmp(argv[3], "cur"))
			wh = SH_SEEK_CUR;
		else if (!strcmp(argv[3], "end"))
			wh = SH_SEEK_END;
		else if (strcmp(argv[3], "set"))
			return sh_usage(c, argv[0]);
	}
	io = c->fd[fd];
	if (!io->ops->seek) {
		sh_eprintf(c, "%s: not seekable\n", argv[1]);
		return 1;
	}
	if (wh == SH_SEEK_CUR && io->unget >= 0)
		pos--;
	io->unget = -1;
	if (io->ops->seek(io, pos, wh) < 0) {
		sh_eprintf(c, "%s: cannot seek to %ld\n", argv[1], (long)pos);
		return 1;
	}
	return 0;
}

static int c_tell(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_io *io;
	long pos;
	int fd, peeked;

	if (argc < 2 || argc > 3)
		return sh_usage(c, argv[0]);
	if ((fd = sh_handle(c, argv[1])) < 0)
		return 2;
	io = c->fd[fd];
	peeked = io->unget >= 0;
	if (!io->ops->seek || (pos = io->ops->seek(io, 0, SH_SEEK_CUR)) < 0) {
		sh_eprintf(c, "%s: not seekable\n", argv[1]);
		return 1;
	}
	if (peeked) {
		/* a byte was peeked by 'eof': step back so it is read again */
		pos--;
		io->unget = -1;
		io->ops->seek(io, pos, SH_SEEK_SET);
	}
	if (argc > 2)
		return sh_setvar_int(c, argv[2], pos) != 0;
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
		if (argv[i][0] == '#') {
			int fd = sh_handle(c, argv[i]);
			if (fd < 0 || copy_io(c, c->fd[fd], 1) < 0)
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
		sh_io_close(io);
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
		sh_io_close(in);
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
	sh_io_close(in);
	sh_io_close(out);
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
	} else if (argv[1][0] == '#') {
		if ((n = sh_handle(c, argv[1])) < 0)
			return 2;
		io = c->fd[n];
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
		sh_io_close(io);
	return 0;
}

SH_CMD_TABLE(sh_file_cmds,
	{ "open",     c_open,     "open #n|var file [r|w|a|rw] - open a file as handle #n" },
	{ "close",    c_close,    "close #n... - close handles" },
	{ "print",    c_print,    "print [#n] [-n] args... - write a line to a handle (default stdout)" },
	{ "readline", c_readline, "readline [#n] var - read a whole line" },
	{ "eof",      c_eof,      "eof [#n] - succeed if at end of input" },
	{ "seek",     c_seek,     "seek #n pos [set|cur|end] - move in a file" },
	{ "tell",     c_tell,     "tell #n [var] - current position" },
	{ "ls",       c_ls,       "ls [pattern...] - list files (with sizes)" },
	{ "cat",      c_cat,      "cat [file|#n...] - print files (or stdin)" },
	{ "rm",       c_rm,       "rm file... - remove files" },
	{ "mv",       c_mv,       "mv from to - rename a file" },
	{ "cp",       c_cp,       "cp from to - copy a file" },
	{ "df",       c_df,       "df - file system usage" },
	{ "hexdump",  c_hexdump,  "hexdump [file|#n|-] [offset [len]] - hex dump" },
);
