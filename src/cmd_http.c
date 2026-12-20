/*
 * esh - HTTP client and URL encoding:
 *
 *   http get url                     the body on the output
 *   http post|put url [data]         data, or the input, as the body
 *   http recv [-v] url [file | dir/] GET into a file, named after the URL
 *   http send url file               PUT of a file
 *   urlencode string..., urldecode string...
 *   ota [-v] [url]                   the next firmware, from a GET
 *
 * Requests are HTTP/1.0 in close mode, with a Host header and a
 * Content-Length for bodies; the reply ends at its Content-Length or when
 * the server closes. $HTTPSTS receives the status. A status other than 2xx
 * gives status 1, as do connection failures and 10 seconds without data;
 * ^C stops waiting (status 130). Only plain "http://" works, no HTTPS.
 */
#include "espux_proc.h"
#include "sh_priv.h"
#include "espux_url.h"
#include "espux_http.h"

#if ESH_NET

#define HTTP_IDLE_MS 10000
#define HTTP_HDRS    4                  /* -H at most */

struct http {
	struct ux_http u;               /* espux's client (lib/http.c) */
	struct esh_ctx *c;
	int verbose;                    /* recv -v: the bytes so far */
	int line;                       /* their line not ended yet */
	unsigned long shown;            /* the second they were last shown */
	long got;                       /* the body's bytes so far, -1 before */
	int wsaid;                      /* the body's writer told why it failed */
	unsigned long t0;
};

static int hc_break(void *a);

/* espux's codes for a time out or a ^C */
static int hc_ux(int r)
{
	return r == ESH_TIMEOUT ? UX_ETIMEOUT : r == ESH_BREAK ? UX_EINTR : r;
}

/* given up after the same idle time as the answers, or at ^C: a host
 * which does not answer would otherwise block for a minute or more
 */
static int hc_connect(void *a, const char *host, int port)
{
	return hc_ux(esh_port_tcp_connect(host, port, HTTP_IDLE_MS, hc_break, a));
}

static void h_progress(struct http *h, long n, const char *what, int end);

static int hc_recv(void *a, int s, void *buf, int len, int ms)
{
	struct http *h = a;
	int n = esh_port_sock_recv(s, buf, len, ms);

	/* at each wakeup, data or not (every 100 ms at most): the body's
	 * count shown once a second, the time going on when the bytes stop
	 */
	if (h->verbose && h->got >= 0)
		h_progress(h, h->got, "received", 0);
	return n == ESH_TIMEOUT ? UX_ETIMEOUT : n;
}

static int hc_send(void *a, int s, const void *buf, int len)
{
	return hc_ux(esh_port_sock_send(s, buf, len, HTTP_IDLE_MS, hc_break, a));
}

static void hc_close(void *a, int s)
{
	(void)a;
	esh_port_sock_close(s);
}

static int hc_break(void *a)
{
	return esh_break(((struct http *)a)->c);
}

static void h_init(struct http *h, struct esh_ctx *c)
{
	static char agent[40];

	memset(h, 0, sizeof(*h));
	ux_http_init(&h->u);
	h->c = c;
	h->u.connect = hc_connect;
	h->u.recv = hc_recv;
	h->u.send = hc_send;
	h->u.close = hc_close;
	h->u.brk = hc_break;
	h->u.arg = h;
	h->got = -1;
	h->u.idle_ms = HTTP_IDLE_MS;
	esh_snprintf(agent, sizeof(agent), "esh%s%s", esh_version ? "/" : "",
	            esh_version ? esh_version : "");
	h->u.agent = agent;
}

static void h_close(struct http *h)
{
	ux_http_close(&h->u);
}

/* a failure of the client told, as the command's status: 130 on ^C */
static int h_err(struct http *h, int e, const char *url)
{
	const char *p, *q;

	switch (e) {
	case UX_EINTR:
		return 130;
	case UX_ENOTSUP:
		esh_eprintf(h->c, "http: no HTTPS, only http:// URLs\n");
		break;
	case UX_EINVAL:
		esh_eprintf(h->c, "http: bad URL: %s\n", url);
		break;
	case UX_E2BIG:
		esh_eprintf(h->c, "http: request too long\n");
		break;
	case UX_ENOENT:
		/* the host of the URL */
		for (p = q = url + 7; *q && *q != '/' && *q != ':' && *q != '?'; q++)
			;
		esh_eprintf(h->c, "http: cannot connect to %.*s\n", (int)(q - p), p);
		break;
	case UX_ETIMEOUT:
		esh_eprintf(h->c, "http: no answer from the server\n");
		break;
	default:
		esh_eprintf(h->c, "http: the connection was lost\n");
	}
	return 1;
}

