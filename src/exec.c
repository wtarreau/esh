/*
 * esh - parser and executor in one pass over the source text.
 *
 * There is no syntax tree: every parse function takes an "ex" flag and
 * either executes what it parses or merely skips over it. Loops rewind the
 * source pointer for each iteration, functions keep a copy of their text.
 */
#include "sh_priv.h"

enum { K_NONE, K_IF, K_WHILE, K_UNTIL, K_FOR, K_CASE, K_BRACE, K_GROUP };

struct redir {
	signed char fd;          /* or FD_VAR */
	unsigned char op;
	char *arg;
	int len;
	char *var;               /* "{var}" receiving an allocated descriptor */
};

/* a temporary redirection: the descriptor's previous object (and its
 * reference), and the buffer of a ">@var" capture.
 */
struct rsave {
	int fd;
	struct esh_io *old;
	struct esh_bufio *cap;
	char *var;
};

#define RUN(c, ex) ((ex) && !(c)->flow && !(c)->err)

static void parse_list(struct esh_ctx *c, int ex);
static void parse_command(struct esh_ctx *c, int ex, struct esh_io *in, int *piped, struct esh_bufio **out);
static void compound_body(struct esh_ctx *c, int ex, int kind);

static int is_kw(const struct tok *t, const char *kw)
{
	size_t n = strlen(kw);

	return t->type == T_WORD && (size_t)(t->e - t->s) == n && !memcmp(t->s, kw, n);
}

static int is_terminator(const struct tok *t)
{
	static const char *const kws[] = { "then", "else", "elif", "fi", "do", "done", "esac", "}", NULL };
	int i;

	if (t->type == T_EOF || t->type == T_RPAR || t->type == T_DSEMI)
		return 1;
	for (i = 0; t->type == T_WORD && kws[i]; i++)
		if (is_kw(t, kws[i]))
			return 1;
	return 0;
}

static int compound_kind(const struct tok *t)
{
	if (is_kw(t, "if"))    return K_IF;
	if (is_kw(t, "while")) return K_WHILE;
	if (is_kw(t, "until")) return K_UNTIL;
	if (is_kw(t, "for"))   return K_FOR;
	if (is_kw(t, "case"))  return K_CASE;
	if (is_kw(t, "{"))     return K_BRACE;
	return K_NONE;
}

static int line_of(struct esh_ctx *c, const char *p)
{
	const char *q;
	int n = 1;

	for (q = c->src->base; q < p; q++)
		n += *q == '\n';
	return n + (c->src == c->rel.src ? c->rel.lines : 0);
}

void esh_syntax_error(struct esh_ctx *c, const struct tok *t)
{
	if (c->err)
		return;
	if (t->type == T_EOF) {
		c->err = ESH_EINCOMPLETE;
		return;
	}
	c->err = ESH_ESYNTAX;
#if ESH_COMPACT
	/* compacting: told when it runs */
	if (c->compact)
		return;
#endif
	if (t->type == T_NL)
		esh_eprintf(c, "line %d: syntax error: unexpected newline\n", line_of(c, t->s));
	else
		esh_eprintf(c, "line %d: syntax error near '%.*s'\n", line_of(c, t->s), (int)(t->e - t->s), t->s);
}

static void skip_nl(struct esh_ctx *c)
{
	struct tok t;

	for (;;) {
		esh_lex_peek(c, &t);
		if (t.type != T_NL || c->err)
			return;
		esh_lex_next(c, &t);
	}
}

static int expect_kw(struct esh_ctx *c, const char *kw)
{
	struct tok t;

	skip_nl(c);
	esh_lex_next(c, &t);
	if (c->err)
		return -1;
	if (!is_kw(&t, kw)) {
		esh_syntax_error(c, &t);
		return -1;
	}
	return 0;
}

/* handles a pending break/continue at the end of a loop iteration.
 * Returns non-zero if the loop must stop.
 */
static int loop_flow(struct esh_ctx *c)
{
	if (c->flow == FL_BREAK) {
		if (--c->flow_n <= 0)
			c->flow = FL_NONE;
		return 1;
	}
	if (c->flow == FL_CONTINUE) {
		if (--c->flow_n <= 0) {
			c->flow = FL_NONE;
			return 0;
		}
		return 1;
	}
	return c->flow != FL_NONE || c->err;
}

/* ---- redirections ---- */

static int parse_redir(struct esh_ctx *c, int run, const struct tok *op, struct redir *r)
{
	struct esh_strbuf body = { NULL, 0, 0 };
	const char *p, *b, *be, *l;
	char d[64];
	int dl = 0, quoted = 0;
	struct tok w;

	r->arg = r->var = NULL;
	r->len = 0;
	r->op = op->op;
	r->fd = op->fd;
	if (run && op->fd == FD_VAR)
		r->var = esh_strndup(op->vs, op->ve - op->vs);
	esh_lex_next(c, &w);
	if (c->err)
		return -1;
	if (w.type != T_WORD) {
		esh_syntax_error(c, &w);
		return -1;
	}
	if (op->op != R_HD && op->op != R_HDT) {
		if (run)
			r->arg = esh_expand_str(c, w.s, w.e, X_STR, &r->len);
		return 0;
	}
	for (p = w.s; p < w.e; p++) {
		if (*p == '\'' || *p == '"') {
			quoted = 1;
			continue;
		}
		if (*p == '\\') {
			quoted = 1;
			if (++p >= w.e)
				break;
		}
		if (dl < (int)sizeof(d))
			d[dl++] = *p;
	}
	if (esh_heredoc_locate(c, d, dl, op->op == R_HDT, &b, &be))
		return -1;
	if (!run)
		return 0;
	if (op->op == R_HDT) {
		for (l = b; l < be;) {
			while (l < be && *l == '\t')
				l++;
			for (p = l; p < be && *p != '\n'; p++)
				;
			if (p < be)
				p++;
			esh_sb_add(&body, l, p - l);
			l = p;
		}
		b = esh_sb_str(&body);
		be = b + body.len;
	}
	if (quoted) {
		r->arg = esh_strndup(b, be - b);
		r->len = be - b;
	} else
		r->arg = esh_expand_str(c, b, be, X_HD, &r->len);
	esh_sb_free(&body);
	return 0;
}

