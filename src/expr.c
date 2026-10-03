/*
 * esh - integer expressions with C operators and precedence.
 *
 * Bare names are variables, assignments (= := += -= *= /= %= &= |= ^= <<= >>=)
 * and ++/-- are supported, as are 0x/0b/0 literals and 'c' characters.
 */
#include "sh_priv.h"

struct ev {
	struct sh_ctx *c;
	const char *p;
	int skip, err, depth;
};

static sh_int ev_assign(struct ev *x);
static sh_int ev_comma(struct ev *x);

static void ev_ws(struct ev *x)
{
	while (*x->p == ' ' || *x->p == '\t' || *x->p == '\n' || *x->p == '\r')
		x->p++;
}

static void ev_err(struct ev *x, const char *msg, const char *name, int n)
{
	if (x->err)
		return;
	x->err = 1;
	if (name)
		sh_eprintf(x->c, "%.*s: %s\n", n, name, msg);
	else
		sh_eprintf(x->c, "expression: %s\n", msg);
}

static sh_int ev_getvar(struct ev *x, const char *n, int len)
{
	const char *v = sh_getvarn(x->c, n, len);
	sh_int r;

	if (!v || !*v)
		return 0;
	if (sh_parse_int(v, &r)) {
		if (!x->skip)
			ev_err(x, "not a number", n, len);
		return 0;
	}
	return r;
}

static void ev_setvar(struct ev *x, const char *n, int len, sh_int v)
{
	char buf[24];

	if (x->skip || x->err)
		return;
	sh_snprintf(buf, sizeof(buf), "%ld", v);
	sh_setvarn(x->c, n, len, buf, strlen(buf));
}

/* returns the operator ('=' for plain assignment) if one starts at p */
static int asg_op(const char *p, int *len)
{
	switch (p[0]) {
	case '=':
		if (p[1] == '=')
			return 0;
		*len = 1;
		return '=';
	case ':':
		if (p[1] != '=')
			return 0;
		*len = 2;
		return '=';
	case '<': case '>':
		if (p[1] != p[0] || p[2] != '=')
			return 0;
		*len = 3;
		return p[0] == '<' ? 'L' : 'R';
	case '+': case '-': case '*': case '/': case '%': case '&': case '|': case '^':
		if (p[1] != '=')
			return 0;
		*len = 2;
		return p[0];
	}
	return 0;
}

static sh_int ev_apply(struct ev *x, int op, sh_int a, sh_int b)
{
	switch (op) {
	case '*': return a * b;
	case '/': case '%':
		if (!b) {
			if (!x->skip)
				ev_err(x, "division by zero", NULL, 0);
			return 0;
		}
		if (b == -1)
			return op == '/' ? -a : 0;
		return op == '/' ? a / b : a % b;
	case '+': return a + b;
	case '-': return a - b;
	case 'L': return (sh_int)((unsigned long)a << (b & (8 * sizeof(sh_int) - 1)));
	case 'R': return a >> (b & (8 * sizeof(sh_int) - 1));
	case '<': return a < b;
	case 'l': return a <= b;
	case '>': return a > b;
	case 'g': return a >= b;
	case 'e': return a == b;
	case 'n': return a != b;
	case '&': return a & b;
	case '^': return a ^ b;
	case '|': return a | b;
	}
	return 0;
}

/* binary operator at x->p: returns its code and sets precedence and length */
static int ev_binop(struct ev *x, int *prec, int *len)
{
	const char *p = x->p;
	int alen;

	if (asg_op(p, &alen))
		return 0;
	*len = 1;
	switch (*p) {
	case '*': case '/': case '%':
		*prec = 10;
		return *p;
	case '+': case '-':
		*prec = 9;
		return *p;
	case '<': case '>':
		if (p[1] == p[0]) {
			*prec = 8;
			*len = 2;
			return *p == '<' ? 'L' : 'R';
		}
		*prec = 7;
		if (p[1] == '=') {
			*len = 2;
			return *p == '<' ? 'l' : 'g';
		}
		return *p;
	case '=':
		*prec = 6;
		*len = 2;
		return p[1] == '=' ? 'e' : 0;
	case '!':
		*prec = 6;
		*len = 2;
		return p[1] == '=' ? 'n' : 0;
	case '&':
		if (p[1] == '&') {
			*prec = 2;
			*len = 2;
			return 'A';
		}
		*prec = 5;
		return '&';
	case '^':
		*prec = 4;
		return '^';
	case '|':
		if (p[1] == '|') {
			*prec = 1;
			*len = 2;
			return 'O';
		}
		*prec = 3;
		return '|';
	}
	return 0;
}

