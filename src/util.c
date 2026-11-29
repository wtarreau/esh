/*
 * esh - string buffers, pattern matching and small helpers.
 */
#include "sh_priv.h"

static int sb_grow(struct sh_strbuf *b, int need)
{
	int cap;
	char *s;

	if (b->len + need + 1 <= b->cap)
		return 0;
	cap = b->cap ? b->cap : 32;
	while (cap < b->len + need + 1)
		cap *= 2;
	s = sh_realloc(b->s, cap);
	if (!s)
		return -1;
	b->s = s;
	b->cap = cap;
	return 0;
}

int sb_add(struct sh_strbuf *b, const char *p, int n)
{
	if (sb_grow(b, n))
		return -1;
	memcpy(b->s + b->len, p, n);
	b->len += n;
	b->s[b->len] = 0;
	return 0;
}

/* appends formatted text */
int sb_printf(struct sh_strbuf *b, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = sh_vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n <= 0 || sb_grow(b, n))
		return n;
	va_start(ap, fmt);
	sh_vsnprintf(b->s + b->len, n + 1, fmt, ap);
	va_end(ap);
	b->len += n;
	return n;
}

int sb_addc(struct sh_strbuf *b, int ch)
{
	char c = ch;
	return sb_add(b, &c, 1);
}

int sb_adds(struct sh_strbuf *b, const char *s)
{
	return sb_add(b, s, strlen(s));
}

/* always returns a valid NUL-terminated string */
char *sb_str(struct sh_strbuf *b)
{
	if (!b->s) {
		if (sb_grow(b, 0))
			return "";
		b->s[0] = 0;
	}
	return b->s;
}

/* hands the allocated string over to the caller (never NULL unless OOM) */
char *sb_take(struct sh_strbuf *b)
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

void sb_free(struct sh_strbuf *b)
{
	sh_free(b->s);
	b->s = NULL;
	b->len = b->cap = 0;
}

/* terminates the current field if one was started */
void fields_close(struct fields *f)
{
	if (!f->open)
		return;
	sb_add(&f->b, "", 1);
	f->n++;
	f->open = 0;
}

void fields_free(struct fields *f)
{
	sb_free(&f->b);
	sb_free(&f->pat);
	f->n = f->open = f->wild = f->start = 0;
}

char *sh_strndup(const char *s, int n)
{
	char *d = sh_malloc(n + 1);

	if (d) {
		memcpy(d, s, n);
		d[n] = 0;
	}
	return d;
}

char *sh_strdup(const char *s)
{
	return sh_strndup(s, strlen(s));
}

int is_name1(int ch)
{
	return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}

int is_namec(int ch)
{
	return is_name1(ch) || (ch >= '0' && ch <= '9');
}

int is_name(const char *s)
{
	if (!is_name1(*s))
		return 0;
	while (is_namec(*s))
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
int pmatch(const char *p, const char *pe, const char *s, const char *se)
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
int sh_unescape(const char *s, struct sh_strbuf *out)
{
	int v, n;

	for (; *s; s++) {
		if (*s != '\\' || !s[1]) {
			sb_addc(out, *s);
			continue;
		}
		switch (*++s) {
		case 'n': sb_addc(out, '\n'); break;
		case 't': sb_addc(out, '\t'); break;
		case 'r': sb_addc(out, '\r'); break;
		case 'a': sb_addc(out, '\a'); break;
		case 'b': sb_addc(out, '\b'); break;
		case 'f': sb_addc(out, '\f'); break;
		case 'v': sb_addc(out, '\v'); break;
		case 'e': sb_addc(out, 27); break;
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
				sb_add(out, "\\x", 2);
			else
				sb_addc(out, v);
			break;
		case '0':
			for (v = n = 0; n < 3 && s[1] >= '0' && s[1] <= '7'; n++)
				v = v * 8 + *++s - '0';
			sb_addc(out, v);
			break;
		case '\\': sb_addc(out, '\\'); break;
		default:
			sb_addc(out, '\\');
			sb_addc(out, *s);
		}
	}
	return 0;
}

int sh_parse_int(const char *s, sh_int *v)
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
	*v = neg ? -(sh_int)r : (sh_int)r;
	return 0;
}

int sh_arg_int(struct sh_ctx *c, const char *s, sh_int *v)
{
	if (!sh_parse_int(s, v))
		return 0;
	return sh_eval(c, s, v);
}

void sh_hexdump(struct sh_ctx *c, unsigned long addr, const void *buf, int len)
{
	const unsigned char *p = buf;
	char line[80];
	int i, j, n;

	for (i = 0; i < len; i += 16) {
		n = sh_snprintf(line, sizeof(line), "%08lx ", addr + i);
		for (j = 0; j < 16; j++) {
			if (i + j < len)
				n += sh_snprintf(line + n, sizeof(line) - n, " %02x", p[i + j]);
			else
				n += sh_snprintf(line + n, sizeof(line) - n, "   ");
		}
		line[n++] = ' ';
		line[n++] = ' ';
		for (j = 0; j < 16 && i + j < len; j++)
			line[n++] = (p[i + j] >= 32 && p[i + j] < 127) ? p[i + j] : '.';
		line[n++] = '\n';
		sh_write(c, 1, line, n);
	}
}