/* "/dev/null" is the only device name known everywhere */
static int null_getc(struct esh_io *io, int timeout_ms)
{
	(void)io; (void)timeout_ms;
	return ESH_EOF;
}

static int null_write(struct esh_io *io, const char *buf, int len)
{
	(void)io; (void)buf;
	return len;
}

static const struct esh_io_ops null_ops = { null_getc, null_write, NULL, NULL };
static struct esh_io null_io = { &null_ops, -1, 1 };

/* opens the target of a redirection to a file, a variable or a device */
static struct esh_io *redir_open(struct esh_ctx *c, struct redir *r, struct esh_bufio **cap)
{
	static const char *const modes[] = { [R_IN] = "r", [R_OUT] = "w", [R_APP] = "a", [R_RDWR] = "r+" };
	struct esh_bufio *b;
	struct esh_io *io;
	const char *v;

	if (r->arg[0] == '@' && esh_is_name(r->arg + 1)) {
		v = esh_getvar(c, r->arg + 1);
		if (r->op == R_IN)
			b = esh_bufio_str(esh_strdup(v ? v : ""), v ? strlen(v) : 0);
		else if (r->op == R_OUT || r->op == R_APP) {
			b = esh_bufio_new(ESH_CAPTURE_MAX);
			if (b && v && r->op == R_APP) {
				b->io.ops->write(&b->io, v, strlen(v));
				b->io.ops->write(&b->io, "\n", 1);
			}
			*cap = b;
		} else {
			esh_eprintf(c, "%s: not supported with <>\n", r->arg);
			return NULL;
		}
		return b ? &b->io : NULL;
	}
	if (!strcmp(r->arg, "/dev/null"))
		return esh_io_ref(&null_io);
#if ESH_NET
	if (!strncmp(r->arg, "/dev/tcp/", 9))
		return esh_tcp_open(c, r->arg + 9);
#endif
	io = esh_file_open(c, r->arg, modes[r->op]);
	if (!io && r->op == R_RDWR)
		io = esh_file_open(c, r->arg, "w+");
	if (!io)
		esh_eprintf(c, "%s: cannot open\n", r->arg);
	return io;
}

/*
 * Applies redirection <r>. With <sv>, it is temporary and the previous
 * state is saved there, otherwise it is permanent (exec without command).
 */
static int redir_apply(struct esh_ctx *c, struct redir *r, struct rsave *sv)
{
	struct esh_bufio *cap = NULL, *b;
	struct esh_io *io = NULL;
	char num[8];
	int fd = r->fd, n;

	if (!r->arg)
		return -1;
	if (fd == FD_VAR && (r->op == R_DUPIN || r->op == R_DUPOUT) && !strcmp(r->arg, "-")) {
		/* "{var}<&-" closes the descriptor stored in $var */
		const char *v = esh_getvar(c, r->var);

		fd = v ? esh_fd_arg(c, v) : -1;
		if (fd < 0)
			return -1;
	} else if (fd == FD_VAR) {
		fd = esh_fd_free(c);
		if (fd < 0) {
			esh_eprintf(c, "no free file descriptor\n");
			return -1;
		}
		esh_snprintf(num, sizeof(num), "%d", fd);
		esh_setvar(c, r->var, num);
	}
	if (fd >= ESH_MAX_FD) {
		esh_eprintf(c, "%d: bad file descriptor\n", fd);
		return -1;
	}
	switch (r->op) {
	case R_HD: case R_HDT:
		b = esh_bufio_str(r->arg, r->len);
		r->arg = NULL;
		if (!b)
			return -1;
		io = &b->io;
		break;
	case R_DUPIN: case R_DUPOUT:
		/* "<&-" and ">&-" close the descriptor */
		if (strcmp(r->arg, "-")) {
			n = esh_fd_arg(c, r->arg);
			if (n < 0)
				return -1;
			io = esh_io_ref(c->fd[n]);
		}
		break;
	default:
		io = redir_open(c, r, &cap);
		if (!io)
			return -1;
		if (cap && !sv) {
			esh_eprintf(c, "%s: only valid on a command\n", r->arg);
			esh_io_unref(io);
			return -1;
		}
	}
	if (!sv) {
		esh_fd_set(c, fd, io);
		esh_io_unref(io);
		return 0;
	}
	/* our reference on io goes to the descriptor, the previous one to sv */
	sv->fd = fd;
	sv->old = c->fd[fd];
	sv->cap = cap ? (struct esh_bufio *)esh_io_ref(&cap->io) : NULL;
	sv->var = cap ? esh_strdup(r->arg + 1) : NULL;
	c->fd[fd] = io;
	return 0;
}

