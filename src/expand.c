/*
 * esh - word expansion: quotes, parameters, ${..} operators, $(..),
 * $((..)), field splitting and pathname globbing.
 */
#include "sh_priv.h"
#include "sh_port.h"

static const char *x_dollar(struct sh_ctx *c, const char *p, const char *e,
                            struct fields *f, int mode, int quoted);

/* a character of the field for globbing: quoted, it matches itself */
static void pat_add(struct fields *f, int ch, int quoted)
{
	if (quoted && ch && strchr("*?[]\\", ch))
		sb_addc(&f->pat, '\\');
	else if (!quoted && (ch == '*' || ch == '?'))
		f->wild = 1;
	else if (!quoted && ch == '[')
		f->wild |= 2;
	else if (!quoted && ch == ']' && (f->wild & 2))
		/* "[" alone, as in "[ -f x ]", lists no directory */
		f->wild = 1;
	sb_addc(&f->pat, ch);
}

static void addlit(struct fields *f, int ch, int mode)
{
	if (mode == X_PAT && ch && strchr("*?[]\\", ch))
		sb_addc(&f->b, '\\');
	sb_addc(&f->b, ch);
	if (mode == X_FIELDS)
		pat_add(f, ch, 1);
	f->open = 1;
}

struct glob {
	struct fields *f;
	const char *pat, *dir;          /* the last component, the rest */
	int dl, dot;                    /* dot: names starting with "." too */
};

/* a matching name, appended after the field */
static int glob_cb(void *arg, const char *name, long size)
{
	struct glob *g = arg;

	(void)size;
	if ((name[0] != '.' || g->dot) &&
	    pmatch(g->pat, g->pat + strlen(g->pat), name, name + strlen(name))) {
		sb_add(&g->f->b, g->dir, g->dl);
		sb_add(&g->f->b, name, strlen(name) + 1);
		g->f->n++;
	}
	return 0;
}

/* the field, an unquoted pattern, replaced by the names it matches in
 * name order: 0 if none, the field then being kept as it is. Only the
 * last component may hold wildcards: "*.esh", "dir/a*".
 */
static int glob(struct sh_ctx *c, struct fields *f)
{
	char dir[SH_PATH_MAX], path[SH_PATH_MAX];
	const char *pat = sb_str(&f->pat), *slash = strrchr(pat, '/'), *s;
	struct glob g = { f, pat, dir, 0, 0 };
	int n0 = f->n, end = f->b.len;

	if (slash) {
		/* the directory, unescaped; with a wildcard: no globbing */
		for (s = pat; s < slash; s++) {
			if (*s == '*' || *s == '?' || *s == '[')
				return 0;
			if (*s == '\\' && s + 1 < slash)
				s++;
			if (g.dl >= (int)sizeof(dir) - 1)
				return 0;
			dir[g.dl++] = *s;
		}
		dir[g.dl++] = '/';
		dir[g.dl] = 0;
		g.pat = slash + 1;
		/* "/" stays, "dir/" is listed as "dir" */
		dir[g.dl - 1] = g.dl > 1 ? 0 : '/';
		if (!sh_path(c, dir, path, sizeof(path)))
			return 0;
		dir[g.dl - 1] = '/';
	}
	g.dot = g.pat[0] == '.';
	if (port_fs_list(slash ? path : c->cwd, glob_cb, &g) < 0 || f->n == n0) {
		f->b.len = end;
		f->n = n0;
		return 0;
	}
	/* the names over the pattern */
	memmove(f->b.s + f->start, f->b.s + end, f->b.len - end);
	f->b.len -= end - f->start;
	return 1;
}

/* the end of a field, globbed if it holds an unquoted wildcard */
static void close_field(struct sh_ctx *c, struct fields *f)
{
	if (f->open && f->wild == 1 && glob(c, f))
		f->open = 0;
	else
		fields_close(f);
	f->pat.len = 0;
	f->wild = 0;
	f->start = f->b.len;
}