static int h_send(struct http *h, const void *buf, int len)
{
	ux_err_t e = ux_http_send(&h->u, buf, len);

	return e ? h_err(h, e, NULL) : 0;
}

static int h_request(struct http *h, const char *method, const char *url, const char *type,
                     long blen, char **hdrs, int nhdrs)
{
	int e;

	esh_setvar_int(h->c, "HTTPSTS", 0);
	e = ux_http_request(&h->u, method, url, type, blen, (const char *const *)hdrs, nhdrs);
	return e ? h_err(h, e, url) : 0;
}

/* the status line and the headers: 0 if the status is 2xx, 1 if not
 * (reported) or on errors, 130 on ^C
 */
static int h_reply(struct http *h)
{
	int e = ux_http_reply(&h->u);

	if (e == UX_EIO) {
		esh_eprintf(h->c, "http: not an HTTP answer\n");
		return 1;
	}
	if (e)
		return h_err(h, e, NULL);
	esh_setvar_int(h->c, "HTTPSTS", h->u.status);
	if (h->u.status < 200 || h->u.status > 299) {
		esh_eprintf(h->c, "http: %d %s\n", h->u.status, h->u.reason);
		return 1;
	}
	return 0;
}

/* the body, to fd or to the file f: 0, or 1 on errors (130 on ^C). It
 * goes through a buffer of ESH_XFER_BUF bytes, else 4 kB, as the memory
 * allows, filled before being written: few large writes, whole sectors on
 * FAT, are much faster on SD cards than many small ones.
 */

/* recv -v, after n bytes ("received" or "read"): the count and the time,
 * once per second, the cursor back at the start of the line so that the
 * next count or an error overwrites it, or the line ended once over (end)
 */
static void h_progress(struct http *h, long n, const char *what, int end)
{
	unsigned long s = (esh_port_ms() - h->t0 + 500) / 1000;

	if (!end && s == h->shown)
		return;
	h->shown = s;
	esh_printf(h->c, "%ld bytes %s in %lu s%c", n, what, s, end ? '\n' : '\r');
	h->line = !end;
}

/* before an error: the count reached stays, on a line of its own */
static void h_endline(struct http *h)
{
	if (h->line)
		esh_write(h->c, 1, "\n", 1);
	h->line = 0;
}

static int h_body(struct http *h, int fd, struct esh_io *f)
{
	char small[256], *buf;
	int size = ESH_XFER_BUF, len = 0, r = 0, w;
	long n = 0;

	buf = esh_malloc_xfer(size);
	if (!buf && size > 4096)
		buf = esh_malloc_xfer(size = 4096);
	if (!buf) {
		buf = small;
		size = sizeof(small);
	}
	/* what is to come, when the server said */
	if (h->verbose && h->u.clen >= 0)
		esh_printf(h->c, "%ld bytes to receive\n", h->u.clen);
	h->got = 0;
	for (;;) {
		if (len < size) {
			r = ux_http_read(&h->u, buf + len, size - len);
			if (r > 0) {
				len += r;
				/* shown by hc_recv() as time goes */
				h->got = n + len;
				continue;
			}
		}
		/* the buffer is full, or the body is over (r <= 0) */
		if (len) {
			w = f ? f->ops->write(f, buf, len) : esh_write(h->c, fd, buf, len);
			if (w != len) {
				h_endline(h);
				if (!h->wsaid)
					esh_eprintf(h->c, "http: cannot write the body\n");
				r = -1000;
				break;
			}
			n += len;
			len = 0;
		}
		if (r <= 0)
			break;
	}
	if (buf != small)
		esh_free(buf);
	if (r < 0)
		h_endline(h);
	if (r == UX_EIO) {
		esh_eprintf(h->c, "http: the answer is truncated\n");
		return 1;
	}
	if (r == -1000)
		return 1;
	if (r < 0)
		return h_err(h, r, NULL);
	if (h->verbose)
		h_progress(h, n, "received", 1);
	return 0;
}

/* the reply, then its body to the output: the command's status */
static int h_finish(struct http *h)
{
	int r = h_reply(h);

	if (!r)
		r = h_body(h, 1, NULL);
	h_close(h);
	return r;
}