static void redir_undo(struct esh_ctx *c, struct rsave *sv, int n)
{
	struct esh_bufio *b;
	struct esh_io *io;
	int len;

	while (n-- > 0) {
		io = c->fd[sv[n].fd];
		c->fd[sv[n].fd] = sv[n].old;
		esh_io_unref(io);
		b = sv[n].cap;
		if (!b)
			continue;
		len = b->len;
		while (len > 0 && b->data[len - 1] == '\n')
			len--;
		if (sv[n].var)
			esh_setvarn(c, sv[n].var, strlen(sv[n].var), b->data ? b->data : "", len);
		if (b->overflow)
			esh_eprintf(c, "%s: output truncated\n", sv[n].var);
		esh_free(sv[n].var);
		esh_io_unref(&b->io);
	}
}

/* installs pipe input/output then explicit redirections. On failure the
 * applied ones are undone and -1 is returned.
 */
static int redir_all(struct esh_ctx *c, struct esh_io *in, struct esh_io *out,
                     struct redir *r, int nr, struct rsave **psv, int *nsv)
{
	struct rsave *sv = *psv;
	int i;

	*nsv = 0;
	if (nr) {
		sv = esh_malloc((nr + 2) * sizeof(*sv));
		if (!sv)
			return -1;
		*psv = sv;
	}
	for (i = 0; i < 2; i++) {
		struct esh_io *io = i ? out : in;

		if (!io)
			continue;
		sv[*nsv].fd = i;
		sv[*nsv].old = c->fd[i];
		sv[*nsv].cap = NULL;
		sv[(*nsv)++].var = NULL;
		c->fd[i] = esh_io_ref(io);
	}
	for (i = 0; i < nr; i++) {
		if (redir_apply(c, &r[i], &sv[*nsv])) {
			redir_undo(c, sv, *nsv);
			*nsv = 0;
			return -1;
		}
		(*nsv)++;
	}
	return 0;
}

/* redirections of one command are rare: they live on the heap so that the
 * frames of the recursive parser stay small.
 */
static int redir_add(struct esh_ctx *c, int run, const struct tok *t, struct redir **r, int *nr)
{
	struct redir *nr_;

	if (*nr >= ESH_MAX_REDIR) {
		esh_eprintf(c, "too many redirections\n");
		c->err = ESH_EFATAL;
		return -1;
	}
	nr_ = esh_realloc(*r, (*nr + 1) * sizeof(**r));
	if (!nr_) {
		c->err = ESH_EFATAL;
		return -1;
	}
	*r = nr_;
	if (parse_redir(c, run, t, &nr_[*nr]))
		return -1;
	(*nr)++;
	return 0;
}

static void redir_free(struct redir *r, int nr)
{
	int i;

	for (i = 0; i < nr; i++) {
		esh_free(r[i].arg);
		esh_free(r[i].var);
	}
	esh_free(r);
}

/* ---- running commands ---- */

void esh_call_func(struct esh_ctx *c, struct esh_func *fn, int argc, char **argv)
{
	struct esh_frame fr;
	int loops = c->loops;

	fr.up = c->frame;
	fr.locals = NULL;
	fr.argc = c->argc;
	fr.argv = c->argv;
	fr.owned = NULL;
	c->frame = &fr;
	c->argc = argc - 1;
	c->argv = argv + 1;
	c->loops = 0;
	fn->refs++;
	esh_exec_text(c, fn->body, fn->len, 1);
	if (c->flow == FL_RETURN || c->flow == FL_BREAK || c->flow == FL_CONTINUE)
		c->flow = FL_NONE;
	esh_func_release(c, fn);
	c->loops = loops;
	esh_frame_restore(c, &fr);
	c->argc = fr.argc;
	c->argv = fr.argv;
	esh_free(fr.owned);
	c->frame = fr.up;
}

static void run_command(struct esh_ctx *c, int argc, char **argv)
{
	const struct esh_cmd *cmd;
	struct esh_func *fn;
	int i;

	if (c->xtrace) {
		esh_write(c, 2, "+", 1);
		for (i = 0; i < argc; i++)
			esh_fdprintf(c, 2, " %s", argv[i]);
		esh_write(c, 2, "\n", 1);
	}
	if ((fn = esh_func_find(c, argv[0], strlen(argv[0]))))
		esh_call_func(c, fn, argc, argv);
	else if ((cmd = esh_find_cmd(argv[0])))
		c->status = cmd->fn(c, argc, argv);
	else if ((i = esh_run_program(c, argc, argv)) >= 0)
		c->status = i;
	else if (!c->notfound || (c->status = c->notfound(c, argc, argv)) < 0) {
		esh_eprintf(c, "%s: not found\n", argv[0]);
		c->status = 127;
	}
	if (esh_break(c) && !c->err)
		c->err = ESH_EINTR;
}

static int is_assign(const struct tok *t)
{
	const char *p = t->s;

	if (!esh_is_name1(*p))
		return 0;
	while (p < t->e && esh_is_namec(*p))
		p++;
	return p < t->e && *p == '=';
}

static void do_assign(struct esh_ctx *c, const struct tok *t)
{
	const char *eq = memchr(t->s, '=', t->e - t->s);
	int len;
	char *v = esh_expand_str(c, eq + 1, t->e, X_STR, &len);

	if (v && !c->err)
		esh_setvarn(c, t->s, eq - t->s, v, len);
	esh_free(v);
}