/* appends a value; unquoted values are split on IFS in X_FIELDS mode */
static void emit(struct sh_ctx *c, struct fields *f, const char *v, int n, int quoted, int mode)
{
	const char *ifs;
	int i;

	if (quoted || mode != X_FIELDS) {
		if (mode == X_PAT && quoted)
			for (i = 0; i < n; i++)
				addlit(f, v[i], mode);
		else
			sb_add(&f->b, v, n);
		for (i = 0; mode == X_FIELDS && i < n; i++)
			pat_add(f, v[i], 1);
		if (quoted || n)
			f->open = 1;
		return;
	}
	ifs = sh_getvar(c, "IFS");
	if (!ifs)
		ifs = " \t\n";
	for (i = 0; i < n; i++) {
		if (v[i] && strchr(ifs, v[i])) {
			close_field(c, f);
		} else {
			sb_addc(&f->b, v[i]);
			pat_add(f, v[i], 0);
			f->open = 1;
		}
	}
}

static void emits(struct sh_ctx *c, struct fields *f, const char *v, int quoted, int mode)
{
	emit(c, f, v, strlen(v), quoted, mode);
}

static const char *lookup(struct sh_ctx *c, const char *n, int len)
{
	int i;

	if (len == 1) {
		switch (*n) {
		case '?':
			sh_snprintf(c->num, sizeof(c->num), "%d", c->status);
			return c->num;
		case '#':
			sh_snprintf(c->num, sizeof(c->num), "%d", c->argc);
			return c->num;
		case '0':
			return c->arg0 ? c->arg0 : "esh";
		}
	}
	if (*n >= '0' && *n <= '9') {
		for (i = 0; len--; n++) {
			if (*n < '0' || *n > '9')
				return NULL;
			i = i * 10 + *n - '0';
		}
		return (i >= 1 && i <= c->argc) ? c->argv[i - 1] : NULL;
	}
	return sh_getvarn(c, n, len);
}

/* $@ and $* */
static void x_args(struct sh_ctx *c, struct fields *f, int mode, int quoted, int at)
{
	int i;

	for (i = 0; i < c->argc; i++) {
		if (i) {
			if (quoted && at && mode == X_FIELDS) {
				f->open = 1;
				close_field(c, f);
			} else
				emit(c, f, " ", 1, quoted, mode);
		}
		emits(c, f, c->argv[i], quoted, mode);
	}
}

char *expand_str(struct sh_ctx *c, const char *p, const char *e, int mode, int *len)
{
	struct fields f = { { NULL, 0, 0 }, 0, 0, { NULL, 0, 0 }, 0, 0 };

	expand(c, p, e, mode, &f);
	if (len)
		*len = f.b.len;
	return sb_take(&f.b);
}

static void x_arith(struct sh_ctx *c, const char *p, const char *e, struct fields *f, int mode, int quoted)
{
	char *s = expand_str(c, p, e, X_HD, NULL), buf[24];
	sh_int v = 0;

	if (!s)
		return;
	if (!c->err && sh_eval(c, s, &v)) {
		c->status = 1;
		c->err = SH_EFATAL;
	}
	sh_free(s);
	sh_snprintf(buf, sizeof(buf), "%ld", v);
	emits(c, f, buf, quoted, mode);
}

static void x_subst(struct sh_ctx *c, const char *p, const char *e, struct fields *f, int mode, int quoted)
{
	int len;
	char *s = sh_capture(c, p, e - p, &len);

	if (!s)
		return;
	while (len > 0 && s[len - 1] == '\n')
		len--;
	emit(c, f, s, len, quoted, mode);
	sh_free(s);
}

static void x_strip(struct sh_ctx *c, struct fields *f, const char *v, const char *pat,
                    int suffix, int longest, int mode, int quoted)
{
	int n = strlen(v), pl = strlen(pat), i;

	if (!suffix) {
		for (i = longest ? n : 0; longest ? i >= 0 : i <= n; i += longest ? -1 : 1) {
			if (pmatch(pat, pat + pl, v, v + i)) {
				emit(c, f, v + i, n - i, quoted, mode);
				return;
			}
		}
	} else {
		for (i = longest ? 0 : n; longest ? i <= n : i >= 0; i += longest ? 1 : -1) {
			if (pmatch(pat, pat + pl, v + i, v + n)) {
				emit(c, f, v, i, quoted, mode);
				return;
			}
		}
	}
	emit(c, f, v, n, quoted, mode);
}