/* options -t type (spec "t:H:") and -H header before the URL: the index
 * of the URL, -1 on error
 */
static int h_opts(struct esh_ctx *c, int argc, char **argv, const char *spec,
                  const char **type, char **hdrs, int *nhdrs)
{
	struct esh_getopt g = ESH_GETOPT_INIT;
	int o;

	*nhdrs = 0;
	while ((o = esh_getopt(c, &g, argc, argv, spec)) != -1) {
		if (o == 't')
			*type = g.arg;
		else if (o == 'H' && *nhdrs < HTTP_HDRS)
			hdrs[(*nhdrs)++] = (char *)g.arg;
		else
			return -1;
	}
	return g.ind < argc ? g.ind : -1;
}

static int h_get(struct esh_ctx *c, int argc, char **argv)
{
	struct http h;
	const char *type = NULL;
	char *hdrs[HTTP_HDRS];
	int n, i = h_opts(c, argc, argv, "H:", &type, hdrs, &n);

	h_init(&h, c);
	if (i < 0 || i + 1 != argc)
		return esh_usage(c, "http");
	if (h_request(&h, "GET", argv[i], NULL, -1, hdrs, n)) {
		h_close(&h);
		return 1;
	}
	return h_finish(&h);
}

/* the body of POST or PUT: the argument, the input file streamed, or
 * any other input (a pipe...) collected first
 */
