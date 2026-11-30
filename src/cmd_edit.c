/*
 * esh - 'edit': a small line-numbered editor in the spirit of BASIC.
 *
 *   l [a[,b]]     list lines           <n>         edit line n in place
 *   <n> text      replace line n       i <n> [txt] insert before n
 *   a [text]      append               d <a>[,b]   delete lines
 *   /text         find                 w [file]    write
 *   run           execute the buffer   !cmd        run a shell command
 *   q / q!        quit                 h           help
 *
 * "i" and "a" without text read lines until a single ".".
 */
#include "sh_priv.h"

#if ESH_EDIT

struct ed {
	struct esh_ctx *c;
	char **ln;
	int n, cap, dirty;
	char name[64];
};

static int ed_insert(struct ed *e, int at, const char *s, int len)
{
	char **nl, *d;

	if (e->n >= ESH_EDIT_MAX_LINES) {
		esh_eprintf(e->c, "too many lines\n");
		return -1;
	}
	if (e->n == e->cap) {
		nl = esh_realloc(e->ln, (e->cap ? e->cap * 2 : 32) * sizeof(*nl));
		if (!nl)
			return -1;
		e->ln = nl;
		e->cap = e->cap ? e->cap * 2 : 32;
	}
	d = esh_strndup(s, len);
	if (!d)
		return -1;
	memmove(e->ln + at + 1, e->ln + at, (e->n - at) * sizeof(*e->ln));
	e->ln[at] = d;
	e->n++;
	e->dirty = 1;
	return 0;
}

static void ed_delete(struct ed *e, int a, int b)
{
	int i;

	for (i = a; i <= b; i++)
		esh_free(e->ln[i]);
	memmove(e->ln + a, e->ln + b + 1, (e->n - b - 1) * sizeof(*e->ln));
	e->n -= b - a + 1;
	e->dirty = 1;
}

static int ed_load(struct ed *e)
{
	struct esh_strbuf b = { NULL, 0, 0 };
	struct esh_io *io = esh_file_open(e->c, e->name, "r");
	int ch;

	if (!io) {
		esh_printf(e->c, "%s: new file\n", e->name);
		return 0;
	}
	do {
		ch = esh_io_getc(io, -1);
		if (ch == '\r')
			continue;
		if (ch == '\n' || (ch < 0 && b.len)) {
			if (ed_insert(e, e->n, esh_sb_str(&b), b.len))
				break;
			b.len = 0;
		} else if (ch >= 0)
			esh_sb_addc(&b, ch);
	} while (ch >= 0);
	esh_io_unref(io);
	esh_sb_free(&b);
	e->dirty = 0;
	esh_printf(e->c, "%s: %d lines\n", e->name, e->n);
	return 0;
}

static int ed_save(struct ed *e, const char *name)
{
	struct esh_io *io = esh_file_open(e->c, name, "w");
	int i, r = 0;

	if (!io) {
		esh_eprintf(e->c, "%s: cannot write\n", name);
		return -1;
	}
	for (i = 0; i < e->n && !r; i++) {
		int l = strlen(e->ln[i]);
		if (io->ops->write(io, e->ln[i], l) != l || io->ops->write(io, "\n", 1) != 1)
			r = -1;
	}
	esh_io_unref(io);
	if (r)
		esh_eprintf(e->c, "%s: write error\n", name);
	else {
		esh_printf(e->c, "%s: %d lines written\n", name, e->n);
		e->dirty = 0;
	}
	return r;
}

/* parses "a", "a,b", "a-b", "a," or "" (all); returns -1 on error */
static int ed_range(struct ed *e, const char *p, int *a, int *b)
{
	char *q;

	while (*p == ' ')
		p++;
	*a = 1;
	*b = e->n;
	if (!*p)
		return 0;
	*a = *b = strtol(p, &q, 10);
	if (q == p)
		return -1;
	p = q;
	if (*p == ',' || *p == '-') {
		p++;
		*b = *p ? strtol(p, &q, 10) : e->n;
		if (*p && q == p)
			return -1;
		if (*p)
			p = q;
	}
	while (*p == ' ')
		p++;
	if (*p || *a < 1 || *b < *a)
		return -1;
	if (*b > e->n)
		*b = e->n;
	return 0;
}

static void ed_list(struct ed *e, int a, int b)
{
	int i, shown = 0, ch;

	for (i = a; i <= b && i <= e->n; i++) {
		esh_printf(e->c, "%4d  %s\n", i, e->ln[i - 1]);
		if (++shown == 20 && i < b && (e->c->con->flags & ESH_STREAM_TTY)) {
			esh_con_write(e->c, "-- more --", 10);
			ch = esh_con_getc(e->c, -1);
			esh_con_write(e->c, "\r\x1b[K", 4);
			if (ch == 'q' || ch == 3 || ch < 0)
				break;
			shown = 0;
		}
	}
}

