/*
 * esh - I/O objects: console, memory buffers, files, and descriptor table.
 */
#include "sh_priv.h"

void esh_io_init(struct esh_io *io, const struct esh_io_ops *ops)
{
	io->ops = ops;
	io->unget = -1;
	io->refs = 1;
}

struct esh_io *esh_io_ref(struct esh_io *io)
{
	if (io)
		io->refs++;
	return io;
}

int esh_io_getc(struct esh_io *io, int timeout_ms)
{
	int ch;

	if (io->unget >= 0) {
		ch = io->unget;
		io->unget = -1;
		return ch;
	}
	if (!io->ops->getch)
		return ESH_EOF;
	return io->ops->getch(io, timeout_ms);
}

void esh_io_unref(struct esh_io *io)
{
	if (io && --io->refs <= 0 && io->ops->close)
		io->ops->close(io);
}

/* ---- console ---- */

int esh_con_getc(struct esh_ctx *c, int timeout_ms)
{
	int ch;

	if (c->ta_len) {
		ch = c->ta[0];
		memmove(c->ta, c->ta + 1, --c->ta_len);
		return ch;
	}
	return c->con->getch(c->con, timeout_ms);
}

void esh_con_write(struct esh_ctx *c, const char *p, int n)
{
	const char *s = p, *e = p + n;

	if (!(c->con->flags & ESH_STREAM_CRLF)) {
		c->con->write(c->con, p, n);
		return;
	}
	for (; p < e; p++) {
		if (*p != '\n')
			continue;
		if (p > s)
			c->con->write(c->con, s, p - s);
		c->con->write(c->con, "\r\n", 2);
		s = p + 1;
	}
	if (e > s)
		c->con->write(c->con, s, e - s);
}

/*
 * Commands reading an interactive console are served like on a cooked
 * terminal: a whole line is first typed with the line editor (with echo),
 * ^D on an empty line is the end of input and ^C interrupts. With a
 * timeout, only the first key is waited for within that time.
 */
static int con_getc(struct esh_io *io, int timeout_ms)
{
	struct esh_ctx *c = ((struct esh_conio *)io)->c;
	int n, ch;

	if (!(c->con->flags & ESH_STREAM_TTY))
		return esh_con_getc(c, timeout_ms);
	if (c->cin_pos < c->cin_len)
		return (unsigned char)c->cin[c->cin_pos++];
	if (c->brk)
		return ESH_EOF;
	if (timeout_ms >= 0) {
		ch = esh_con_getc(c, timeout_ms);
		if (ch < 0)
			return ch;
		if (c->ta_len == (int)sizeof(c->ta))
			c->ta_len--;
		memmove(c->ta + 1, c->ta, c->ta_len++);
		c->ta[0] = ch;
	}
	if (!c->cin && !(c->cin = esh_malloc(ESH_LINE_MAX + 1)))
		return ESH_EOF;
	n = esh_readline(c, "", c->cin, ESH_LINE_MAX, NULL);
	if (n == -2)
		c->brk = BRK_ECHOED;
	if (n < 0)
		return ESH_EOF;
	c->cin[n++] = '\n';
	c->cin_len = n;
	c->cin_pos = 1;
	return (unsigned char)c->cin[0];
}

static int con_write(struct esh_io *io, const char *buf, int len)
{
	esh_con_write(((struct esh_conio *)io)->c, buf, len);
	return len;
}

const struct esh_io_ops esh_conio_ops = { con_getc, con_write, NULL, NULL };

int esh_fd_is_console(struct esh_ctx *c, int fd)
{
	return fd >= 0 && fd < ESH_MAX_FD && c->fd[fd] == &c->conio.io;
}

/* ---- memory buffers (pipes, $(..), here-docs, >@var) ---- */

static int buf_getc(struct esh_io *io, int timeout_ms)
{
	struct esh_bufio *b = (struct esh_bufio *)io;

	(void)timeout_ms;
	return b->pos < b->len ? (unsigned char)b->data[b->pos++] : ESH_EOF;
}