static ESH_NOINLINE void parse_simple(struct esh_ctx *c, int ex, struct esh_io *in, int *piped, struct esh_bufio **out)
{
	struct fields f = { { NULL, 0, 0 }, 0, 0, { NULL, 0, 0 }, 0, 0 };
	struct redir *r = NULL;
	struct rsave sv2[2], *sv = sv2;
	int run = RUN(c, ex), nwords = 0, nr = 0, nsv, i;
	char **argv, *p;
	struct tok t;

	c->subst_status = -1;
	for (;;) {
		esh_lex_peek(c, &t);
		if (c->err)
			goto done;
		if (t.type == T_WORD) {
			esh_lex_next(c, &t);
			if (!nwords && is_assign(&t)) {
				if (run)
					do_assign(c, &t);
				continue;
			}
			if (run)
				esh_expand_word(c, t.s, t.e, &f);
			nwords++;
		} else if (t.type == T_REDIR) {
			esh_lex_next(c, &t);
			if (redir_add(c, run, &t, &r, &nr))
				goto done;
		} else
			break;
	}
	*piped = t.type == T_PIPE;
	if (!run || c->err)
		goto done;
	if (*piped)
		*out = esh_bufio_new(ESH_CAPTURE_MAX);
	if (!f.n) {
		/* only assignments and/or redirections */
		if (redir_all(c, NULL, NULL, r, nr, &sv, &nsv) == 0)
			redir_undo(c, sv, nsv);
		c->status = c->subst_status >= 0 ? c->subst_status : 0;
		goto done;
	}
	if (!strcmp(f.b.s, "exec") && f.n == 1) {
		/* "exec" alone: redirections stay in place */
		c->status = 0;
		for (i = 0; i < nr; i++)
			if (redir_apply(c, &r[i], NULL))
				c->status = 1;
		goto done;
	}
	argv = esh_malloc((f.n + 1) * sizeof(*argv));
	if (!argv)
		goto done;
	for (i = 0, p = f.b.s; i < f.n; i++, p += strlen(p) + 1)
		argv[i] = p;
	argv[i] = NULL;
	if (redir_all(c, in, *out ? &(*out)->io : NULL, r, nr, &sv, &nsv) == 0) {
		run_command(c, f.n, argv);
		redir_undo(c, sv, nsv);
	} else
		c->status = 1;
	esh_free(argv);
done:
	if (sv != sv2)
		esh_free(sv);
	redir_free(r, nr);
	esh_fields_free(&f);
}

/* ---- arithmetic commands: x:=expr, x+=n, i++, (( expr )) ---- */

static int arith_assign_at(const struct tok *t, const char *e)
{
	const char *p = t->s;

	if (!esh_is_name1(*p))
		return 0;
	while (p < e && esh_is_namec(*p))
		p++;
	/* x++ and x-- only when alone (so that "c++ file.c" stays a command) */
	if (p + 1 < e && (*p == '+' || *p == '-') && p[1] == *p) {
		for (p += 2; p < e && esh_blank(*p); p++)
			;
		return p >= e || *p == ';' || *p == '\n' || *p == ')' || *p == '&' || *p == '|' || *p == '#';
	}
	while (p < e && esh_blank(*p))
		p++;
	if (p + 1 >= e)
		return 0;
	if (p[1] == '=' && strchr(":+-*/%&|^", p[0]))
		return 1;
	return p + 2 < e && (*p == '<' || *p == '>') && p[1] == *p && p[2] == '=';
}

/* end of an arithmetic text: before "))" for a command, else at ; newline
 * && || # or an unbalanced ')'.
 */
static const char *arith_end(const char *s, const char *e, int cmd)
{
	const char *p = s, *q;
	int depth = 0;

	while (p < e) {
		switch (*p) {
		case '\'':
			q = memchr(p + 1, '\'', e - p - 1);
			p = q ? q + 1 : e;
			continue;
		case '$':
			q = esh_scan_dollar(p, e);
			if (!q)
				return NULL;
			p = q;
			continue;
		case '(':
			depth++;
			break;
		case ')':
			if (!depth)
				return (!cmd || (p + 1 < e && p[1] == ')')) ? p : NULL;
			depth--;
			break;
		case ';': case '\n':
			if (!cmd)
				return p;
			break;
		case '&': case '|':
			if (!cmd && !depth && p + 1 < e && p[1] == *p)
				return p;
			break;
		case '#':
			if (!cmd && p > s && esh_blank(p[-1]) &&
			    !(p + 1 < e && p[1] >= '0' && p[1] <= '9'))
				return p;
			break;
		}
		p++;
	}
	return cmd ? NULL : e;
}

static void parse_arith(struct esh_ctx *c, int ex, const char *p, int cmd)
{
	const char *q = arith_end(p, c->src->end, cmd);
	char *s;
	esh_int v;

	if (!q) {
		c->err = ESH_EINCOMPLETE;
		return;
	}
	c->src->p = cmd ? q + 2 : q;
#if ESH_COMPACT
	if (c->compact)
		esh_eval_mark(c, (char *)p, (char *)q, cmd ? '(' : '=', cmd ? ')' : 0);
#endif
	if (!RUN(c, ex))
		return;
	s = esh_expand_str(c, p, q, X_HD, NULL);
	if (!s || c->err) {
		esh_free(s);
		return;
	}
	if (esh_eval(c, s, &v))
		c->status = cmd ? 2 : 1;
	else
		c->status = cmd ? !v : 0;
	esh_free(s);
}

/* ---- functions ---- */

