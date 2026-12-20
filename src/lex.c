/*
 * esh - tokenizer working directly on the source text. Words are returned
 * as raw spans (quotes included); expansion happens later, only when the
 * command is really executed.
 */
#include "sh_priv.h"

const char *esh_scan_squote(const char *p, const char *e)
{
	for (p++; p < e; p++)
		if (*p == '\'')
			return p + 1;
	return NULL;
}

/* p on '`': past the next one not escaped, NULL if there is none (they
 * do not nest unescaped: "$(..)" does)
 */
const char *esh_scan_bquote(const char *p, const char *e)
{
	for (p++; p < e; p++) {
		if (*p == '\\')
			p++;
		else if (*p == '`')
			return p + 1;
	}
	return NULL;
}

/* the scanners below recurse on nested quotes and substitutions: the depth
 * is bounded so that hostile input cannot exhaust a small stack.
 */
static const char *dollar_d(const char *p, const char *e, int d);

static const char *dquote_d(const char *p, const char *e, int d)
{
	for (p++; p < e;) {
		if (*p == '"')
			return p + 1;
		if (*p == '\\') {
			p += 2;
			continue;
		}
		if (*p == '$') {
			p = dollar_d(p, e, d + 1);
			if (!p)
				return NULL;
			continue;
		}
		if (*p == '`') {
			p = esh_scan_bquote(p, e);
			if (!p)
				return NULL;
			continue;
		}
		p++;
	}
	return NULL;
}

/* p is on '(': returns the position after the matching ')' */
static const char *parens_d(const char *p, const char *e, int d)
{
	int depth = 0;

	if (d > ESH_MAX_NEST)
		return NULL;
	while (p < e) {
		switch (*p) {
		case '\\':
			p += 2;
			continue;
		case '\'':
			p = esh_scan_squote(p, e);
			break;
		case '"':
			p = dquote_d(p, e, d + 1);
			break;
		case '`':
			p = esh_scan_bquote(p, e);
			break;
		case '(':
			depth++;
			p++;
			break;
		case ')':
			p++;
			if (!--depth)
				return p;
			break;
		default:
			p++;
		}
		if (!p)
			return NULL;
	}
	return NULL;
}

/* p is on '$': returns the end of a ${..}, $(..) or $((..)) construct, or
 * just after the '$' for simple parameters.
 */
static const char *dollar_d(const char *p, const char *e, int d)
{
	int depth = 1;

	if (d > ESH_MAX_NEST)
		return NULL;
	p++;
	if (p >= e)
		return p;
	if (*p == '(')
		return parens_d(p, e, d + 1);
	if (*p != '{')
		return p;
	for (p++; p < e;) {
		switch (*p) {
		case '\\':
			p += 2;
			continue;
		case '\'':
			p = esh_scan_squote(p, e);
			break;
		case '"':
			p = dquote_d(p, e, d + 1);
			break;
		case '$':
			p = dollar_d(p, e, d + 1);
			break;
		case '{':
			depth++;
			p++;
			break;
		case '}':
			p++;
			if (!--depth)
				return p;
			break;
		default:
			p++;
		}
		if (!p)
			return NULL;
	}
	return NULL;
}

const char *esh_scan_dquote(const char *p, const char *e) { return dquote_d(p, e, 0); }
const char *esh_scan_parens(const char *p, const char *e) { return parens_d(p, e, 0); }
const char *esh_scan_dollar(const char *p, const char *e) { return dollar_d(p, e, 0); }

static int is_meta(int ch)
{
	return esh_blank(ch) || ch == '\n' || ch == '\r' || ch == ';' || ch == '&' ||
	       ch == '|' || ch == '<' || ch == '>' || ch == '(' || ch == ')';
}

#if ESH_COMPACT
/* an operator's character: tokens join without blanks next to one */
static int is_op(int ch)
{
	return ch == ';' || ch == '&' || ch == '|' || ch == '<' || ch == '>' || ch == '(' || ch == ')';
}