static int buf_write(struct esh_io *io, const char *p, int n)
{
	struct esh_bufio *b = (struct esh_bufio *)io;
	int cap;
	char *d;

	if (b->len + n > b->max) {
		b->overflow = 1;
		n = b->max - b->len;
		if (n <= 0)
			return -1;
	}
	if (b->len + n + 1 > b->cap) {
		cap = b->cap ? b->cap : 64;
		while (cap < b->len + n + 1)
			cap *= 2;
		d = esh_realloc(b->data, cap);
		if (!d) {
			b->overflow = 1;
			return -1;
		}
		b->data = d;
		b->cap = cap;
	}
	memcpy(b->data + b->len, p, n);
	b->len += n;
	b->data[b->len] = 0;
	return n;
}

static long buf_seek(struct esh_io *io, long off, int whence)
{
	struct esh_bufio *b = (struct esh_bufio *)io;

	if (whence == ESH_SEEK_CUR)
		off += b->pos;
	else if (whence == ESH_SEEK_END)
		off += b->len;
	if (off < 0 || off > b->len)
		return -1;
	b->pos = off;
	return off;
}

static void buf_close(struct esh_io *io)
{
	struct esh_bufio *b = (struct esh_bufio *)io;

	esh_free(b->data);
	esh_free(b);
}

static const struct esh_io_ops buf_ops = { buf_getc, buf_write, buf_seek, buf_close };

struct esh_bufio *esh_bufio_new(int max)
{
	struct esh_bufio *b = esh_malloc(sizeof(*b));

	if (!b)
		return NULL;
	memset(b, 0, sizeof(*b));
	esh_io_init(&b->io, &buf_ops);
	b->max = max;
	return b;
}

struct esh_bufio *esh_bufio_str(char *s, int len)
{
	struct esh_bufio *b = esh_bufio_new(len);

	if (!b) {
		esh_free(s);
		return NULL;
	}
	b->data = s;
	b->len = b->cap = len;
	return b;
}

/* returns the contents and drops the caller's reference: the data are
 * only copied if the buffer is still referenced elsewhere.
 */
char *esh_bufio_take(struct esh_bufio *b, int *len)
{
	char *s = b->data;

	if (b->io.refs > 1) {
		s = esh_strndup(s ? s : "", b->len);
		if (len)
			*len = b->len;
		esh_io_unref(&b->io);
		return s;
	}

	if (!s) {
		s = esh_malloc(1);
		if (s)
			*s = 0;
	}
	if (len)
		*len = b->len;
	esh_free(b);
	return s;
}

/* ---- files ---- */

struct esh_fileio {
	struct esh_io io;
	void *f;
	int rlen, rpos, wrote;
	unsigned char rb[64];
};

static int file_getc(struct esh_io *io, int timeout_ms)
{
	struct esh_fileio *f = (struct esh_fileio *)io;
	int n;

	(void)timeout_ms;
	if (f->rpos < f->rlen)
		return f->rb[f->rpos++];
	if (f->wrote) {
		esh_port_fs_seek(f->f, 0, ESH_SEEK_CUR);
		f->wrote = 0;
	}
	n = esh_port_fs_read(f->f, f->rb, sizeof(f->rb));
	if (n <= 0)
		return ESH_EOF;
	f->rlen = n;
	f->rpos = 1;
	return f->rb[0];
}

static int file_write(struct esh_io *io, const char *buf, int len)
{
	struct esh_fileio *f = (struct esh_fileio *)io;

	if (f->rpos < f->rlen)
		esh_port_fs_seek(f->f, f->rpos - f->rlen, ESH_SEEK_CUR);
	f->rlen = f->rpos = 0;
	f->wrote = 1;
	return esh_port_fs_write(f->f, buf, len);
}