static int funcdef_at(struct esh_ctx *c, const struct tok *t)
{
	const char *p = t->s, *e = c->src->end;

	if (!esh_is_name1(*p))
		return 0;
	for (p++; p < t->e; p++)
		if (!esh_is_namec(*p))
			return 0;
	while (p < e && esh_blank(*p))
		p++;
	if (p >= e || *p++ != '(')
		return 0;
	while (p < e && esh_blank(*p))
		p++;
	return p < e && *p == ')';
}

static void parse_funcdef(struct esh_ctx *c, int ex)
{
	struct tok name, t;
	const char *b;
	int k;

	esh_lex_next(c, &name);
	esh_lex_next(c, &t);
	esh_lex_next(c, &t);
	skip_nl(c);
	esh_lex_peek(c, &t);
	if (c->err)
		return;
	k = t.type == T_WORD ? compound_kind(&t) : t.type == T_LPAR ? K_GROUP : K_NONE;
	if (!k) {
		esh_syntax_error(c, &t);
		return;
	}
	b = t.s;
	compound_body(c, 0, k);
	if (!RUN(c, ex))
		return;
	if (esh_func_define(c, name.s, name.e - name.s, b, c->src->p - b))
		esh_eprintf(c, "out of memory\n");
	c->status = 0;
}

/* ---- compound commands ---- */

static void do_if(struct esh_ctx *c, int ex)
{
	int done = 0, st = 0, take;
	struct tok t;

	esh_lex_next(c, &t);
	for (;;) {
		parse_list(c, ex && !done);
		take = RUN(c, ex && !done) && c->status == 0;
		if (expect_kw(c, "then"))
			return;
		parse_list(c, take);
		if (take) {
			done = 1;
			st = c->status;
		}
		esh_lex_next(c, &t);
		if (c->err)
			return;
		if (is_kw(&t, "elif"))
			continue;
		if (is_kw(&t, "else")) {
			take = RUN(c, ex && !done);
			parse_list(c, take);
			if (take) {
				done = 1;
				st = c->status;
			}
			if (expect_kw(c, "fi"))
				return;
			break;
		}
		if (is_kw(&t, "fi"))
			break;
		esh_syntax_error(c, &t);
		return;
	}
	if (RUN(c, ex))
		c->status = done ? st : 0;
}

static void do_while(struct esh_ctx *c, int ex, int until)
{
	struct esh_src start;
	struct tok t;
	int st = 0, run;

	esh_lex_next(c, &t);
	if (!RUN(c, ex)) {
		parse_list(c, 0);
		if (!expect_kw(c, "do")) {
			parse_list(c, 0);
			expect_kw(c, "done");
		}
		return;
	}
	start = *c->src;
	c->loops++;
	for (;;) {
		*c->src = start;
		parse_list(c, 1);
		run = RUN(c, 1) && ((c->status == 0) != until);
		if (expect_kw(c, "do"))
			break;
		parse_list(c, run);
		if (expect_kw(c, "done"))
			break;
		if (run)
			st = c->status;
		if (loop_flow(c) || !run)
			break;
		if (esh_break(c)) {
			c->err = ESH_EINTR;
			break;
		}
	}
	c->loops--;
	if (!c->err && !c->flow)
		c->status = st;
}

static void do_for(struct esh_ctx *c, int ex)
{
	struct fields f = { { NULL, 0, 0 }, 0, 0, { NULL, 0, 0 }, 0, 0 };
	struct esh_src start;
	struct tok name, t;
	int run = RUN(c, ex), i, st = 0;
	const char *p;

	esh_lex_next(c, &t);
	esh_lex_next(c, &name);
	if (c->err)
		return;
	if (name.type != T_WORD || !esh_is_name1(*name.s)) {
		esh_syntax_error(c, &name);
		return;
	}
	skip_nl(c);
	esh_lex_peek(c, &t);
	if (is_kw(&t, "in")) {
		esh_lex_next(c, &t);
		for (;;) {
			esh_lex_next(c, &t);
			if (t.type != T_WORD)
				break;
			if (run)
				esh_expand_word(c, t.s, t.e, &f);
		}
		if (t.type != T_SEMI && t.type != T_NL) {
			esh_syntax_error(c, &t);
			goto out;
		}
	} else {
		if (t.type == T_SEMI)
			esh_lex_next(c, &t);
		for (i = 0; run && i < c->argc; i++) {
			esh_sb_add(&f.b, c->argv[i], strlen(c->argv[i]) + 1);
			f.n++;
		}
	}
	if (expect_kw(c, "do"))
		goto out;
	start = *c->src;
	if (!run || !f.n) {
		parse_list(c, 0);
		expect_kw(c, "done");
		if (run)
			c->status = 0;
		goto out;
	}
	c->loops++;
	for (i = 0, p = f.b.s; i < f.n; i++, p += strlen(p) + 1) {
		*c->src = start;
		esh_setvarn(c, name.s, name.e - name.s, p, strlen(p));
		parse_list(c, 1);
		if (expect_kw(c, "done"))
			break;
		st = c->status;
		if (loop_flow(c))
			break;
		if (esh_break(c)) {
			c->err = ESH_EINTR;
			break;
		}
	}
	/* the source pointer is after "done" of the last iteration run */
	c->loops--;
	if (!c->err && !c->flow)
		c->status = st;
out:
	esh_fields_free(&f);
}

