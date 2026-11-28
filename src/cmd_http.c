/*
 * esh - HTTP client and URL encoding:
 *
 *   http get url                     the body on the output
 *   http post|put url [data]         data, or the input, as the body
 *   http recv [-v] url [file | dir/] GET into a file, named after the URL
 *   http send url file               PUT of a file
 *   urlencode string..., urldecode string...
 *
 * Requests are HTTP/1.0 in close mode, with a Host header and a
 * Content-Length for bodies; the reply ends at its Content-Length or when
 * the server closes. $HTTPSTS receives the status. A status other than 2xx
 * gives status 1, as do connection failures and 10 seconds without data;
 * ^C stops waiting (status 130). Only plain "http://" works, no HTTPS.
 */
#include "sh_priv.h"

#if SH_NET

#define HTTP_IDLE_MS 10000
#define HTTP_HDRS    4                  /* -H at most */

struct http {
	struct sh_ctx *c;
	int s;                          /* socket, -1 when closed */
	int status;
	long clen;                      /* Content-Length, -1 if none */
	int rpos, rlen;
	unsigned char rb[256];
	char reason[40];
	int verbose;                    /* recv -v: progress dots */
	int dots;
	unsigned long t0;
};

static int lower(int c)
{
	return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

/* 1 if s starts with pfx (in lower case), whatever the case */
static int prefix(const char *s, const char *pfx)
{
	while (*pfx && lower(*s) == *pfx)
		s++, pfx++;
	return !*pfx;
}

static void h_close(struct http *h)
{
	if (h->s >= 0)
		port_sock_close(h->s);
	h->s = -1;
}

/* up to len bytes of the reply: their number, 0 at its end, -1 on timeout
 * (reported), -130 on ^C
 */
static int h_read(struct http *h, void *buf, int len)
{
	int n, t;

	if (h->rpos < h->rlen) {
		n = h->rlen - h->rpos;
		if (n > len)
			n = len;
		memcpy(buf, h->rb + h->rpos, n);
		h->rpos += n;
		return n;
	}
	for (t = 0;; t += 100) {
		n = port_sock_recv(h->s, buf, len, 100);
		if (n != SH_TIMEOUT)
			return n < 0 ? 0 : n;
		if (sh_break(h->c))
			return -130;
		if (t >= HTTP_IDLE_MS) {
			sh_eprintf(h->c, "http: no answer from the server\n");
			return -1;
		}
	}
}

static int h_getc(struct http *h)
{
	int n;

	if (h->rpos >= h->rlen) {
		n = h_read(h, h->rb, sizeof(h->rb));
		if (n <= 0)
			return n < 0 ? n : SH_EOF;
		h->rpos = 0;
		h->rlen = n;
	}
	return h->rb[h->rpos++];
}

static int h_send(struct http *h, const void *buf, int len)
{
	if (len > 0 && port_sock_send(h->s, buf, len) != len) {
		sh_eprintf(h->c, "http: the connection was lost\n");
		return -1;
	}
	return 0;
}

/* connects to the server of "http://host[:port][/path]" and sends the
 * request, with a body of blen bytes to follow if blen >= 0
 */
static int h_request(struct http *h, const char *method, const char *url, const char *type,
                     long blen, char **hdrs, int nhdrs)
{
	char req[640], host[64];
	const char *p, *e, *path;
	long port = 80;
	int n, i;

	sh_setvar_int(h->c, "HTTPSTS", 0);
	if (prefix(url, "https://")) {
		sh_eprintf(h->c, "http: no HTTPS, only http:// URLs\n");
		return -1;
	}
	if (!prefix(url, "http://"))
		goto bad;
	p = url + 7;
	for (e = p; *e && *e != '/' && *e != ':' && *e != '?'; e++)
		;
	n = e - p;
	if (!n || n >= (int)sizeof(host))
		goto bad;
	memcpy(host, p, n);
	host[n] = 0;
	if (*e == ':') {
		for (port = 0, e++; *e >= '0' && *e <= '9' && port <= 65535; e++)
			port = port * 10 + *e - '0';
		if (port < 1 || port > 65535)
			goto bad;
	}
	if (*e && *e != '/' && *e != '?')
		goto bad;
	path = *e == '/' ? e : "/";
	n = sh_snprintf(req, sizeof(req), "%s %s%s HTTP/1.0\r\nHost: %.*s\r\n"
	                "User-Agent: esh%s%s\r\nConnection: close\r\n",
	                method, path, *e == '?' ? e : "", (int)(e - p), p,
	                sh_version ? "/" : "", sh_version ? sh_version : "");
	if (type)
		n += sh_snprintf(req + n, n < (int)sizeof(req) ? sizeof(req) - n : 0,
		                 "Content-Type: %s\r\n", type);
	if (blen >= 0)
		n += sh_snprintf(req + n, n < (int)sizeof(req) ? sizeof(req) - n : 0,
		                 "Content-Length: %ld\r\n", blen);
	for (i = 0; i < nhdrs; i++)
		n += sh_snprintf(req + n, n < (int)sizeof(req) ? sizeof(req) - n : 0,
		                 "%s\r\n", hdrs[i]);
	n += sh_snprintf(req + n, n < (int)sizeof(req) ? sizeof(req) - n : 0, "\r\n");
	if (n >= (int)sizeof(req)) {
		sh_eprintf(h->c, "http: request too long\n");
		return -1;
	}
	h->s = port_tcp_connect(host, port);
	if (h->s < 0) {
		sh_eprintf(h->c, "http: cannot connect to %s\n", host);
		return -1;
	}
	return h_send(h, req, n);
bad:
	sh_eprintf(h->c, "http: bad URL: %s\n", url);
	return -1;
}

/* the status line and the headers, into h->status and h->clen: 0 if
 * the status is 2xx, 1 if not (reported), <0 on errors (-130 on ^C)
 */
static int h_reply(struct http *h)
{
	char line[128];
	const char *p;
	int n, ch, first = 1;

	h->clen = -1;
	for (;;) {
		for (n = 0;;) {
			ch = h_getc(h);
			if (ch == SH_EOF)
				goto lost;
			if (ch < 0)
				return ch;
			if (ch == '\n')
				break;
			if (ch != '\r' && n < (int)sizeof(line) - 1)
				line[n++] = ch;
		}
		line[n] = 0;
		if (first) {
			p = strchr(line, ' ');
			if (!prefix(line, "http/") || !p)
				goto lost;
			while (*p == ' ')
				p++;
			for (h->status = 0; *p >= '0' && *p <= '9'; p++)
				h->status = h->status * 10 + *p - '0';
			while (*p == ' ')
				p++;
			sh_snprintf(h->reason, sizeof(h->reason), "%s", p);
			first = 0;
			continue;
		}
		if (!n)
			break;
		if (prefix(line, "content-length:")) {
			for (p = line + 15; *p == ' '; p++)
				;
			for (h->clen = 0; *p >= '0' && *p <= '9'; p++)
				h->clen = h->clen * 10 + *p - '0';
		}
	}
	sh_setvar_int(h->c, "HTTPSTS", h->status);
	if (h->status < 200 || h->status > 299) {
		sh_eprintf(h->c, "http: %d %s\n", h->status, h->reason);
		return 1;
	}
	return 0;
lost:
	sh_eprintf(h->c, "http: not an HTTP answer\n");
	return -1;
}

/* the body, to fd or to the file f: 0, or 1 on errors (130 on ^C). It
 * goes through a buffer of SH_XFER_BUF bytes, else 4 kB, as the memory
 * allows, filled before being written: few large writes, whole sectors on
 * FAT, are much faster on SD cards than many small ones.
 */

/* recv -v, after n bytes: 32 dots for the whole body from 64 kB, or one
 * per 32 kB when its length is unknown (as ebasic)
 */
static void h_dots(struct http *h, long n)
{
	while (h->clen < 0 ? n >= (h->dots + 1) * 32768L :
	       h->clen >= 65536 && h->dots < 32 &&
	       n >= (long)((long long)h->clen * (h->dots + 1) / 32)) {
		sh_write(h->c, 1, ".", 1);
		h->dots++;
	}
}

static int h_body(struct http *h, int fd, struct sh_io *f)
{
	char small[256], *buf;
	int size = SH_XFER_BUF, len = 0, r = 0, w;
	long n = 0, want;

	buf = sh_malloc_xfer(size);
	if (!buf && size > 4096)
		buf = sh_malloc_xfer(size = 4096);
	if (!buf) {
		buf = small;
		size = sizeof(small);
	}
	for (;;) {
		if (len < size && (h->clen < 0 || n + len < h->clen)) {
			want = h->clen < 0 ? size - len : h->clen - n - len;
			r = h_read(h, buf + len, want < size - len ? (int)want : size - len);
			if (r > 0) {
				len += r;
				continue;
			}
		}
		/* the buffer is full, or the body is over (r <= 0) */
		if (len) {
			w = f ? f->ops->write(f, buf, len) : sh_write(h->c, fd, buf, len);
			if (w != len) {
				sh_eprintf(h->c, "http: cannot write the body\n");
				r = -1;
				break;
			}
			n += len;
			len = 0;
			if (h->verbose)
				h_dots(h, n);
		}
		if (r <= 0 || (h->clen >= 0 && n >= h->clen))
			break;
	}
	if (buf != small)
		sh_free(buf);
	if (r < 0)
		return r == -130 ? 130 : 1;
	if (h->verbose && h->dots)
		sh_write(h->c, 1, "\n", 1);
	if (h->clen >= 0 && n < h->clen) {
		sh_eprintf(h->c, "http: the answer is truncated\n");
		return 1;
	}
	if (h->verbose)
		sh_printf(h->c, "%ld bytes received in %lu s\n", n,
		          (port_ms() - h->t0 + 500) / 1000);
	return 0;
}

/* the reply, then its body to the output: the command's status */
static int h_finish(struct http *h)
{
	int r = h_reply(h);

	if (!r)
		r = h_body(h, 1, NULL);
	h_close(h);
	return r == -130 ? 130 : r < 0 ? 1 : r;
}

/* options -t type and -H header before the URL: the index of the URL */
static int h_opts(int argc, char **argv, const char **type,
                  char **hdrs, int *nhdrs)
{
	int i;

	*nhdrs = 0;
	for (i = 1; i + 1 < argc && argv[i][0] == '-'; i += 2) {
		if (!strcmp(argv[i], "-t"))
			*type = argv[i + 1];
		else if (!strcmp(argv[i], "-H") && *nhdrs < HTTP_HDRS)
			hdrs[(*nhdrs)++] = argv[i + 1];
		else
			return -1;
	}
	return i < argc ? i : -1;
}

static int h_get(struct sh_ctx *c, int argc, char **argv)
{
	struct http h = { .c = c, .s = -1 };
	const char *type = NULL;
	char *hdrs[HTTP_HDRS];
	int n, i = h_opts(argc, argv, &type, hdrs, &n);

	if (i < 0 || i + 1 != argc)
		return sh_usage(c, "http");
	if (h_request(&h, "GET", argv[i], NULL, -1, hdrs, n)) {
		h_close(&h);
		return 1;
	}
	return h_finish(&h);
}

/* the body of POST or PUT: the argument, the input file streamed, or
 * any other input (a pipe...) collected first
 */
static int h_post(struct sh_ctx *c, int argc, char **argv)
{
	struct http h = { .c = c, .s = -1 };
	int put = argv[0][1] == 'u';
	const char *type = put ? "application/octet-stream" : "application/x-www-form-urlencoded";
	char *hdrs[HTTP_HDRS], *data = NULL, buf[256];
	struct sh_io *in = NULL;
	long len, cur, n;
	int nh, i = h_opts(argc, argv, &type, hdrs, &nh), r = 1, k, ch;

	if (i < 0 || argc - i > 2)
		return sh_usage(c, "http");
	if (argc - i == 2) {
		data = argv[i + 1];
		len = strlen(data);
	} else {
		in = sh_get_io(c, 0);
		if (!in || sh_fd_is_console(c, 0)) {
			sh_eprintf(c, "http: give the data, or redirect the input\n");
			return 1;
		}
		if (in->ops->seek && (cur = in->ops->seek(in, 0, SH_SEEK_CUR)) >= 0 &&
		    (len = in->ops->seek(in, 0, SH_SEEK_END)) >= cur &&
		    in->ops->seek(in, cur, SH_SEEK_SET) == cur) {
			len -= cur;
		} else {
			data = sh_malloc(SH_CAPTURE_MAX);
			if (!data)
				return 1;
			for (len = 0; (ch = sh_io_getc(in, -1)) >= 0; data[len++] = ch) {
				if (len == SH_CAPTURE_MAX) {
					sh_eprintf(c, "http: more than %d bytes in, use a file\n", SH_CAPTURE_MAX);
					goto out;
				}
			}
			in = NULL;
		}
	}
	if (h_request(&h, put ? "PUT" : "POST", argv[i], type, len, hdrs, nh))
		goto out;
	if (!in && h_send(&h, data, len))
		goto out;
	for (n = 0; in && n < len; n += k) {
		for (k = 0; k < (int)sizeof(buf) && n + k < len && (ch = sh_io_getc(in, -1)) >= 0; k++)
			buf[k] = ch;
		if (!k || h_send(&h, buf, k))
			goto out;
		if (sh_break(c)) {
			r = 130;
			goto out;
		}
	}
	r = h_finish(&h);
out:
	h_close(&h);
	if (data && data != argv[argc - 1])
		sh_free(data);
	return r;
}

/* http recv [-v] url [file | dir/]: without a name or with a directory,
 * the last part of the URL's path. The file is only written once the
 * server said yes. -v shows the progress, then the size and the time.
 */
static int h_recv(struct sh_ctx *c, int argc, char **argv)
{
	struct http h = { .c = c, .s = -1 };
	char name[SH_PATH_MAX];
	const char *url, *b, *e;
	struct sh_io *f;
	int nl = 0, r = 1;

	if (argc > 1 && !strcmp(argv[1], "-v")) {
		h.verbose = 1;
		argc--, argv++;
	}
	if (argc != 2 && argc != 3)
		return sh_usage(c, "http");
	url = argv[1];
	*name = 0;
	if (argc == 3)
		nl = sh_snprintf(name, sizeof(name), "%s", argv[2]);
	if (!nl || name[nl - 1] == '/') {
		for (e = url; *e && *e != '?'; e++)
			;
		for (b = e; b > url && b[-1] != '/'; b--)
			;
		if (b <= url + 7 || b == e || nl + (e - b) >= (int)sizeof(name)) {
			sh_eprintf(c, "http: no file name in the URL, give one\n");
			return 1;
		}
		memcpy(name + nl, b, e - b);
		name[nl + (e - b)] = 0;
	}
	h.t0 = port_ms();
	if (h_request(&h, "GET", url, NULL, -1, NULL, 0) || (r = h_reply(&h))) {
		h_close(&h);
		return r == -130 ? 130 : 1;
	}
	f = sh_file_open(c, name, "w");
	if (!f) {
		h_close(&h);
		sh_eprintf(c, "http: cannot create %s\n", name);
		return 1;
	}
	r = h_body(&h, -1, f);
	sh_io_unref(f);
	h_close(&h);
	return r;
}

/* http send url file: PUT */
static int h_sendf(struct sh_ctx *c, int argc, char **argv)
{
	struct http h = { .c = c, .s = -1 };
	char buf[256];
	struct sh_io *f;
	long len, n;
	int k, ch, r = 1;

	if (argc != 3)
		return sh_usage(c, "http");
	f = sh_file_open(c, argv[2], "r");
	if (!f || !f->ops->seek || (len = f->ops->seek(f, 0, SH_SEEK_END)) < 0 ||
	    f->ops->seek(f, 0, SH_SEEK_SET) != 0) {
		sh_eprintf(c, "%s: cannot open\n", argv[2]);
		if (f)
			sh_io_unref(f);
		return 1;
	}
	if (h_request(&h, "PUT", argv[1], "application/octet-stream", len, NULL, 0))
		goto out;
	for (n = 0; n < len; n += k) {
		for (k = 0; k < (int)sizeof(buf) && (ch = sh_io_getc(f, -1)) >= 0; k++)
			buf[k] = ch;
		if (!k || h_send(&h, buf, k))
			goto out;
		if (sh_break(c)) {
			r = 130;
			goto out;
		}
	}
	r = h_reply(&h);
	r = r == -130 ? 130 : r < 0 ? 1 : r;
out:
	h_close(&h);
	sh_io_unref(f);
	return r;
}

static const struct sh_cmd http_sub[] = {
	{ "get",  h_get,   "get [-H header] url - prints the body" },
	{ "post", h_post,  "post [-t type] [-H header] url [data] - data or the input as a form" },
	{ "put",  h_post,  "put [-t type] [-H header] url [data] - data or the input" },
	{ "recv", h_recv,  "recv [-v] url [file|dir/] - GET into a file, named after the URL by default" },
	{ "send", h_sendf, "send url file - PUT of a file" },
};

static int c_http(struct sh_ctx *c, int argc, char **argv)
{
	return sh_subcmd(c, argc, argv, http_sub, sizeof(http_sub) / sizeof(http_sub[0]));
}

/* ---- URL encoding ---- */

static int hexval(int ch)
{
	return ch >= '0' && ch <= '9' ? ch - '0' :
	       lower(ch) >= 'a' && lower(ch) <= 'f' ? lower(ch) - 'a' + 10 : -1;
}

/* the arguments joined by spaces, encoded or decoded ('+' is a space) */
static int c_urlenc(struct sh_ctx *c, int argc, char **argv)
{
	static const char hex[] = "0123456789ABCDEF";
	int dec = argv[0][3] == 'd', i;
	const unsigned char *p;
	char o[4];

	for (i = 1; i < argc; i++) {
		if (i > 1)
			sh_puts(c, dec ? " " : "%20");
		for (p = (const unsigned char *)argv[i]; *p; p++) {
			if (dec && *p == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
				o[0] = hexval(p[1]) << 4 | hexval(p[2]);
				sh_write(c, 1, o, 1);
				p += 2;
			} else if (dec) {
				sh_write(c, 1, *p == '+' ? " " : (const char *)p, 1);
			} else if ((*p >= '0' && *p <= '9') || (lower(*p) >= 'a' && lower(*p) <= 'z') ||
			           *p == '-' || *p == '_' || *p == '.' || *p == '~') {
				sh_write(c, 1, p, 1);
			} else {
				o[0] = '%';
				o[1] = hex[*p >> 4];
				o[2] = hex[*p & 15];
				sh_write(c, 1, o, 3);
			}
		}
	}
	sh_puts(c, "\n");
	return 0;
}

SH_CMD_TABLE(sh_http_cmds,
	{ "http",      c_http,   "http get|post|put|recv|send ... - HTTP requests, status in $HTTPSTS" },
	{ "urlencode", c_urlenc, "urlencode string... - encodes for a URL or a form (%XX)" },
	{ "urldecode", c_urlenc, "urldecode string... - decodes %XX and '+'" },
);

#endif