static int h_post(struct esh_ctx *c, int argc, char **argv)
{
	struct http h;
	int put = argv[0][1] == 'u';
	const char *type = put ? "application/octet-stream" : "application/x-www-form-urlencoded";
	char *hdrs[HTTP_HDRS], *data = NULL, buf[256];
	struct esh_io *in = NULL;
	long len, cur, n;
	int nh, i = h_opts(c, argc, argv, "t:H:", &type, hdrs, &nh), r = 1, k, ch;

	h_init(&h, c);
	if (i < 0 || argc - i > 2)
		return esh_usage(c, "http");
	if (argc - i == 2) {
		data = argv[i + 1];
		len = strlen(data);
	} else {
		in = esh_get_io(c, 0);
		if (!in || esh_fd_is_console(c, 0)) {
			esh_eprintf(c, "http: give the data, or redirect the input\n");
			return 1;
		}
		if (in->ops->seek && (cur = in->ops->seek(in, 0, ESH_SEEK_CUR)) >= 0 &&
		    (len = in->ops->seek(in, 0, ESH_SEEK_END)) >= cur &&
		    in->ops->seek(in, cur, ESH_SEEK_SET) == cur) {
			len -= cur;
		} else {
			data = esh_malloc(ESH_CAPTURE_MAX);
			if (!data)
				return 1;
			for (len = 0; (ch = esh_io_getc(in, -1)) >= 0; data[len++] = ch) {
				if (len == ESH_CAPTURE_MAX) {
					esh_eprintf(c, "http: more than %d bytes in, use a file\n", ESH_CAPTURE_MAX);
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
		for (k = 0; k < (int)sizeof(buf) && n + k < len && (ch = esh_io_getc(in, -1)) >= 0; k++)
			buf[k] = ch;
		if (!k || h_send(&h, buf, k))
			goto out;
		if (esh_break(c)) {
			r = 130;
			goto out;
		}
	}
	r = h_finish(&h);
out:
	h_close(&h);
	if (data && data != argv[argc - 1])
		esh_free(data);
	return r;
}

/* http recv [-v] url [file | dir/]: without a name or with a directory,
 * the last part of the URL's path. The file is only written once the
 * server said yes. -v shows the progress, then the size and the time.
 */
static int h_recv(struct esh_ctx *c, int argc, char **argv)
{
	struct http h;
	char name[ESH_PATH_MAX];
	const char *url, *b, *e;
	struct esh_io *f;
	struct esh_getopt g = ESH_GETOPT_INIT;
	int nl = 0, r = 1, o;

	h_init(&h, c);
	while ((o = esh_getopt(c, &g, argc, argv, "v")) != -1) {
		if (o == '?')
			return esh_usage(c, "http");
		h.verbose = 1;
	}
	argc -= g.ind - 1, argv += g.ind - 1;
	if (argc != 2 && argc != 3)
		return esh_usage(c, "http");
	url = argv[1];
	*name = 0;
	if (argc == 3)
		nl = esh_snprintf(name, sizeof(name), "%s", argv[2]);
	if (!nl || name[nl - 1] == '/') {
		for (e = url; *e && *e != '?'; e++)
			;
		for (b = e; b > url && b[-1] != '/'; b--)
			;
		if (b <= url + 7 || b == e || nl + (e - b) >= (int)sizeof(name)) {
			esh_eprintf(c, "http: no file name in the URL, give one\n");
			return 1;
		}
		memcpy(name + nl, b, e - b);
		name[nl + (e - b)] = 0;
	}
	h.t0 = esh_port_ms();
	if ((r = h_request(&h, "GET", url, NULL, -1, NULL, 0)) || (r = h_reply(&h))) {
		h_close(&h);
		return r;
	}
	f = esh_file_open(c, name, "w");
	if (!f) {
		h_close(&h);
		esh_eprintf(c, "http: cannot create %s\n", name);
		return 1;
	}
	r = h_body(&h, -1, f);
	esh_io_unref(f);
	h_close(&h);
	return r;
}

/* http send url file: PUT */
static int h_sendf(struct esh_ctx *c, int argc, char **argv)
{
	struct http h;
	char buf[256];
	struct esh_io *f;
	long len, n;
	int k, ch, r = 1;

	h_init(&h, c);
	if (argc != 3)
		return esh_usage(c, "http");
	f = esh_file_open(c, argv[2], "r");
	if (!f || !f->ops->seek || (len = f->ops->seek(f, 0, ESH_SEEK_END)) < 0 ||
	    f->ops->seek(f, 0, ESH_SEEK_SET) != 0) {
		esh_eprintf(c, "%s: cannot open\n", argv[2]);
		if (f)
			esh_io_unref(f);
		return 1;
	}
	if (h_request(&h, "PUT", argv[1], "application/octet-stream", len, NULL, 0))
		goto out;
	for (n = 0; n < len; n += k) {
		for (k = 0; k < (int)sizeof(buf) && (ch = esh_io_getc(f, -1)) >= 0; k++)
			buf[k] = ch;
		if (!k || h_send(&h, buf, k))
			goto out;
		if (esh_break(c)) {
			r = 130;
			goto out;
		}
	}
	r = h_reply(&h);
out:
	h_close(&h);
	esh_io_unref(f);
	return r;
}

static const struct esh_subcmd http_sub[] = {
	{ "get",  h_get,   "get [-H header] url - prints the body" },
	{ "post", h_post,  "post [-t type] [-H header] url [data] - data or the input as a form" },
	{ "put",  h_post,  "put [-t type] [-H header] url [data] - data or the input" },
	{ "recv", h_recv,  "recv [-v] url [file|dir/] - GET into a file, named after the URL by default" },
	{ "send", h_sendf, "send url file - PUT of a file" },
};

static int c_http(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

#if ESH_OTA
/* ---- firmware updates ---- */

/* the body goes to the port's slot as to a file */
struct ota_io {
	struct esh_io io;
	struct http *h;
	void *ota;
};

static int ota_write(struct esh_io *io, const char *buf, int len)
{
	struct ota_io *o = (struct ota_io *)io;
	const char *why = "cannot write the firmware";

	if (!esh_port_ota_write(o->ota, buf, len, &why))
		return len;
	h_endline(o->h);
	esh_eprintf(o->h->c, "ota: %s\n", why);
	o->h->wsaid = 1;
	return -1;
}

static const struct esh_io_ops ota_ops = { NULL, ota_write, NULL, NULL };

/* the image from the file name (an SD card's...) into o, as from the
 * network: 0, else 1 (told), 130 on ^C
 */
static int ota_file(struct http *h, struct ota_io *o, const char *name)
{
	struct esh_ctx *c = h->c;
	char path[ESH_PATH_MAX], small[256], *buf;
	const char *why = "cannot write the firmware";
	int size = 4096, n, r = 0;
	long done = 0;
	void *f;

	if (!esh_path(c, name, path, sizeof(path)) || esh_port_fs_stat(path, &h->u.clen) ||
	    !(f = esh_port_fs_open(path, "r"))) {
		esh_eprintf(c, "ota: %s: cannot open\n", name);
		return 1;
	}
	o->ota = esh_port_ota_begin(h->u.clen, &why);
	if (!o->ota) {
		esh_port_fs_close(f);
		esh_eprintf(c, "ota: %s\n", why);
		return 1;
	}
	buf = esh_malloc_xfer(size);
	if (!buf) {
		buf = small;
		size = sizeof(small);
	}
	if (h->verbose)
		esh_printf(c, "%ld bytes to read\n", h->u.clen);
	while ((n = esh_port_fs_read(f, buf, size)) > 0) {
		if (esh_break(c)) {
			r = 130;
			break;
		}
		if (ota_write(&o->io, buf, n) != n) {
			r = 1;
			break;
		}
		done += n;
		if (h->verbose)
			h_progress(h, done, "read", 0);
	}
	if (n < 0 || r)
		h_endline(h);
	if (n < 0) {
		esh_eprintf(c, "ota: %s: cannot read\n", name);
		r = 1;
	}
	if (buf != small)
		esh_free(buf);
	esh_port_fs_close(f);
	if (h->verbose && !r)
		h_progress(h, done, "read", 1);
	return r;
}

/* ota [-v] url|file: the firmware which the next start runs, from a GET
 * as "http recv" does, or from a file (no "://" in it); without either,
 * where the firmware runs and updates go. Nothing changes for the next
 * start unless the whole image came and passed the port's checks.
 */
static int c_ota(struct esh_ctx *c, int argc, char **argv)
{
	struct http h;
	struct ota_io o;
	struct esh_getopt g = ESH_GETOPT_INIT;
	const char *why = "cannot write the firmware";
	char info[128];
	int r, e, opt;

	h_init(&h, c);
	while ((opt = esh_getopt(c, &g, argc, argv, "v")) != -1) {
		if (opt == '?')
			return esh_usage(c, argv[0]);
		h.verbose = 1;
	}
	argc -= g.ind - 1, argv += g.ind - 1;
	if (argc > 2)
		return esh_usage(c, argv[0]);
	if (argc == 1) {
		r = esh_port_ota_info(info, sizeof(info));
		if (r)
			esh_eprintf(c, "ota: %s\n", info);
		else
			esh_printf(c, "%s\n", info);
		return !!r;
	}
	h.t0 = esh_port_ms();
	memset(&o, 0, sizeof(o));
	o.io.ops = &ota_ops;
	o.h = &h;
	if (!strstr(argv[1], "://")) {
		r = ota_file(&h, &o, argv[1]);
		if (!o.ota)
			return r;
		goto end;
	}
	if ((r = h_request(&h, "GET", argv[1], NULL, -1, NULL, 0)) || (r = h_reply(&h))) {
		h_close(&h);
		return r;
	}
	o.ota = esh_port_ota_begin(h.u.clen, &why);
	if (!o.ota) {
		h_close(&h);
		esh_eprintf(c, "ota: %s\n", why);
		return 1;
	}
	r = h_body(&h, -1, &o.io);
	h_close(&h);
end:
	e = esh_port_ota_end(o.ota, !r, &why);
	if (r)
		return r;
	if (e) {
		esh_eprintf(c, "ota: %s\n", why);
		return 1;
	}
	esh_printf(c, "ota: the new firmware starts at the next reboot\n");
	return 0;
}

ESH_CMD_TABLE(esh_ota_cmds,
	{ "ota", c_ota, "ota [-v] [url|file] - the firmware for the next start, from a GET "
	                "or a file (-v: progress); alone, where it runs and updates go" },
);
#endif

/* ---- URL encoding (espux's lib/url.c) ---- */

/* the arguments joined by spaces, encoded or decoded ('+' is a space),
 * in pieces which never split a %XX
 */
static int c_urlenc(struct esh_ctx *c, int argc, char **argv)
{
	int dec = argv[0][3] == 'd', i, len, n;
	const char *p;
	char o[3 * 64];

	for (i = 1; i < argc; i++) {
		if (i > 1)
			esh_puts(c, dec ? " " : "%20");
		for (p = argv[i]; *p; p += n) {
			len = strlen(p);
			n = len > 64 ? 64 : len;
			if (dec && n < len && (p[n - 1] == '%' || p[n - 2] == '%'))
				n -= p[n - 1] == '%' ? 1 : 2;
			esh_write(c, 1, o, dec ? ux_url_dec(o, p, n) : ux_url_enc(o, sizeof(o), p, n));
		}
	}
	esh_puts(c, "\n");
	return 0;
}

/* ---- file server (espux's lib/httpd.c) ---- */

#define HTTPD_STACK 6144

static int hd_recv(void *a, int s, void *buf, int len, int ms)
{
	int r = esh_port_sock_recv(s, buf, len, ms);

	(void)a;
	return r == ESH_TIMEOUT ? -1 : r;
}

static int hd_send(void *a, int s, const void *buf, int len)
{
	(void)a;
	return esh_port_sock_send(s, buf, len, -1, NULL, NULL);
}

static void *hd_open(void *a, const char *path, long *size)
{
	(void)a;
	return esh_port_fs_stat(path, size) == 0 ? esh_port_fs_open(path, "r") : NULL;
}

static int hd_read(void *a, void *f, void *buf, int len)
{
	(void)a;
	return esh_port_fs_read(f, buf, len);
}

static void hd_close(void *a, void *f)
{
	(void)a;
	esh_port_fs_close(f);
}

struct httpd {
	int lsock;
	volatile int stop;
	char root[ESH_PATH_MAX];
	/* -e: the command making the pages, run in the shell c (in the
	 * background, a shell of its own, destroyed at the end)
	 */
	struct esh_ctx *c;
	const char *cmd;
	char *body;             /* its output, kept for ux_httpd_serve() */
	char cmdbuf[1];         /* the command's text, kept here */
};

/* -e: every request runs the command with $HTTP_PATH (decoded) and
 * $HTTP_QUERY (as sent), whose output is the page; it may set
 * $HTTP_TYPE (text/plain) and $HTTP_STATUS (200, 500 if it failed).
 * Nothing of the request is parsed as shell, only given in variables.
 */
static const char *hd_page(void *a, const char *path, const char *query, int *status,
                           const char **type, int *len)
{
	static const char nomem[] = "out of memory\n";
	struct httpd *d = a;
	const char *v;
	esh_int st;

	esh_setvar(d->c, "HTTP_PATH", path);
	esh_setvar(d->c, "HTTP_QUERY", query);
	esh_unsetvar(d->c, "HTTP_TYPE");
	esh_unsetvar(d->c, "HTTP_STATUS");
	d->body = esh_capture(d->c, d->cmd, strlen(d->cmd), len);
	if (!d->body) {
		*status = 500;
		*len = sizeof(nomem) - 1;
		return nomem;
	}
	if (esh_status(d->c))
		*status = 500;
	v = esh_getvar(d->c, "HTTP_STATUS");
	if (v && *v && !esh_eval(d->c, v, &st) && st >= 100 && st <= 599)
		*status = st;
	v = esh_getvar(d->c, "HTTP_TYPE");
	if (v && *v)
		*type = v;
	return d->body;
}

/* the one in the background: on the boards its task, which stops when
 * told; on Unix a forked process, stopped by a signal
 */
#ifdef UX_BOARD
static struct httpd *bg;

static int bg_runs(void)
{
	return bg != NULL;
}

static void bg_stop(void)
{
	bg->stop = 1;
}
#else
static long bg_id;

static int bg_runs(void)
{
	return bg_id > 0 && ux_proc_kill(bg_id, 0) == UX_OK;
}

static void bg_stop(void)
{
	ux_proc_kill(bg_id, UX_SIGTERM);
	bg_id = 0;
}
#endif

/* serves until stop is set or ^C on c (when given); each request is
 * logged on c if log
 */
static void httpd_loop(struct httpd *d, struct esh_ctx *c, int log)
{
	struct ux_httpd h = { hd_recv, hd_send, hd_open, hd_read, hd_close, d, d->root,
	                      d->cmd ? hd_page : NULL };
	char peer[48], req[64];
	int s, st;

	while (!d->stop && !(c && esh_break(c))) {
		s = esh_port_tcp_accept(d->lsock, 200, peer, sizeof(peer));
		if (s == ESH_TIMEOUT)
			continue;
		if (s < 0)
			break;
		st = ux_httpd_serve(&h, s, req, sizeof(req));
		esh_port_sock_close(s);
		esh_free(d->body);
		d->body = NULL;
		if (c && log)
			esh_printf(c, "%s %s %d\n", peer, req, st);
	}
	esh_port_sock_close(d->lsock);
}

static int httpd_task(void *arg)
{
	struct httpd *d = arg;

	httpd_loop(d, NULL, 0);
#ifdef UX_BOARD
	if (bg == d)
		bg = NULL;
#endif
	if (d->cmd)
		esh_destroy(d->c);
	esh_free(d);
	return 0;
}

/* httpd [-b] [-q] [-p port] [-e cmd] [dir]: serves the files of dir (the
 * current directory) over HTTP, or the output of cmd (in this shell, or
 * in the background in a shell of its own given the variables and
 * functions of this one), until ^C, or in the background (-b); httpd -k
 * stops the one in the background. Connections are served one after the
 * other, each given 5 s for its request, a few waiting (2 on the ESP).
 */
static int c_httpd(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_getopt g = ESH_GETOPT_INIT;
	int i, port = 80, back = 0, quiet = 0, o;
	const char *dir = ".", *cmd = NULL;
	struct httpd *d;
	long size, id;
	esh_int v;

	while ((o = esh_getopt(c, &g, argc, argv, "bqke:p:")) != -1) {
		switch (o) {
		case 'b':
			back = 1;
			break;
		case 'q':
			quiet = 1;
			break;
		case 'k':
			if (!bg_runs()) {
				esh_eprintf(c, "httpd: none in the background\n");
				return 1;
			}
			bg_stop();
			return 0;
		case 'e':
			cmd = g.arg;
			break;
		case 'p':
			if (esh_arg_int(c, g.arg, &v) || v < 1 || v > 65535)
				return esh_usage(c, argv[0]);
			port = v;
			break;
		default:
			return esh_usage(c, argv[0]);
		}
	}
	i = g.ind;
	if (i < argc)
		dir = argv[i++];
	if (i < argc)
		return esh_usage(c, argv[0]);
	if (back && bg_runs()) {
		esh_eprintf(c, "httpd: one already runs in the background (httpd -k stops it)\n");
		return 1;
	}
	d = esh_malloc(sizeof(*d) + (cmd ? strlen(cmd) : 0));
	if (!d)
		return 1;
	d->stop = 0;
	d->c = c;
	d->cmd = cmd ? strcpy(d->cmdbuf, cmd) : NULL;
	d->body = NULL;
	if (!esh_path(c, dir, d->root, sizeof(d->root)) || esh_port_fs_stat(d->root, &size) != 1) {
		esh_eprintf(c, "httpd: not a directory: %s\n", dir);
		esh_free(d);
		return 1;
	}
	d->lsock = esh_port_tcp_listen(port);
	if (d->lsock < 0) {
		esh_eprintf(c, "httpd: cannot listen on port %d\n", port);
		esh_free(d);
		return 1;
	}
	if (back) {
		/* the command runs in a shell of the background, which a
		 * shell task's stack allows
		 */
		if (cmd && (!(d->c = esh_port_bg_shell(NULL)) || esh_copy_env(d->c, c))) {
			esh_destroy(d->c);
			esh_port_sock_close(d->lsock);
			esh_free(d);
			esh_eprintf(c, "httpd: no background shell here\n");
			return 1;
		}
#ifdef UX_BOARD
		bg = d;
#endif
		id = esh_port_spawn("httpd", httpd_task, d, cmd ? 0 : HTTPD_STACK);
#ifdef UX_BOARD
		if (id >= 0)
			return 0;
		bg = NULL;
#else
		/* the process serves with a copy of all this */
		if (id >= 0)
			bg_id = id;
#endif
		if (cmd)
			esh_destroy(d->c);
		esh_port_sock_close(d->lsock);
		esh_free(d);
		if (id >= 0)
			return 0;
		esh_eprintf(c, "httpd: no background here\n");
		return 1;
	}
	if (!quiet)
		esh_printf(c, "serving %s on port %d, ^C stops\n", cmd ? cmd : d->root, port);
	httpd_loop(d, c, !quiet);
	esh_free(d);
	return 0;
}

ESH_CMD_TABLE(esh_http_cmds,
	{ "http",      c_http,   "http get|post|put|recv|send ... - HTTP requests, status in $HTTPSTS", ESH_SUB(http_sub) },
	{ "urlencode", c_urlenc, "urlencode string... - encodes for a URL or a form (%XX)" },
	{ "urldecode", c_urlenc, "urldecode string... - decodes %XX and '+'" },
	{ "httpd",     c_httpd,  "httpd [-b] [-q] [-p port] [-e cmd] [dir] | -k - serves files over "
	                         "HTTP, or the output of cmd (-e: $HTTP_PATH, $HTTP_QUERY in, "
	                         "$HTTP_TYPE, $HTTP_STATUS out)" },
);

#endif