static void do_case(struct esh_ctx *c, int ex)
{
	char *subj = NULL, *pat;
	struct tok w, t;
	int matched = 0, hit, run, len;

	esh_lex_next(c, &t);
	esh_lex_next(c, &w);
	if (c->err)
		return;
	if (w.type != T_WORD) {
		esh_syntax_error(c, &w);
		return;
	}
	if (RUN(c, ex))
		subj = esh_expand_str(c, w.s, w.e, X_STR, NULL);
	if (expect_kw(c, "in"))
		goto out;
	for (;;) {
		skip_nl(c);
		esh_lex_next(c, &t);
		if (c->err || is_kw(&t, "esac"))
			break;
		if (t.type == T_LPAR)
			esh_lex_next(c, &t);
		hit = 0;
		for (;;) {
			if (t.type != T_WORD) {
				esh_syntax_error(c, &t);
				goto out;
			}
			if (subj && !matched && !hit && RUN(c, ex)) {
				pat = esh_expand_str(c, t.s, t.e, X_PAT, &len);
				if (pat)
					hit = esh_pmatch(pat, pat + len, subj, subj + strlen(subj));
				esh_free(pat);
			}
			esh_lex_next(c, &t);
			if (t.type == T_PIPE) {
				esh_lex_next(c, &t);
				continue;
			}
			if (t.type == T_RPAR)
				break;
			esh_syntax_error(c, &t);
			goto out;
		}
		run = hit && RUN(c, ex);
		parse_list(c, run);
		if (run)
			matched = 1;
		esh_lex_peek(c, &t);
		if (t.type == T_DSEMI)
			esh_lex_next(c, &t);
		else if (!is_kw(&t, "esac")) {
			esh_syntax_error(c, &t);
			break;
		}
	}
	if (RUN(c, ex) && !matched)
		c->status = 0;
out:
	esh_free(subj);
}

static void compound_body(struct esh_ctx *c, int ex, int kind)
{
	struct tok t;

	if (++c->nest > ESH_MAX_NEST || esh_stack_low(c)) {
		esh_eprintf(c, "nesting too deep\n");
		c->err = ESH_EFATAL;
	}
	if (!c->err) {
		switch (kind) {
		case K_IF:    do_if(c, ex); break;
		case K_WHILE: do_while(c, ex, 0); break;
		case K_UNTIL: do_while(c, ex, 1); break;
		case K_FOR:   do_for(c, ex); break;
		case K_CASE:  do_case(c, ex); break;
		case K_BRACE:
			esh_lex_next(c, &t);
			parse_list(c, ex);
			expect_kw(c, "}");
			break;
		case K_GROUP:
			esh_lex_next(c, &t);
			parse_list(c, ex);
			skip_nl(c);
			esh_lex_next(c, &t);
			if (t.type != T_RPAR)
				esh_syntax_error(c, &t);
			break;
		}
	}
	c->nest--;
}

/*
 * Redirections and pipes apply to the whole compound command but are only
 * known after its end: the body is first skipped to find them, then the
 * source is rewound and the body executed with them in place.
 */
static ESH_NOINLINE void parse_compound(struct esh_ctx *c, int ex, int kind, struct esh_io *in,
                                       int *piped, struct esh_bufio **out)
{
	struct esh_src *s = c->src;
	struct redir *r = NULL;
	struct rsave sv2[2], *sv = sv2;
	const char *start = s->p, *cmd_end, *hd_op, *hd_end;
	int run = RUN(c, ex), nr = 0, nsv;
	struct tok t;

	compound_body(c, 0, kind);
	while (!c->err) {
		esh_lex_peek(c, &t);
		if (t.type != T_REDIR)
			break;
		esh_lex_next(c, &t);
		if (redir_add(c, run, &t, &r, &nr))
			break;
	}
	if (c->err)
		goto out;
	esh_lex_peek(c, &t);
	*piped = t.type == T_PIPE;
	if (!run)
		goto out;
	if (*piped)
		*out = esh_bufio_new(ESH_CAPTURE_MAX);
	cmd_end = s->p;
	hd_op = s->hd_op;
	hd_end = s->hd_end;
	if (redir_all(c, in, *out ? &(*out)->io : NULL, r, nr, &sv, &nsv) == 0) {
		s->p = start;
		compound_body(c, 1, kind);
		if (!c->err) {
			s->p = cmd_end;
			s->hd_op = hd_op;
			s->hd_end = hd_end;
		}
		redir_undo(c, sv, nsv);
	} else
		c->status = 1;
out:
	if (sv != sv2)
		esh_free(sv);
	redir_free(r, nr);
}

static void parse_command(struct esh_ctx *c, int ex, struct esh_io *in, int *piped, struct esh_bufio **out)
{
	struct tok t;
	int k;

	*piped = 0;
	*out = NULL;
	esh_lex_peek(c, &t);
	if (c->err)
		return;
	if (t.type == T_WORD) {
		k = compound_kind(&t);
		if (k) {
			parse_compound(c, ex, k, in, piped, out);
			return;
		}
		if (funcdef_at(c, &t)) {
			parse_funcdef(c, ex);
			goto chkpipe;
		}
		if (arith_assign_at(&t, c->src->end)) {
			parse_arith(c, ex, t.s, 0);
			goto chkpipe;
		}
	} else if (t.type == T_LPAR) {
		if (t.s + 1 < c->src->end && t.s[1] == '(') {
			parse_arith(c, ex, t.s + 2, 1);
			goto chkpipe;
		}
		parse_compound(c, ex, K_GROUP, in, piped, out);
		return;
	} else if (t.type != T_REDIR) {
		esh_syntax_error(c, &t);
		return;
	}
	parse_simple(c, ex, in, piped, out);
	return;
chkpipe:
	esh_lex_peek(c, &t);
	if (t.type == T_PIPE) {
		*piped = 1;
		if (RUN(c, ex))
			*out = esh_bufio_new(ESH_CAPTURE_MAX);
	}
}

