/*
 * esh - string buffers, pattern matching and small helpers.
 */
#include "sh_priv.h"

static int sb_grow(struct esh_strbuf *b, int need)
{
	int cap;
	char *s;

	if (b->len + need + 1 <= b->cap)
		return 0;
	cap = b->cap ? b->cap : 32;
	while (cap < b->len + need + 1)
		cap *= 2;
	s = esh_realloc(b->s, cap);
	if (!s)
		return -1;
	b->s = s;
	b->cap = cap;
	return 0;
}

/* room for exactly need more bytes (and the NUL), at once: 0, or -1 */
int esh_sb_reserve(struct esh_strbuf *b, int need)
{
	char *s;

	if (b->len + need + 1 <= b->cap)
		return 0;
	s = esh_realloc(b->s, b->len + need + 1);
	if (!s)
		return -1;
	b->s = s;
	b->cap = b->len + need + 1;
	return 0;
}

int esh_sb_add(struct esh_strbuf *b, const char *p, int n)
{
	if (sb_grow(b, n))
		return -1;
	memcpy(b->s + b->len, p, n);
	b->len += n;
	b->s[b->len] = 0;
	return 0;
}

/* appends formatted text */
int esh_sb_printf(struct esh_strbuf *b, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = esh_vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n <= 0 || sb_grow(b, n))
		return n;
	va_start(ap, fmt);
	esh_vsnprintf(b->s + b->len, n + 1, fmt, ap);
	va_end(ap);
	b->len += n;
	return n;
}

int esh_sb_addc(struct esh_strbuf *b, int ch)
{
	char c = ch;
	return esh_sb_add(b, &c, 1);
}

int esh_sb_adds(struct esh_strbuf *b, const char *s)
{
	return esh_sb_add(b, s, strlen(s));
}

/* always returns a valid NUL-terminated string */
char *esh_sb_str(struct esh_strbuf *b)
{
	if (!b->s) {
		if (sb_grow(b, 0))
			return "";
		b->s[0] = 0;
	}
	return b->s;
}

/* hands the allocated string over to the caller (never NULL unless OOM) */
char *esh_sb_take(struct esh_strbuf *b)
{
	char *s;

	if (!b->s)
		sb_grow(b, 0);
	if (b->s)
		b->s[b->len] = 0;
	s = b->s;
	b->s = NULL;
	b->len = b->cap = 0;
	return s;
}

void esh_sb_free(struct esh_strbuf *b)
{
	esh_free(b->s);
	b->s = NULL;
	b->len = b->cap = 0;
}

/* terminates the current field if one was started */
void esh_fields_close(struct fields *f)
{
	if (!f->open)
		return;
	esh_sb_add(&f->b, "", 1);
	f->n++;
	f->open = 0;
}

void esh_fields_free(struct fields *f)
{
	esh_sb_free(&f->b);
	esh_sb_free(&f->pat);
	f->n = f->open = f->wild = f->start = 0;
}

char *esh_strndup(const char *s, int n)
{
	char *d = esh_malloc(n + 1);

	if (d) {
		memcpy(d, s, n);
		d[n] = 0;
	}
	return d;
}

char *esh_strdup(const char *s)
{
	return esh_strndup(s, strlen(s));
}

int esh_is_name1(int ch)
{
	return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}

int esh_is_namec(int ch)
{
	return esh_is_name1(ch) || (ch >= '0' && ch <= '9');
}

int esh_is_name(const char *s)
{
	if (!esh_is_name1(*s))
		return 0;
	while (esh_is_namec(*s))
		s++;
	return !*s;
}

/* matches one pattern element (char, ?, [set], \\x) at *pp against ch and
 * advances *pp past it on success.
 */
static int pmatch_one(const char **pp, const char *pe, unsigned char ch)
{
	const char *p = *pp, *q;
	unsigned char lo, hi;
	int neg = 0, ok = 0;

	if (*p == '?') {
		*pp = p + 1;
		return 1;
	}
	if (*p == '[') {
		q = p + 1;
		if (q < pe && (*q == '!' || *q == '^')) {
			neg = 1;
			q++;
		}
		p = q;
		while (q < pe && (*q != ']' || q == p)) {
			if (*q == '\\' && q + 1 < pe)
				q++;
			lo = hi = *q++;
			if (q + 1 < pe && *q == '-' && q[1] != ']') {
				q++;
				if (*q == '\\' && q + 1 < pe)
					q++;
				hi = *q++;
			}
			if (ch >= lo && ch <= hi)
				ok = 1;
		}
		if (q < pe) {
			if (ok == neg)
				return 0;
			*pp = q + 1;
			return 1;
		}
		p = *pp;    /* no closing bracket: literal '[' */
	}
	if (*p == '\\' && p + 1 < pe)
		p++;
	if ((unsigned char)*p != ch)
		return 0;
	*pp = p + 1;
	return 1;
}

/* glob match of pattern [p,pe) against string [s,se): * ? [a-z] [!x] \\x.
 * Iterative, only the last '*' is backtracked: linear time and stack.
 */
int esh_pmatch(const char *p, const char *pe, const char *s, const char *se)
{
	const char *sp = NULL, *ss = NULL;

	while (s < se) {
		if (p < pe && *p == '*') {
			while (p < pe && *p == '*')
				p++;
			sp = p;
			ss = s;
			continue;
		}
		if (p < pe && pmatch_one(&p, pe, *s)) {
			s++;
			continue;
		}
		if (!sp)
			return 0;
		p = sp;
		s = ++ss;
	}
	while (p < pe && *p == '*')
		p++;
	return p == pe;
}