static long file_seek(struct esh_io *io, long off, int whence)
{
	struct esh_fileio *f = (struct esh_fileio *)io;

	if (whence == ESH_SEEK_CUR)
		off -= f->rlen - f->rpos;
	f->rlen = f->rpos = f->wrote = 0;
	io->unget = -1;
	return esh_port_fs_seek(f->f, off, whence);
}

static void file_close(struct esh_io *io)
{
	struct esh_fileio *f = (struct esh_fileio *)io;

	esh_port_fs_close(f->f);
	esh_free(f);
}

static const struct esh_io_ops file_ops = { file_getc, file_write, file_seek, file_close };

/* "a/../b", "./b" and "b/" are "b" from the current directory, "/b" from
 * the root; ".." stops at the root
 */
const char *esh_path(struct esh_ctx *c, const char *name, char *buf, int size)
{
	const char *p = name, *e;
	int len = 0, n;

	if (!*name || size < 1)
		return NULL;
	if (*p != '/') {
		len = strlen(c->cwd);
		if (len >= size)
			return NULL;
		memcpy(buf, c->cwd, len);
	}
	buf[len] = 0;
	for (; *p; p = e) {
		while (*p == '/')
			p++;
		for (e = p; *e && *e != '/'; e++)
			;
		n = e - p;
		if (!n || (n == 1 && *p == '.'))
			continue;
		if (n == 2 && p[0] == '.' && p[1] == '.') {
			while (len > 0 && buf[len - 1] != '/')
				len--;
			if (len)
				len--;
			buf[len] = 0;
			continue;
		}
		if (len + (len > 0) + n >= size)
			return NULL;
		if (len)
			buf[len++] = '/';
		memcpy(buf + len, p, n);
		len += n;
		buf[len] = 0;
	}
	return buf;
}

struct esh_io *esh_file_open(struct esh_ctx *c, const char *name, const char *mode)
{
	struct esh_fileio *f;
	char path[ESH_PATH_MAX];
	void *h;

	if (!esh_path(c, name, path, sizeof(path)))
		return NULL;
	h = esh_port_fs_open(path, mode);
	if (!h)
		return NULL;
	f = esh_malloc(sizeof(*f));
	if (!f) {
		esh_port_fs_close(h);
		return NULL;
	}
	memset(f, 0, sizeof(*f));
	esh_io_init(&f->io, &file_ops);
	f->f = h;
	return &f->io;
}

/* ---- file descriptors ---- */

struct esh_io *esh_get_io(struct esh_ctx *c, int fd)
{
	return (fd >= 0 && fd < ESH_MAX_FD) ? c->fd[fd] : NULL;
}

static int fd_num(const char *s)
{
	int n = 0;

	if (!*s)
		return -1;
	for (; *s; s++) {
		if (*s < '0' || *s > '9')
			return -1;
		n = n * 10 + *s - '0';
		if (n >= ESH_MAX_FD)
			return -1;
	}
	return n;
}

int esh_fd_arg(struct esh_ctx *c, const char *spec)
{
	int n = fd_num(spec);

	if (n < 0) {
		esh_eprintf(c, "%s: bad file descriptor\n", spec);
		return -1;
	}
	if (!c->fd[n]) {
		esh_eprintf(c, "%s: file descriptor not open\n", spec);
		return -1;
	}
	return n;
}

int esh_fd_free(struct esh_ctx *c)
{
	int n;

	for (n = 3; n < ESH_MAX_FD; n++)
		if (!c->fd[n])
			return n;
	return -1;
}

void esh_fd_set(struct esh_ctx *c, int fd, struct esh_io *io)
{
	struct esh_io *old = c->fd[fd];

	c->fd[fd] = esh_io_ref(io);
	esh_io_unref(old);
}