/* pipes run sequentially: each stage's output is collected in memory and
 * becomes the next stage's input.
 */
static void parse_pipeline(struct esh_ctx *c, int ex)
{
	struct esh_bufio *in = NULL, *out;
	int neg = 0, piped;
	struct tok t;

	esh_lex_peek(c, &t);
	if (is_kw(&t, "!")) {
		esh_lex_next(c, &t);
		neg = 1;
	}
	for (;;) {
		parse_command(c, ex, in ? &in->io : NULL, &piped, &out);
		if (in)
			esh_io_unref(&in->io);
		in = NULL;
		if (out && out->overflow)
			esh_eprintf(c, "pipe: output truncated\n");
		if (c->err || !piped) {
			if (out)
				esh_io_unref(&out->io);
			break;
		}
		esh_lex_next(c, &t);
		skip_nl(c);
		in = out;
	}
	if (neg && RUN(c, ex))
		c->status = !c->status;
}

static void parse_and_or(struct esh_ctx *c, int ex)
{
	struct tok t;
	int run;

	parse_pipeline(c, ex);
	for (;;) {
		esh_lex_peek(c, &t);
		if (c->err || (t.type != T_AND && t.type != T_OR))
			return;
		esh_lex_next(c, &t);
		skip_nl(c);
		run = ex && (t.type == T_AND ? c->status == 0 : c->status != 0);
		parse_pipeline(c, run);
	}
}

/* the last '&' of text which is neither "&&" nor part of a redirection
 * (">&2", "<&3", "&>"), or NULL: a command before it may be put in the
 * background. In quotes or comments, it only costs a parse for nothing.
 */
static const char *last_amp(const char *p, const char *e)
{
	const char *q, *amp = NULL;

	for (; p < e && (q = memchr(p, '&', e - p)); p = q + 1) {
		if (q + 1 < e && (q[1] == '&' || q[1] == '>')) {
			q++;
			continue;
		}
		if (q > p && (q[-1] == '>' || q[-1] == '<'))
			continue;
		amp = q;
	}
	return amp;
}

/* the and-or list coming, put in the background if a lone '&' ends it:
 * parsed first without running it, then given as text to a shell of its
 * own. 1 if it was, else the parse goes back to where it was.
 */
static ESH_NOINLINE int run_bg(struct esh_ctx *c)
{
	struct esh_src save = *c->src;
	const char *end;
	struct tok t;

	parse_and_or(c, 0);
	if (c->err)
		return 1;
	end = c->src->p;
	esh_lex_peek(c, &t);
	if (t.type != T_AMP) {
		*c->src = save;
		return 0;
	}
	esh_lex_next(c, &t);
	while (save.p < end && esh_blank(*save.p))
		save.p++;
	c->status = esh_run_bg(c, save.p, end - save.p);
	return 1;
}

/* text released past this much run: a file's functions and its global
 * code are not needed once run, only what follows (a program's loop)
 */
#define RELEASE_AT 512

/* between two commands of a loaded file's outermost list: what ran goes,
 * the rest moved to the start of its buffer, which shrinks. Nothing else
 * points into the text there: functions hold copies, here-documents are
 * read by their command.
 */
ESH_NOINLINE static int release_run(struct esh_ctx *c)
{
	struct esh_src *s = c->src;
	struct esh_strbuf *b = c->rel.buf;
	const char *q;
	int run = s->p - s->base, left = s->end - s->p;
	char *n;

	if (s != c->rel.src || c->lists != c->rel.lists || run < RELEASE_AT ||
	    s->hd_end || s->base != b->s)
		return 0;
	for (q = s->base; q < s->p; q++)
		c->rel.lines += *q == '\n';
	memmove(b->s, s->p, left);
	b->s[left] = 0;
	b->len = left;
	/* in place on most heaps, else it stays as it is */
	n = esh_realloc(b->s, left + 1);
	if (n) {
		b->s = n;
		b->cap = left + 1;
	}
	s->amp = s->amp && s->amp >= s->p ? b->s + (s->amp - s->p) : NULL;
	s->base = s->p = b->s;
	s->end = b->s + left;
	return 1;
}

/* before a command of a loaded file's outermost list: the rest of its
 * line (a compound command to its end) parsed without running it, as
 * other shells read a whole command first. 1 if it is wrong (told):
 * nothing of it runs. What a file holds past its "exit" is never read.
 */
static ESH_NOINLINE int line_wrong(struct esh_ctx *c)
{
	struct esh_src save = *c->src;
	struct tok t;

	for (;;) {
		parse_and_or(c, 0);
		if (c->err)
			break;
		esh_lex_peek(c, &t);
		if (t.type == T_SEMI || t.type == T_AMP) {
			esh_lex_next(c, &t);
			esh_lex_peek(c, &t);
		}
		if (t.type == T_NL || t.type == T_EOF)
			break;
		if (t.type != T_SEMI && t.type != T_AMP && is_terminator(&t)) {
			esh_syntax_error(c, &t);
			break;
		}
	}
	*c->src = save;
	return c->err != 0;
}

