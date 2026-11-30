/*
 * esh - files over the console with XMODEM or YMODEM, as in ebasic:
 *
 *   xrecv [file | dir/]      receives with either (YMODEM gives the name)
 *   xsend file               sends with XMODEM
 *   ysend file               sends with YMODEM (name and size first)
 *
 * xrecv takes blocks of 128 or 1024 bytes, with a CRC or a checksum, and
 * with YMODEM a block 0 first, giving the file's name and size. Without
 * the size (XMODEM), the ^Z (26) padding the last block is removed. xsend
 * sends 1024-byte blocks with a CRC, or 128-byte ones to a receiver asking
 * for a checksum; ysend sends the same blocks after a block 0 with the
 * name and size, and ends the batch with an empty one.
 *
 * The transfer uses the session's console, switched to binary mode for
 * its duration (ESH_CTL_BINARY). ^C before the first block, or the
 * terminal program cancelling, stops it.
 */
#include "sh_priv.h"

#if ESH_XMODEM

enum { SOH = 1, STX = 2, EOT = 4, ACK = 6, NAK = 21, CAN = 24, SUB = 26 };

struct xm {
	struct esh_ctx *c;
	struct esh_stream *s;
	struct esh_io *f;                /* the file, NULL until opened */
	unsigned char *buf;                   /* 1024 bytes */
};

static int xm_getc(struct xm *x, int ms)
{
	return x->s->getch(x->s, ms);
}

static void xm_putc(struct xm *x, int ch)
{
	unsigned char b = ch;

	x->s->write(x->s, &b, 1);
}

static void xm_binary(struct xm *x, long on)
{
	if (x->s->ctl)
		x->s->ctl(x->s, ESH_CTL_BINARY, &on);
}

/* skips what the other side still sends, until 1 s of silence */
static void xm_purge(struct xm *x)
{
	while (xm_getc(x, 1000) >= 0)
		;
}

static void xm_cancel(struct xm *x)
{
	xm_putc(x, CAN);
	xm_putc(x, CAN);
	xm_purge(x);
}

static unsigned crc16(const unsigned char *p, int n)
{
	unsigned crc = 0;
	int i;

	while (n--) {
		crc ^= *p++ << 8;
		for (i = 0; i < 8; i++)
			crc = crc & 0x8000 ? (crc << 1 ^ 0x1021) & 0xffff : crc << 1 & 0xffff;
	}
	return crc;
}

static unsigned sum8(const unsigned char *p, int n)
{
	unsigned s = 0;

	while (n--)
		s += *p++;
	return s & 0xff;
}

/* the name without its directories */
static const char *xm_base(const char *s)
{
	const char *b = s;

	for (; *s; s++)
		if (*s == '/')
			b = s + 1;
	return b;
}

/* messages around the transfer, on the console */
static void xm_msg(struct xm *x, const char *msg)
{
	esh_fdprintf(x->c, 2, "%s\n", msg);
}

/* ---- receiving ---- */

/* the data and check of a block into buf: 0 if right, -1 on timeout */
static int xm_body(struct xm *x, int size, int crc)
{
	unsigned chk = 0;
	int ch, i;

	for (i = 0; i < size + 1 + crc; i++) {
		ch = xm_getc(x, 1000);
		if (ch < 0)
			return -1;
		if (i < size)
			x->buf[i] = ch;
		else
			chk = chk << 8 | ch;
	}
	return chk != (crc ? crc16(x->buf, size) : sum8(x->buf, size));
}

/* writes the len bytes of a block, but past the size given by YMODEM */
static int xm_write(struct xm *x, const char *name, unsigned len, long n, long total)
{
	if (total >= 0 && n + (long)len > total)
		len = n < total ? total - n : 0;
	if (!len)
		return 0;
	/* created only now: a cancelled transfer leaves the file alone */
	if (!x->f && !(x->f = esh_file_open(x->c, name, "w")))
		return -1;
	return x->f->ops->write(x->f, (const char *)x->buf, len) != (int)len ? -1 : (int)len;
}

/* YMODEM's block 0: the file name, NUL, the size in decimal (then other
 * fields); the name goes after dir unless one was given. -1 on error.
 */
static int xm_header(struct xm *x, char *name, int size, long *total)
{
	const char *p = (const char *)x->buf, *b;
	int nl = strlen(name);

	if (!memchr(p, 0, 127))
		return -1;
	b = xm_base(p);
	if (!nl || name[nl - 1] == '/') {
		if (!*b || nl + (int)strlen(b) >= size)
			return -1;
		strcpy(name + nl, b);
	}
	p += strlen(p) + 1;
	if (*p >= '0' && *p <= '9')
		for (*total = 0; *p >= '0' && *p <= '9'; p++)
			*total = *total * 10 + *p - '0';
	return 0;
}