static int x_evalpart(struct sh_ctx *c, const char *p, const char *e, sh_int *v)
{
	char *s = expand_str(c, p, e, X_HD, NULL);
	int r;

	if (!s)
		return -1;
	r = sh_eval(c, s, v);
	sh_free(s);
	if (r)
		c->err = SH_EFATAL;
	return r;
}

/* ${v:off} and ${v:off:len} */
static void x_substr(struct sh_ctx *c, struct fields *f, const char *v, const char *p,
                     const char *e, int mode, int quoted)
{
	const char *q;
	int n = strlen(v), depth = 0;
	sh_int off, len;

	for (q = p; q < e; q++) {
		if (*q == '(')
			depth++;
		else if (*q == ')')
			depth--;
		else if (*q == ':' && !depth)
			break;
	}
	if (x_evalpart(c, p, q, &off))
		return;
	if (off < 0)
		off += n;
	if (off < 0)
		off = 0;
	if (off > n)
		off = n;
	len = n - off;
	if (q < e) {
		if (x_evalpart(c, q + 1, e, &len))
			return;
		if (len < 0)
			len = n - off + len;
		if (len < 0)
			len = 0;
		if (off + len > n)
			len = n - off;
	}
	emit(c, f, v + off, len, quoted, mode);
}

/* ${...}: p,e delimit the text between the braces */
static void x_brace(struct sh_ctx *c, const char *p, const char *e, struct fields *f, int mode, int quoted)
{
	const char *n, *v;
	char *tmp = NULL, *w = NULL, op;
	struct sh_strbuf jb = { NULL, 0, 0 };
	int hash = 0, colon = 0, nl, set, i, longest;

	if (*p == '#' && e - p > 1) {
		hash = 1;
		p++;
	}
	n = p;
	if (p < e && is_name1(*p))
		while (p < e && is_namec(*p))
			p++;
	else if (p < e && *p >= '0' && *p <= '9')
		while (p < e && *p >= '0' && *p <= '9')
			p++;
	else if (p < e && strchr("?#@*", *p))
		p++;
	nl = p - n;
	if (!nl || (hash && p != e))
		goto bad;
	if (nl == 1 && (*n == '@' || *n == '*')) {
		for (i = 0; i < c->argc; i++) {
			if (i)
				sb_addc(&jb, ' ');
			sb_adds(&jb, c->argv[i]);
		}
		v = c->argc ? sb_str(&jb) : NULL;
	} else
		v = lookup(c, n, nl);
	if (hash) {
		sh_snprintf(c->num, sizeof(c->num), "%d", v ? (int)strlen(v) : 0);
		emits(c, f, c->num, quoted, mode);
		goto out;
	}
	if (p == e) {
		if (v)
			emits(c, f, v, quoted, mode);
		goto out;
	}
	/* the value may change while expanding words below: keep a copy */
	if (v && !(tmp = sh_strdup(v)))
		goto out;
	v = tmp;
	op = *p;
	if (op == ':') {
		if (p + 1 < e && strchr("-=+?", p[1])) {
			colon = 1;
			op = *++p;
		} else {
			x_substr(c, f, v ? v : "", p + 1, e, mode, quoted);
			goto out;
		}
	}
	p++;
	if (op == '#' || op == '%') {
		longest = p < e && *p == op;
		p += longest;
		w = expand_str(c, p, e, X_PAT, NULL);
		if (w)
			x_strip(c, f, v ? v : "", w, op == '%', longest, mode, quoted);
		goto out;
	}
	set = v && (!colon || *v);
	switch (op) {
	case '-':
	case '+':
		if (set == (op == '+')) {
			if (quoted) {
				w = expand_str(c, p, e, X_STR, &i);
				if (w)
					emit(c, f, w, i, 1, mode);
			} else
				expand(c, p, e, mode, f);
		} else if (op == '-')
			emits(c, f, v, quoted, mode);
		break;
	case '=':
		if (!set) {
			if (!is_name1(*n))
				goto bad;
			w = expand_str(c, p, e, X_STR, &i);
			if (w) {
				sh_setvarn(c, n, nl, w, i);
				emit(c, f, w, i, quoted, mode);
			}
		} else
			emits(c, f, v, quoted, mode);
		break;
	case '?':
		if (!set) {
			w = expand_str(c, p, e, X_STR, NULL);
			sh_eprintf(c, "%.*s: %s\n", nl, n, w && *w ? w : "parameter not set");
			c->err = SH_EFATAL;
		} else
			emits(c, f, v, quoted, mode);
		break;
	default:
		goto bad;
	}
	goto out;
bad:
	sh_eprintf(c, "bad substitution\n");
	c->err = SH_EFATAL;
out:
	sb_free(&jb);
	sh_free(tmp);
	sh_free(w);
}