static void parse_list(struct esh_ctx *c, int ex)
{
	struct tok t;

	/* the depth, for release_run() */
	c->lists++;
	for (;;) {
		for (;;) {
			esh_lex_peek(c, &t);
			if (c->err)
				goto out;
			if (t.type != T_NL && t.type != T_SEMI)
				break;
			esh_lex_next(c, &t);
		}
		/* the token peeked is read again from where it moved */
		if (RUN(c, ex) && release_run(c))
			esh_lex_peek(c, &t);
		if (is_terminator(&t))
			goto out;
		/* a file's line checked whole before it runs */
		if (RUN(c, ex) && c->src == c->rel.src && c->lists == c->rel.lists &&
		    line_wrong(c))
			goto out;
		if (RUN(c, ex) && c->src->amp && c->src->amp >= c->src->p && run_bg(c)) {
			if (c->err)
				goto out;
			continue;
		}
		parse_and_or(c, ex);
		if (c->err)
			goto out;
		/* a file's "exit", "return" or "exec": what follows is not
		 * read at all (a payload, anything)
		 */
		if ((c->flow == FL_EXIT || c->flow == FL_RETURN || c->flow == FL_EXEC) &&
		    c->src == c->rel.src && c->lists == c->rel.lists)
			goto out;
		esh_lex_peek(c, &t);
		if (t.type != T_SEMI && t.type != T_NL && t.type != T_AMP)
			goto out;
		esh_lex_next(c, &t);
	}
out:
	c->lists--;
}

/* ---- entry points ---- */

/* 1 if the stack used since the outermost esh_exec_text() is over the limit */
int esh_stack_low(struct esh_ctx *c)
{
	char here;
	unsigned long used;

	if (!c->stack_max || !c->stack_top)
		return 0;
	used = &here < c->stack_top ? c->stack_top - &here : &here - c->stack_top;
	return used > c->stack_max;
}

int esh_exec_text(struct esh_ctx *c, const char *text, int len, int ex)
{
	struct esh_src src, *old = c->src;
	struct tok t;

	if (!c->depth)
		c->stack_top = (char *)&src;
	if (c->depth >= ESH_MAX_DEPTH || esh_stack_low(c)) {
		esh_eprintf(c, "nesting too deep\n");
		c->err = ESH_EFATAL;
		return 1;
	}
	src.base = src.p = text;
	src.end = text + len;
	src.hd_op = src.hd_end = NULL;
	src.amp = ex ? last_amp(text, text + len) : NULL;
	/* the file of esh_exec_buf() starts */
	if (ex && c->rel.buf && !c->rel.src) {
		c->rel.src = &src;
		c->rel.lists = c->lists + 1;
	}
	c->src = &src;
	c->depth++;
	parse_list(c, ex);
	if (!c->err && !(c->flow && &src == c->rel.src)) {
		esh_lex_next(c, &t);
		if (t.type != T_EOF)
			esh_syntax_error(c, &t);
	}
	c->depth--;
	c->src = old;
	return c->status;
}

int esh_exec_buf(struct esh_ctx *c, struct esh_strbuf *b)
{
	/* the one of a file running this one (".") goes on after it */
	struct esh_rel up = c->rel;
	int r;

	c->rel.buf = b;
	c->rel.src = NULL;
	c->rel.lines = 0;
	r = esh_exec_text(c, b->s, b->len, 1);
	c->rel = up;
	return r;
}

#if ESH_COMPACT
/* b's script parsed without running it, the lexer marking what it skips
 * that is not needed (comments, indentation, blanks next to operators),
 * then all that is marked removed and b shrunk: lines stay where they
 * were, quotes and here-documents as they are. A syntax error stops the
 * marking there silently: it is told if it is reached when running.
 */
void esh_compact(struct esh_ctx *c, struct esh_strbuf *b)
{
	char *d, *s, *n;

	if (!b->s)
		return;
	c->compact = 1;
	esh_check(c, b->s, b->len);
	c->compact = 0;
	for (d = s = b->s; s < b->s + b->len; s++)
		if (*s != ESH_DEL)
			*d++ = *s;
	*d = 0;
	b->len = d - b->s;
	/* in place on most heaps, else it stays as it is */
	if ((n = esh_realloc(b->s, b->len + 1))) {
		b->s = n;
		b->cap = b->len + 1;
	}
}
#endif

/* dry run: returns 0, ESH_EINCOMPLETE or ESH_ESYNTAX (message printed) */
int esh_check(struct esh_ctx *c, const char *text, int len)
{
	int err;

	esh_exec_text(c, text, len, 0);
	err = c->err;
	c->err = 0;
	return err;
}

char *esh_capture(struct esh_ctx *c, const char *p, int len, int *outlen)
{
	struct esh_bufio *b = esh_bufio_new(ESH_CAPTURE_MAX);
	struct esh_io *save = c->fd[1];
	int loops = c->loops;

	if (!b)
		return NULL;
	c->fd[1] = esh_io_ref(&b->io);
	c->loops = 0;
	esh_exec_text(c, p, len, 1);
	/* "exec file" in it: the file runs in place of the rest, captured */
	esh_run_exec(c);
	/* the descriptor may have been changed by "exec" in the meantime */
	esh_io_unref(c->fd[1]);
	c->fd[1] = save;
	c->loops = loops;
	if (c->flow != FL_NONE)
		c->flow = FL_NONE;
	if (b->overflow)
		esh_eprintf(c, "$(..): output truncated\n");
	c->subst_status = c->status;
	return esh_bufio_take(b, outlen);
}