static int c_xrecv(struct esh_ctx *c, int argc, char **argv)
{
	struct xm x = { .c = c, .s = esh_console(c) };
	char name[ESH_PATH_MAX];
	unsigned blk = 1, len = 0, size;
	int ch, num, crc = 1, tries = 0, got = 0, ymodem = 0, named, r = 1;
	long n = 0, total = -1;

	if (argc > 2)
		return esh_usage(c, argv[0]);
	*name = 0;
	if (argc == 2)
		esh_snprintf(name, sizeof(name), "%s", argv[1]);
	named = *name && name[strlen(name) - 1] != '/';
	x.buf = esh_malloc(1024);
	if (!x.buf)
		return 1;
	/* only YMODEM gives a name, which is seen at its first block */
	xm_msg(&x, named ? "Send with XMODEM or YMODEM now, ^C cancels" :
	                   "No file name: send with YMODEM now, ^C cancels");
	xm_binary(&x, 1);
	for (;;) {
		/* asks for the first block every 3 s for a minute, with a CRC,
		 * then with a checksum for senders without CRC
		 */
		if (!got) {
			if (tries == 20)
				goto fail;
			crc = tries < 10;
			xm_putc(&x, crc ? 'C' : NAK);
			tries++;
		}
		ch = xm_getc(&x, got ? 10000 : 3000);
		/* nothing to skip before the first block: no sender yet */
		if (ch == 3 && !got) {
			xm_putc(&x, CAN);
			xm_putc(&x, CAN);
			goto fail;
		}
		if (ch == ESH_EOF)
			goto fail;
		if (ch < 0) {
			if (got && ++tries > 10)
				goto cancel;
			if (got)
				xm_putc(&x, NAK);
			continue;
		}
		if (ch == CAN)
			goto fail;
		if (ch == EOT)
			break;
		if (ch != SOH && ch != STX)
			continue;
		size = ch == SOH ? 128 : 1024;
		got = 1;
		num = xm_getc(&x, 1000);
		ch = xm_getc(&x, 1000);
		if (num < 0 || ch < 0 || (num ^ ch) != 0xff)
			goto bad;
		if (num == (int)((blk - 1) & 0xff) && (blk > 1 || ymodem)) {
			/* our ACK was lost: the block again (block 0: its 'C' too) */
			xm_purge(&x);
			xm_putc(&x, ACK);
			if (blk == 1)
				xm_putc(&x, 'C');
			continue;
		}
		/* only block 0 may come instead of the first one: YMODEM */
		if (num != (int)(blk & 0xff) && (blk > 1 || num)) {
			xm_cancel(&x);
			goto fail;
		}
		if (num) {
			if (!*name || name[strlen(name) - 1] == '/') {
				/* XMODEM gives no name */
				xm_cancel(&x);
				xm_binary(&x, 0);
				esh_eprintf(c, "xrecv: XMODEM gives no name: xrecv file\n");
				goto out;
			}
			/* the previous block is kept until now for the padding */
			ch = xm_write(&x, name, len, n, total);
			if (ch < 0)
				goto cancel;
			n += ch;
			len = 0;
		}
		ch = xm_body(&x, size, crc);
		if (ch)
			goto bad;
		tries = 0;
		xm_putc(&x, ACK);
		if (!num) {
			/* block 0: an empty name means nothing to send */
			if (!*x.buf || xm_header(&x, name, sizeof(name), &total) < 0)
				goto cancel;
			ymodem = 1;
			xm_putc(&x, 'C');
			continue;
		}
		len = size;
		blk++;
		continue;
	bad:
		if (++tries > 10)
			goto cancel;
		xm_purge(&x);
		xm_putc(&x, NAK);
	}
	xm_putc(&x, ACK);
	while (total < 0 && len && x.buf[len - 1] == SUB)
		len--;
	ch = xm_write(&x, name, len, n, total);
	if (ch < 0)
		goto fail;
	n += ch;
	/* an empty file is created too */
	if (!x.f && !(x.f = esh_file_open(c, name, "w")))
		goto fail;
	/* YMODEM ends the batch with an empty block 0; only one file here */
	if (ymodem) {
		xm_putc(&x, 'C');
		ch = xm_getc(&x, 5000);
		if (ch == SOH || ch == STX) {
			size = ch == SOH ? 128 : 1024;
			num = xm_getc(&x, 1000);
			ch = xm_getc(&x, 1000);
			if (num == 0 && ch == 0xff && !xm_body(&x, size, 1) && !*x.buf)
				xm_putc(&x, ACK);
			else
				xm_cancel(&x);
		}
	}
	xm_binary(&x, 0);
	esh_eprintf(c, "%ld bytes received in %s\n", n, name);
	r = 0;
	goto out;
cancel:
	xm_cancel(&x);
fail:
	xm_binary(&x, 0);
	esh_eprintf(c, "xrecv: transfer failed\n");
out:
	if (x.f)
		esh_io_unref(x.f);
	esh_free(x.buf);
	return r;
}

/* ---- sending ---- */