static const char *x_dollar(struct sh_ctx *c, const char *p, const char *e,
                            struct fields *f, int mode, int quoted)
{
	const char *q, *v;

	p++;
	if (p >= e) {
		addlit(f, '$', mode);
		return p;
	}
	if (*p == '(') {
		q = scan_parens(p, e);
		if (!q)
			return e;
		if (p + 1 < e && p[1] == '(' && q - p >= 4 && q[-2] == ')')
			x_arith(c, p + 2, q - 2, f, mode, quoted);
		else
			x_subst(c, p + 1, q - 1, f, mode, quoted);
		return q;
	}
	if (*p == '{') {
		q = scan_dollar(p - 1, e);
		if (!q)
			return e;
		x_brace(c, p + 1, q - 1, f, mode, quoted);
		return q;
	}
	if (*p == '@' || *p == '*') {
		x_args(c, f, mode, quoted, *p == '@');
		return p + 1;
	}
	if (*p == '?' || *p == '#' || (*p >= '0' && *p <= '9')) {
		v = lookup(c, p, 1);
		if (v)
			emits(c, f, v, quoted, mode);
		return p + 1;
	}
	if (is_name1(*p)) {
		for (q = p; q < e && is_namec(*q); q++)
			;
		v = lookup(c, p, q - p);
		if (v)
			emits(c, f, v, quoted, mode);
		return q;
	}
	addlit(f, '$', mode);
	return p;
}

/* inside double quotes; p is after the opening quote */
static const char *x_dq(struct sh_ctx *c, const char *p, const char *e, struct fields *f, int mode)
{
	/* "$@" with no arguments yields no field at all */
	int open = !(e - p >= 3 && !memcmp(p, "$@\"", 3) && !c->argc);

	while (p < e && *p != '"' && !c->err) {
		if (*p == '\\' && p + 1 < e && strchr("$`\"\\\n", p[1])) {
			if (p[1] != '\n')
				addlit(f, p[1], mode);
			p += 2;
			continue;
		}
		if (*p == '$') {
			p = x_dollar(c, p, e, f, mode, 1);
			continue;
		}
		addlit(f, *p++, mode);
	}
	if (open)
		f->open = 1;
	return p < e ? p + 1 : p;
}

void expand(struct sh_ctx *c, const char *p, const char *e, int mode, struct fields *f)
{
	const char *q;

	if (++c->nest > SH_MAX_NEST || stack_low(c)) {
		sh_eprintf(c, "expansion too deep\n");
		c->err = SH_EFATAL;
	}
	while (p < e && !c->err) {
		if (mode == X_HD) {
			/* here-docs and arithmetic: only $ and \ are special */
			if (*p == '\\' && p + 1 < e && strchr("$`\\\n", p[1])) {
				if (p[1] != '\n')
					sb_addc(&f->b, p[1]);
				p += 2;
			} else if (*p == '$')
				p = x_dollar(c, p, e, f, mode, 1);
			else
				sb_addc(&f->b, *p++);
			continue;
		}
		switch (*p) {
		case '\\':
			if (++p < e) {
				if (*p != '\n')
					addlit(f, *p, mode);
				p++;
			}
			continue;
		case '\'':
			q = memchr(p + 1, '\'', e - p - 1);
			if (!q)
				q = e;
			f->open = 1;
			for (p++; p < q; p++)
				addlit(f, *p, mode);
			p = q < e ? q + 1 : e;
			continue;
		case '"':
			p = x_dq(c, p + 1, e, f, mode);
			continue;
		case '$':
			p = x_dollar(c, p, e, f, mode, 0);
			continue;
		}
		if (mode == X_FIELDS)
			pat_add(f, *p, 0);
		sb_addc(&f->b, *p++);
		f->open = 1;
	}
	c->nest--;
}

void expand_word(struct sh_ctx *c, const char *p, const char *e, struct fields *f)
{
	expand(c, p, e, X_FIELDS, f);
	close_field(c, f);
}