/* the blanks and comment skipped from a to p before a token, marked to
 * go (ESH_DEL) but for one blank where the tokens around would join:
 * two words, a word before "<" or ">" ("2 >f" is not "2>f"), two same
 * operators ("& &" is not "&&") or one after "<" or ">" ("> &", "< >").
 * Indentation, blanks ending a line and comments all go.
 */
static ESH_NOINLINE void mark_skipped(struct esh_ctx *c, const char *a, const char *p)
{
	struct esh_src *s = c->src;
	char *q = (char *)a, pc, nc;
	int keep = 0, n = 0;

	if (p < s->end && *p != '\n' && a > s->base && a[-1] != '\n') {
		pc = a[-1];
		nc = *p;
		while (a - 2 - n >= s->base && a[-2 - n] == '\\')
			n++;
		/* escaped, or closing "$(" (not an operator), it ends a word */
		if ((n & 1) || (pc == ')' && a != c->rpar_end))
			pc = 'x';
		if (is_op(pc) && is_op(nc))
			keep = pc == nc || pc == '<' || pc == '>';
		else
			keep = !is_op(pc) && (!is_op(nc) || nc == '<' || nc == '>');
	}
	if (keep)
		*q++ = ' ';
	while (q < p)
		*q++ = ESH_DEL;
}
#endif

static const char *lex_redir(const char *p, const char *e, struct tok *t)
{
	t->type = T_REDIR;
	if (*p == '<') {
		if (t->fd == -1)
			t->fd = 0;
		if (p + 1 < e && p[1] == '<') {
			if (p + 2 < e && p[2] == '-') {
				t->op = R_HDT;
				return p + 3;
			}
			t->op = R_HD;
			return p + 2;
		}
		if (p + 1 < e && p[1] == '&') {
			t->op = R_DUPIN;
			return p + 2;
		}
		if (p + 1 < e && p[1] == '>') {
			t->op = R_RDWR;
			return p + 2;
		}
		t->op = R_IN;
		return p + 1;
	}
	if (t->fd == -1)
		t->fd = 1;
	if (p + 1 < e && p[1] == '>') {
		t->op = R_APP;
		return p + 2;
	}
	if (p + 1 < e && p[1] == '&') {
		t->op = R_DUPOUT;
		return p + 2;
	}
	t->op = R_OUT;
	return p + 1;
}