/* the receiver's request: 'C' for a CRC (1), NAK for a checksum (0, if
 * sum), waited for s seconds; -1 on ^C, CAN or timeout
 */
static int xm_wait_req(struct xm *x, int s, int sum)
{
	int ch;

	while (s-- > 0) {
		ch = xm_getc(x, 1000);
		if (ch == 'C' || (sum && ch == NAK))
			return ch == 'C';
		if (ch == 3 || ch == CAN || ch == ESH_EOF)
			return -1;
	}
	return -1;
}

/* sends block blk until acknowledged: 0, or -1 */
static int xm_block(struct xm *x, unsigned blk, int size, int crc)
{
	unsigned sum;
	unsigned char h[3], t[2];
	int ch, tries;

	for (tries = 0; tries < 10; tries++) {
		h[0] = size == 1024 ? STX : SOH;
		h[1] = blk & 0xff;
		h[2] = ~blk & 0xff;
		x->s->write(x->s, h, 3);
		x->s->write(x->s, x->buf, size);
		if (crc) {
			sum = crc16(x->buf, size);
			t[0] = sum >> 8;
			t[1] = sum & 0xff;
			x->s->write(x->s, t, 2);
		} else
			xm_putc(x, sum8(x->buf, size));
		do
			ch = xm_getc(x, 10000);
		while (ch >= 0 && ch != ACK && ch != NAK && ch != CAN);
		if (ch == ACK)
			return 0;
		if (ch == CAN || ch == ESH_EOF)
			return -1;
	}
	xm_cancel(x);
	return -1;
}

/* the file's blocks then EOT: the bytes sent, or -1 */
static long xm_send(struct xm *x, int crc)
{
	unsigned blk = 1, size = crc ? 1024 : 128;
	int len, ch;
	long n = 0;

	for (;; blk++) {
		for (len = 0; len < (int)size && (ch = esh_io_getc(x->f, -1)) >= 0; len++)
			x->buf[len] = ch;
		if (!len)
			break;
		memset(x->buf + len, SUB, size - len);
		if (xm_block(x, blk, size, crc) < 0)
			return -1;
		n += len;
	}
	/* YMODEM receivers often answer the first EOT with a NAK */
	for (len = 0; len < 10; len++) {
		xm_putc(x, EOT);
		ch = xm_getc(x, 5000);
		if (ch == ACK)
			return n;
		if (ch == ESH_EOF)
			break;
	}
	xm_cancel(x);
	return -1;
}

static int c_xsend(struct esh_ctx *c, int argc, char **argv)
{
	struct xm x = { .c = c, .s = esh_console(c) };
	int y = argv[0][0] == 'y', crc;
	long n = -1, size = -1;

	if (argc != 2)
		return esh_usage(c, argv[0]);
	x.f = esh_file_open(c, argv[1], "r");
	if (!x.f) {
		esh_eprintf(c, "%s: cannot open\n", argv[1]);
		return 1;
	}
	if (x.f->ops->seek && (size = x.f->ops->seek(x.f, 0, ESH_SEEK_END)) >= 0)
		x.f->ops->seek(x.f, 0, ESH_SEEK_SET);
	x.buf = esh_malloc(1024);
	if (!x.buf) {
		esh_io_unref(x.f);
		return 1;
	}
	xm_msg(&x, y ? "Receive with YMODEM now, ^C cancels" : "Receive with XMODEM now, ^C cancels");
	xm_binary(&x, 1);
	crc = xm_wait_req(&x, 60, !y);
	if (crc < 0)
		goto done;
	if (y) {
		/* block 0: name and size, then the receiver asks again */
		memset(x.buf, 0, 128);
		esh_snprintf((char *)x.buf, 100, "%s", xm_base(argv[1]));
		if (size >= 0)
			esh_snprintf((char *)x.buf + strlen((char *)x.buf) + 1, 20, "%ld", size);
		if (xm_block(&x, 0, 128, 1) < 0 || xm_wait_req(&x, 10, 0) < 0)
			goto done;
	}
	n = xm_send(&x, crc);
	if (y && n >= 0) {
		/* an empty block 0 ends the batch */
		memset(x.buf, 0, 128);
		if (xm_wait_req(&x, 10, 0) < 0 || xm_block(&x, 0, 128, 1) < 0)
			n = -1;
	}
done:
	xm_binary(&x, 0);
	if (n >= 0)
		esh_eprintf(c, "%ld bytes sent\n", n);
	else
		esh_eprintf(c, "%s: transfer failed\n", argv[0]);
	esh_io_unref(x.f);
	esh_free(x.buf);
	return n < 0;
}

ESH_CMD_TABLE(esh_xmodem_cmds,
	{ "xrecv", c_xrecv, "xrecv [file | dir/] - receives a file with XMODEM or YMODEM" },
	{ "xsend", c_xsend, "xsend file - sends a file with XMODEM" },
	{ "ysend", c_xsend, "ysend file - sends a file with YMODEM" },
);

#endif