/* backslash escapes of echo -e and printf. Returns 1 if \c was met. */
int esh_unescape(const char *s, struct esh_strbuf *out)
{
	int v, n;

	for (; *s; s++) {
		if (*s != '\\' || !s[1]) {
			esh_sb_addc(out, *s);
			continue;
		}
		switch (*++s) {
		case 'n': esh_sb_addc(out, '\n'); break;
		case 't': esh_sb_addc(out, '\t'); break;
		case 'r': esh_sb_addc(out, '\r'); break;
		case 'a': esh_sb_addc(out, '\a'); break;
		case 'b': esh_sb_addc(out, '\b'); break;
		case 'f': esh_sb_addc(out, '\f'); break;
		case 'v': esh_sb_addc(out, '\v'); break;
		case 'e': esh_sb_addc(out, 27); break;
		case 'c': return 1;
		case 'x':
			for (v = n = 0; n < 2 && s[1]; n++) {
				char h = s[1];
				if (h >= '0' && h <= '9') v = v * 16 + h - '0';
				else if (h >= 'a' && h <= 'f') v = v * 16 + h - 'a' + 10;
				else if (h >= 'A' && h <= 'F') v = v * 16 + h - 'A' + 10;
				else break;
				s++;
			}
			if (!n)
				esh_sb_add(out, "\\x", 2);
			else
				esh_sb_addc(out, v);
			break;
		case '0':
			for (v = n = 0; n < 3 && s[1] >= '0' && s[1] <= '7'; n++)
				v = v * 8 + *++s - '0';
			esh_sb_addc(out, v);
			break;
		case '\\': esh_sb_addc(out, '\\'); break;
		default:
			esh_sb_addc(out, '\\');
			esh_sb_addc(out, *s);
		}
	}
	return 0;
}

int esh_parse_int(const char *s, esh_int *v)
{
	unsigned long r = 0;
	int neg = 0, base = 10, nd = 0, d;

	while (*s == ' ' || *s == '\t')
		s++;
	if (*s == '-' || *s == '+')
		neg = *s++ == '-';
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16;
		s += 2;
	} else if (s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
		base = 2;
		s += 2;
	} else if (s[0] == '0' && s[1] >= '0' && s[1] <= '9') {
		base = 8;
	}
	for (;; s++, nd++) {
		if (*s >= '0' && *s <= '9')
			d = *s - '0';
		else if (*s >= 'a' && *s <= 'f')
			d = *s - 'a' + 10;
		else if (*s >= 'A' && *s <= 'F')
			d = *s - 'A' + 10;
		else
			break;
		if (d >= base)
			return -1;
		r = r * base + d;
	}
	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
		s++;
	if (*s || !nd)
		return -1;
	*v = neg ? -(esh_int)r : (esh_int)r;
	return 0;
}

int esh_arg_int(struct esh_ctx *c, const char *s, esh_int *v)
{
	if (!esh_parse_int(s, v))
		return 0;
	return esh_eval(c, s, v);
}

int esh_getopt(struct esh_ctx *c, struct esh_getopt *g, int argc, char **argv, const char *spec)
{
	const char *a, *p;
	int o;

	g->arg = NULL;
	if (!g->pos) {
		if (g->ind >= argc)
			return -1;
		a = argv[g->ind];
		if (a[0] != '-' || !a[1])
			return -1;
		if (a[1] == '-' && !a[2]) {
			g->ind++;
			return -1;
		}
		g->pos = 1;
	}
	a = argv[g->ind];
	o = (unsigned char)a[g->pos++];
	p = o != ':' ? strchr(spec, o) : NULL;
	if (!a[g->pos]) {
		g->ind++;
		g->pos = 0;
	}
	if (!p) {
		esh_eprintf(c, "%s: unknown option -%c\n", argv[0], o);
		return '?';
	}
	if (p[1] != ':')
		return o;
	/* the value: the rest of this argument, or the next one */
	if (g->pos) {
		g->arg = a + g->pos;
		g->ind++;
		g->pos = 0;
	} else if (g->ind < argc)
		g->arg = argv[g->ind++];
	else {
		esh_eprintf(c, "%s: -%c needs a value\n", argv[0], o);
		return '?';
	}
	return o;
}

void esh_hexdump(struct esh_ctx *c, unsigned long addr, const void *buf, int len)
{
	const unsigned char *p = buf;
	char line[80];
	int i, j, n;

	for (i = 0; i < len; i += 16) {
		n = esh_snprintf(line, sizeof(line), "%08lx ", addr + i);
		for (j = 0; j < 16; j++) {
			if (i + j < len)
				n += esh_snprintf(line + n, sizeof(line) - n, " %02x", p[i + j]);
			else
				n += esh_snprintf(line + n, sizeof(line) - n, "   ");
		}
		line[n++] = ' ';
		line[n++] = ' ';
		for (j = 0; j < 16 && i + j < len; j++)
			line[n++] = (p[i + j] >= 32 && p[i + j] < 127) ? p[i + j] : '.';
		line[n++] = '\n';
		esh_write(c, 1, line, n);
	}
}