/* reads lines to insert at index <at> until "." */
static void ed_input(struct ed *e, int at, char *buf)
{
	char prompt[16];
	int n;

	for (;;) {
		esh_snprintf(prompt, sizeof(prompt), "%4d+ ", at + 1);
		n = esh_readline(e->c, prompt, buf, ESH_LINE_MAX, NULL);
		if (n < 0 || !strcmp(buf, "."))
			return;
		if (ed_insert(e, at++, buf, n))
			return;
	}
}

static void ed_run(struct ed *e)
{
	struct esh_strbuf b = { NULL, 0, 0 };
	int i;

	for (i = 0; i < e->n; i++) {
		esh_sb_adds(&b, e->ln[i]);
		esh_sb_addc(&b, '\n');
	}
	esh_run(e->c, esh_sb_str(&b), b.len);
	esh_sb_free(&b);
}

static void ed_help(struct ed *e)
{
	esh_puts(e->c,
		"l [a[,b]]    list            <n>          edit line n\n"
		"<n> text     replace line n  i <n> [text] insert before n\n"
		"a [text]     append          d <a>[,b]    delete\n"
		"/text        find            w [file]     write\n"
		"run          execute buffer  !cmd         shell command\n"
		"q, q!        quit            (i/a without text: end with '.')\n");
}

static int c_edit(struct esh_ctx *c, int argc, char **argv)
{
	struct ed e;
	char *buf, prompt[16], *p;
	int n, a, b, i;

	if (argc != 2)
		return esh_usage(c, argv[0]);
	memset(&e, 0, sizeof(e));
	e.c = c;
	esh_snprintf(e.name, sizeof(e.name), "%s", argv[1]);
	buf = esh_malloc(ESH_LINE_MAX);
	if (!buf)
		return 1;
	ed_load(&e);
	for (;;) {
		n = esh_readline(c, "* ", buf, ESH_LINE_MAX, NULL);
		if (n == -2)
			continue;
		if (n < 0)
			break;
		p = buf;
		while (*p == ' ')
			p++;
		if (!*p)
			continue;
		if (*p >= '0' && *p <= '9') {
			n = strtol(p, &p, 10);
			if (n < 1 || n > e.n + 1) {
				esh_eprintf(c, "no line %d\n", n);
				continue;
			}
			if (!*p) {
				if (n > e.n)
					continue;
				/* edit in place with the line editor */
				esh_snprintf(prompt, sizeof(prompt), "%4d  ", n);
				i = esh_readline(c, prompt, buf, ESH_LINE_MAX, e.ln[n - 1]);
				if (i < 0)
					continue;
				ed_delete(&e, n - 1, n - 1);
				ed_insert(&e, n - 1, buf, i);
				continue;
			}
			if (*p == ' ')
				p++;
			if (n <= e.n)
				ed_delete(&e, n - 1, n - 1);
			ed_insert(&e, n - 1, p, strlen(p));
			continue;
		}
		if (!strcmp(p, "q!"))
			break;
		if (!strcmp(p, "q")) {
			if (!e.dirty)
				break;
			esh_eprintf(c, "modified: use 'w' to save or 'q!' to quit\n");
			continue;
		}
		if (!strcmp(p, "run")) {
			ed_run(&e);
			continue;
		}
		if (*p == '!') {
			esh_run(c, p + 1, strlen(p + 1));
			continue;
		}
		if (*p == '/') {
			for (i = 0; i < e.n; i++)
				if (strstr(e.ln[i], p + 1))
					esh_printf(c, "%4d  %s\n", i + 1, e.ln[i]);
			continue;
		}
		switch (*p++) {
		case 'l':
			if (ed_range(&e, p, &a, &b))
				goto bad;
			ed_list(&e, a, b);
			continue;
		case 'd':
			if (ed_range(&e, p, &a, &b) || !*p || a > e.n)
				goto bad;
			ed_delete(&e, a - 1, b - 1);
			continue;
		case 'w':
			while (*p == ' ')
				p++;
			if (*p)
				esh_snprintf(e.name, sizeof(e.name), "%s", p);
			ed_save(&e, e.name);
			continue;
		case 'a':
			if (*p == ' ' && p[1])
				ed_insert(&e, e.n, p + 1, strlen(p + 1));
			else if (!*p)
				ed_input(&e, e.n, buf);
			else
				goto bad;
			continue;
		case 'i':
			n = strtol(p, &p, 10);
			if (n < 1 || n > e.n + 1)
				goto bad;
			if (*p == ' ' && p[1])
				ed_insert(&e, n - 1, p + 1, strlen(p + 1));
			else if (!*p)
				ed_input(&e, n - 1, buf);
			else
				goto bad;
			continue;
		case 'h': case '?':
			ed_help(&e);
			continue;
		}
	bad:
		esh_eprintf(c, "? (h for help)\n");
	}
	for (i = 0; i < e.n; i++)
		esh_free(e.ln[i]);
	esh_free(e.ln);
	esh_free(buf);
	return 0;
}

ESH_CMD_TABLE(esh_edit_cmds,
	{ "edit", c_edit, "edit file - line editor (h for help inside)" },
);

#endif