static sh_int ev_primary(struct ev *x)
{
	const char *p, *q;
	char tmp[40];
	sh_int v, r;
	int op, alen, len;

	ev_ws(x);
	p = x->p;
	if (*p == '(') {
		x->p++;
		v = ev_comma(x);
		ev_ws(x);
		if (*x->p != ')') {
			ev_err(x, "missing ')'", NULL, 0);
			return 0;
		}
		x->p++;
		return v;
	}
	if (*p >= '0' && *p <= '9') {
		for (q = p; is_namec(*q); q++)
			;
		len = q - p;
		if (len >= (int)sizeof(tmp))
			len = sizeof(tmp) - 1;
		memcpy(tmp, p, len);
		tmp[len] = 0;
		if (sh_parse_int(tmp, &v)) {
			ev_err(x, "bad number", p, q - p);
			return 0;
		}
		x->p = q;
		return v;
	}
	if (*p == '\'') {
		unsigned char ch = p[1];
		int n = 2;

		if (ch == '\\' && p[2]) {
			n = 3;
			switch (p[2]) {
			case 'n': ch = '\n'; break;
			case 't': ch = '\t'; break;
			case 'r': ch = '\r'; break;
			case '0': ch = 0; break;
			case 'e': ch = 27; break;
			default: ch = p[2];
			}
		}
		if (!p[1] || p[n] != '\'') {
			ev_err(x, "bad character constant", NULL, 0);
			return 0;
		}
		x->p = p + n + 1;
		return ch;
	}
	if (is_name1(*p)) {
		for (q = p; is_namec(*q); q++)
			;
		len = q - p;
		x->p = q;
		ev_ws(x);
		if ((x->p[0] == '+' || x->p[0] == '-') && x->p[1] == x->p[0]) {
			v = ev_getvar(x, p, len);
			ev_setvar(x, p, len, v + (x->p[0] == '+' ? 1 : -1));
			x->p += 2;
			return v;
		}
		op = asg_op(x->p, &alen);
		if (op) {
			x->p += alen;
			r = ev_assign(x);
			if (op != '=')
				r = ev_apply(x, op, ev_getvar(x, p, len), r);
			ev_setvar(x, p, len, r);
			return r;
		}
		return ev_getvar(x, p, len);
	}
	ev_err(x, *p ? "syntax error" : "missing operand", NULL, 0);
	return 0;
}

static sh_int ev_unary1(struct ev *x);

/* every recursion goes through here: bound the depth for small stacks */
static sh_int ev_unary(struct ev *x)
{
	sh_int v = 0;

	if (++x->depth > SH_MAX_NEST)
		ev_err(x, "expression too deep", NULL, 0);
	else
		v = ev_unary1(x);
	x->depth--;
	return v;
}

static sh_int ev_unary1(struct ev *x)
{
	const char *p, *q;
	sh_int v;
	char ch;

	if (x->err)
		return 0;
	ev_ws(x);
	ch = *x->p;
	if ((ch == '+' || ch == '-') && x->p[1] == ch) {
		x->p += 2;
		ev_ws(x);
		p = x->p;
		if (!is_name1(*p)) {
			ev_err(x, "++/-- needs a variable", NULL, 0);
			return 0;
		}
		for (q = p; is_namec(*q); q++)
			;
		x->p = q;
		v = ev_getvar(x, p, q - p) + (ch == '+' ? 1 : -1);
		ev_setvar(x, p, q - p, v);
		return v;
	}
	switch (ch) {
	case '!': x->p++; return !ev_unary(x);
	case '~': x->p++; return ~ev_unary(x);
	case '-': x->p++; return -ev_unary(x);
	case '+': x->p++; return ev_unary(x);
	}
	return ev_primary(x);
}

static sh_int ev_bin(struct ev *x, int minp)
{
	sh_int l = ev_unary(x), r;
	int op, prec, len, sk;

	while (!x->err) {
		ev_ws(x);
		op = ev_binop(x, &prec, &len);
		if (!op || prec < minp)
			break;
		x->p += len;
		if (op == 'A' || op == 'O') {
			sk = x->skip;
			if (op == 'A' ? !l : l)
				x->skip = 1;
			r = ev_bin(x, prec + 1);
			x->skip = sk;
			l = op == 'A' ? (l && r) : (l || r);
		} else {
			r = ev_bin(x, prec + 1);
			l = ev_apply(x, op, l, r);
		}
	}
	return l;
}

static sh_int ev_assign(struct ev *x)
{
	sh_int c = ev_bin(x, 1), a, b;
	int sk;

	ev_ws(x);
	if (*x->p != '?')
		return c;
	x->p++;
	sk = x->skip;
	if (!c)
		x->skip = 1;
	a = ev_assign(x);
	x->skip = sk;
	ev_ws(x);
	if (*x->p != ':') {
		ev_err(x, "missing ':'", NULL, 0);
		return 0;
	}
	x->p++;
	if (c)
		x->skip = 1;
	b = ev_assign(x);
	x->skip = sk;
	return c ? a : b;
}

static sh_int ev_comma(struct ev *x)
{
	sh_int v = ev_assign(x);

	for (;;) {
		ev_ws(x);
		if (*x->p != ',' || x->err)
			return v;
		x->p++;
		v = ev_assign(x);
	}
}

int sh_eval(struct sh_ctx *c, const char *s, sh_int *res)
{
	struct ev x;
	sh_int v;

	x.c = c;
	x.p = s;
	x.skip = x.err = x.depth = 0;
	ev_ws(&x);
	if (!*x.p) {
		*res = 0;
		return 0;
	}
	v = ev_comma(&x);
	ev_ws(&x);
	if (*x.p == ')')
		ev_err(&x, "unbalanced ')'", NULL, 0);
	else if (*x.p)
		ev_err(&x, "syntax error", NULL, 0);
	if (x.err)
		return -1;
	*res = v;
	return 0;
}