int esh_fd_new(struct esh_ctx *c, const char *spec, struct esh_io *io)
{
	char num[8];
	int n = fd_num(spec);

	if (n < 0) {
		if (!esh_is_name(spec)) {
			esh_eprintf(c, "%s: bad file descriptor or variable name\n", spec);
			goto fail;
		}
		n = esh_fd_free(c);
		if (n < 0) {
			esh_eprintf(c, "no free file descriptor\n");
			goto fail;
		}
		esh_snprintf(num, sizeof(num), "%d", n);
		esh_setvar(c, spec, num);
	}
	esh_fd_set(c, n, io);
	esh_io_unref(io);
	return n;
fail:
	esh_io_unref(io);
	return -1;
}

int esh_getc(struct esh_ctx *c, int fd, int timeout_ms)
{
	struct esh_io *io = esh_get_io(c, fd);

	return io ? esh_io_getc(io, timeout_ms) : ESH_EOF;
}

int esh_write(struct esh_ctx *c, int fd, const void *buf, int len)
{
	struct esh_io *io = esh_get_io(c, fd);

	if (!io || !io->ops->write)
		return -1;
	return io->ops->write(io, buf, len);
}

int esh_puts(struct esh_ctx *c, const char *s)
{
	return esh_write(c, 1, s, strlen(s));
}

int esh_vfdprintf(struct esh_ctx *c, int fd, const char *fmt, va_list ap)
{
	char tmp[128], *p = tmp;
	va_list aq;
	int n;

	va_copy(aq, ap);
	n = esh_vsnprintf(tmp, sizeof(tmp), fmt, aq);
	va_end(aq);
	if (n < 0)
		return n;
	if (n >= (int)sizeof(tmp)) {
		p = esh_malloc(n + 1);
		if (!p)
			return -1;
		esh_vsnprintf(p, n + 1, fmt, ap);
	}
	n = esh_write(c, fd, p, n);
	if (p != tmp)
		esh_free(p);
	return n;
}

int esh_fdprintf(struct esh_ctx *c, int fd, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = esh_vfdprintf(c, fd, fmt, ap);
	va_end(ap);
	return n;
}

int esh_printf(struct esh_ctx *c, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = esh_vfdprintf(c, 1, fmt, ap);
	va_end(ap);
	return n;
}

int esh_eprintf(struct esh_ctx *c, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = esh_vfdprintf(c, 2, fmt, ap);
	va_end(ap);
	return n;
}

/*
 * Reads one line from fd into b (without the newline). The console uses the
 * line editor when it is interactive. Returns 0, ESH_EOF if nothing could be
 * read, or ESH_TIMEOUT.
 */
int esh_read_line(struct esh_ctx *c, int fd, struct esh_strbuf *b, const char *prompt, int timeout_ms)
{
	int ch, n;
	char *buf;

	if (esh_fd_is_console(c, fd) && (c->con->flags & ESH_STREAM_TTY) && timeout_ms < 0) {
		buf = esh_malloc(ESH_LINE_MAX);
		if (!buf)
			return ESH_EOF;
		n = esh_readline(c, prompt, buf, ESH_LINE_MAX, NULL);
		if (n >= 0)
			esh_sb_add(b, buf, n);
		esh_free(buf);
		if (n == -2)
			c->brk = BRK_ECHOED;
		return n < 0 ? ESH_EOF : 0;
	}
	if (prompt && esh_fd_is_console(c, fd) && (c->con->flags & ESH_STREAM_TTY))
		esh_con_write(c, prompt, strlen(prompt));
	for (;;) {
		ch = esh_getc(c, fd, timeout_ms);
		if (ch == ESH_TIMEOUT)
			return ESH_TIMEOUT;
		if (ch < 0)
			return b->len ? 0 : ESH_EOF;
		if (ch == '\n')
			return 0;
		if (ch == 3 && esh_fd_is_console(c, fd)) {
			c->brk = BRK_PENDING;
			return ESH_EOF;
		}
		if (ch != '\r')
			esh_sb_addc(b, ch);
	}
}