void esh_lex_next(struct esh_ctx *c, struct tok *t)
{
	struct esh_src *s = c->src;
	const char *p = s->p, *e = s->end, *q;
#if ESH_COMPACT
	const char *a;
	int cont;
#endif

	t->type = T_EOF;
	t->op = 0;
	t->fd = -1;
	t->vs = t->ve = NULL;
#if ESH_COMPACT
	a = p;
	cont = 0;
#endif
	for (;;) {
		while (p < e && (esh_blank(*p) || *p == '\r'))
			p++;
		if (p + 1 < e && *p == '\\' && p[1] == '\n') {
			p += 2;
#if ESH_COMPACT
			/* "a\<newline>  b": two words, left as it is */
			cont = 1;
#endif
			if (p >= e)
				c->err = ESH_EINCOMPLETE;
			continue;
		}
		if (p < e && *p == '#') {
			while (p < e && *p != '\n')
				p++;
			continue;
		}
		break;
	}
#if ESH_COMPACT
	if (c->compact && p > a && !cont)
		mark_skipped(c, a, p);
#endif
	t->s = t->e = p;
	if (c->err || p >= e) {
		s->p = p;
		return;
	}
	switch (*p) {
	case '\n':
		t->type = T_NL;
		t->e = ++p;
		if (s->hd_end && t->s >= s->hd_op) {
			p = s->hd_end;
			s->hd_end = NULL;
		}
		s->p = p;
		return;
	case ';':
		if (p + 1 < e && p[1] == ';') {
			t->type = T_DSEMI;
			p++;
		} else
			t->type = T_SEMI;
		p++;
		break;
	case '&':
		if (p + 1 < e && p[1] == '&') {
			t->type = T_AND;
			p++;
		} else
			t->type = T_AMP;
		p++;
		break;
	case '|':
		if (p + 1 < e && p[1] == '|') {
			t->type = T_OR;
			p++;
		} else
			t->type = T_PIPE;
		p++;
		break;
	case '(':
		t->type = T_LPAR;
		p++;
		break;
	case ')':
		t->type = T_RPAR;
		p++;
#if ESH_COMPACT
		c->rpar_end = p;
#endif
		break;
	case '<': case '>':
		p = lex_redir(p, e, t);
		break;
	default:
		if (*p >= '0' && *p <= '9' && p + 1 < e && (p[1] == '<' || p[1] == '>')) {
			t->fd = *p - '0';
			p = lex_redir(p + 1, e, t);
			break;
		}
		/* "{name}<..." allocates a descriptor into a variable */
		if (*p == '{' && p + 1 < e && esh_is_name1(p[1])) {
			for (q = p + 1; q < e && esh_is_namec(*q); q++)
				;
			if (q + 1 < e && *q == '}' && (q[1] == '<' || q[1] == '>')) {
				t->vs = p + 1;
				t->ve = q;
				t->fd = FD_VAR;
				p = lex_redir(q + 1, e, t);
				break;
			}
		}
		t->type = T_WORD;
		while (p < e && !is_meta(*p)) {
			if (*p == '\\') {
				if (p + 1 >= e || (p[1] == '\n' && p + 2 >= e)) {
					c->err = ESH_EINCOMPLETE;
					p = e;
					break;
				}
				p += 2;
				continue;
			}
			if (*p == '\'')
				q = esh_scan_squote(p, e);
			else if (*p == '"')
				q = esh_scan_dquote(p, e);
			else if (*p == '`')
				q = esh_scan_bquote(p, e);
			else if (*p == '$') {
				q = esh_scan_dollar(p, e);
#if ESH_COMPACT
				/* "$((...))": its expression's blanks */
				if (c->compact && q && q - p > 5 && p[1] == '(' && p[2] == '(' &&
				    q[-1] == ')' && q[-2] == ')')
					esh_eval_mark(c, (char *)p + 3, (char *)q - 2, '(', ')');
#endif
			} else {
				p++;
				continue;
			}
			if (!q) {
				c->err = ESH_EINCOMPLETE;
				p = e;
				break;
			}
			p = q;
		}
	}
	t->e = p;
	s->p = p;
}

void esh_lex_peek(struct esh_ctx *c, struct tok *t)
{
	struct esh_src save = *c->src;

	esh_lex_next(c, t);
	*c->src = save;
}

/*
 * Finds the body of a here-document whose operator was just parsed. The
 * body starts on the line after the operator (or after the previous
 * here-doc of the same line) and ends with the delimiter line.
 */
int esh_heredoc_locate(struct esh_ctx *c, const char *d, int dl, int strip, const char **b, const char **be)
{
	struct esh_src *s = c->src;
	const char *p, *e = s->end, *l, *le, *nx;

	if (s->hd_end && s->hd_op <= s->p) {
		p = s->hd_end;
	} else {
		p = s->p;
		while (p < e && *p != '\n')
			p++;
		if (p >= e)
			goto incomplete;
		p++;
	}
	*b = p;
	while (p < e) {
		l = p;
		le = memchr(p, '\n', e - p);
		nx = le ? le + 1 : e;
		if (!le)
			le = e;
		if (le > l && le[-1] == '\r')
			le--;
		if (strip)
			while (l < le && *l == '\t')
				l++;
		if (le - l == dl && !memcmp(l, d, dl)) {
			*be = p;
			s->hd_op = s->p;
			s->hd_end = nx;
			return 0;
		}
		p = nx;
	}
incomplete:
	c->err = ESH_EINCOMPLETE;
	return -1;
}
