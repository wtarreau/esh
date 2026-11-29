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
	struct sh_io *old;
	struct sh_bufio *cap;
	char *var;
};

#define RUN(c, ex) ((ex) && !(c)->flow && !(c)->err)

static void parse_list(struct sh_ctx *c, int ex);
static void parse_command(struct sh_ctx *c, int ex, struct sh_io *in, int *piped, struct sh_bufio **out);
static void compound_body(struct sh_ctx *c, int ex, int kind);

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

static int line_of(struct sh_ctx *c, const char *p)
{
	const char *q;
	int n = 1;

	for (q = c->src->base; q < p; q++)
		n += *q == '\n';
	return n;
}

void syntax_error(struct sh_ctx *c, const struct tok *t)
{
	if (c->err)
		return;
	if (t->type == T_EOF) {
		c->err = SH_EINCOMPLETE;
		return;
	}
	if (t->type == T_NL)
		sh_eprintf(c, "line %d: syntax error: unexpected newline\n", line_of(c, t->s));
	else
		sh_eprintf(c, "line %d: syntax error near '%.*s'\n", line_of(c, t->s), (int)(t->e - t->s), t->s);
	c->err = SH_ESYNTAX;
}

static void skip_nl(struct sh_ctx *c)
{
	struct tok t;

	for (;;) {
		lex_peek(c, &t);
		if (t.type != T_NL || c->err)
			return;
		lex_next(c, &t);
	}
}

static int expect_kw(struct sh_ctx *c, const char *kw)
{
	struct tok t;

	skip_nl(c);
	lex_next(c, &t);
	if (c->err)
		return -1;
	if (!is_kw(&t, kw)) {
		syntax_error(c, &t);
		return -1;
	}
	return 0;
}

/* handles a pending break/continue at the end of a loop iteration.
 * Returns non-zero if the loop must stop.
 */
static int loop_flow(struct sh_ctx *c)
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

static int parse_redir(struct sh_ctx *c, int run, const struct tok *op, struct redir *r)
{
	struct sh_strbuf body = { NULL, 0, 0 };
	const char *p, *b, *be, *l;
	char d[64];
	int dl = 0, quoted = 0;
	struct tok w;

	r->arg = r->var = NULL;
	r->len = 0;
	r->op = op->op;
	r->fd = op->fd;
	if (run && op->fd == FD_VAR)
		r->var = sh_strndup(op->vs, op->ve - op->vs);
	lex_next(c, &w);
	if (c->err)
		return -1;
	if (w.type != T_WORD) {
		syntax_error(c, &w);
		return -1;
	}
	if (op->op != R_HD && op->op != R_HDT) {
		if (run)
			r->arg = expand_str(c, w.s, w.e, X_STR, &r->len);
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
	if (heredoc_locate(c, d, dl, op->op == R_HDT, &b, &be))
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
			sb_add(&body, l, p - l);
			l = p;
		}
		b = sb_str(&body);
		be = b + body.len;
	}
	if (quoted) {
		r->arg = sh_strndup(b, be - b);
		r->len = be - b;
	} else
		r->arg = expand_str(c, b, be, X_HD, &r->len);
	sb_free(&body);
	return 0;
}

/* "/dev/null" is the only device name known everywhere */
static int null_getc(struct sh_io *io, int timeout_ms)
{
	(void)io; (void)timeout_ms;
	return SH_EOF;
}

static int null_write(struct sh_io *io, const char *buf, int len)
{
	(void)io; (void)buf;
	return len;
}

static const struct sh_io_ops null_ops = { null_getc, null_write, NULL, NULL };
static struct sh_io null_io = { &null_ops, -1, 1 };

/* opens the target of a redirection to a file, a variable or a device */
static struct sh_io *redir_open(struct sh_ctx *c, struct redir *r, struct sh_bufio **cap)
{
	static const char *const modes[] = { [R_IN] = "r", [R_OUT] = "w", [R_APP] = "a", [R_RDWR] = "r+" };
	struct sh_bufio *b;
	struct sh_io *io;
	const char *v;

	if (r->arg[0] == '@' && is_name(r->arg + 1)) {
		v = sh_getvar(c, r->arg + 1);
		if (r->op == R_IN)
			b = bufio_str(sh_strdup(v ? v : ""), v ? strlen(v) : 0);
		else if (r->op == R_OUT || r->op == R_APP) {
			b = bufio_new(SH_CAPTURE_MAX);
			if (b && v && r->op == R_APP) {
				b->io.ops->write(&b->io, v, strlen(v));
				b->io.ops->write(&b->io, "\n", 1);
			}
			*cap = b;
		} else {
			sh_eprintf(c, "%s: not supported with <>\n", r->arg);
			return NULL;
		}
		return b ? &b->io : NULL;
	}
	if (!strcmp(r->arg, "/dev/null"))
		return sh_io_ref(&null_io);
#if SH_NET
	if (!strncmp(r->arg, "/dev/tcp/", 9))
		return sh_tcp_open(c, r->arg + 9);
#endif
	io = sh_file_open(c, r->arg, modes[r->op]);
	if (!io && r->op == R_RDWR)
		io = sh_file_open(c, r->arg, "w+");
	if (!io)
		sh_eprintf(c, "%s: cannot open\n", r->arg);
	return io;
}

/*
 * Applies redirection <r>. With <sv>, it is temporary and the previous
 * state is saved there, otherwise it is permanent (exec without command).
 */
static int redir_apply(struct sh_ctx *c, struct redir *r, struct rsave *sv)
{
	struct sh_bufio *cap = NULL, *b;
	struct sh_io *io = NULL;
	char num[8];
	int fd = r->fd, n;

	if (!r->arg)
		return -1;
	if (fd == FD_VAR && (r->op == R_DUPIN || r->op == R_DUPOUT) && !strcmp(r->arg, "-")) {
		/* "{var}<&-" closes the descriptor stored in $var */
		const char *v = sh_getvar(c, r->var);

		fd = v ? sh_fd_arg(c, v) : -1;
		if (fd < 0)
			return -1;
	} else if (fd == FD_VAR) {
		fd = sh_fd_free(c);
		if (fd < 0) {
			sh_eprintf(c, "no free file descriptor\n");
			return -1;
		}
		sh_snprintf(num, sizeof(num), "%d", fd);
		sh_setvar(c, r->var, num);
	}
	if (fd >= SH_MAX_FD) {
		sh_eprintf(c, "%d: bad file descriptor\n", fd);
		return -1;
	}
	switch (r->op) {
	case R_HD: case R_HDT:
		b = bufio_str(r->arg, r->len);
		r->arg = NULL;
		if (!b)
			return -1;
		io = &b->io;
		break;
	case R_DUPIN: case R_DUPOUT:
		/* "<&-" and ">&-" close the descriptor */
		if (strcmp(r->arg, "-")) {
			n = sh_fd_arg(c, r->arg);
			if (n < 0)
				return -1;
			io = sh_io_ref(c->fd[n]);
		}
		break;
	default:
		io = redir_open(c, r, &cap);
		if (!io)
			return -1;
		if (cap && !sv) {
			sh_eprintf(c, "%s: only valid on a command\n", r->arg);
			sh_io_unref(io);
			return -1;
		}
	}
	if (!sv) {
		sh_fd_set(c, fd, io);
		sh_io_unref(io);
		return 0;
	}
	/* our reference on io goes to the descriptor, the previous one to sv */
	sv->fd = fd;
	sv->old = c->fd[fd];
	sv->cap = cap ? (struct sh_bufio *)sh_io_ref(&cap->io) : NULL;
	sv->var = cap ? sh_strdup(r->arg + 1) : NULL;
	c->fd[fd] = io;
	return 0;
}

static void redir_undo(struct sh_ctx *c, struct rsave *sv, int n)
{
	struct sh_bufio *b;
	struct sh_io *io;
	int len;

	while (n-- > 0) {
		io = c->fd[sv[n].fd];
		c->fd[sv[n].fd] = sv[n].old;
		sh_io_unref(io);
		b = sv[n].cap;
		if (!b)
			continue;
		len = b->len;
		while (len > 0 && b->data[len - 1] == '\n')
			len--;
		if (sv[n].var)
			sh_setvarn(c, sv[n].var, strlen(sv[n].var), b->data ? b->data : "", len);
		if (b->overflow)
			sh_eprintf(c, "%s: output truncated\n", sv[n].var);
		sh_free(sv[n].var);
		sh_io_unref(&b->io);
	}
}

/* installs pipe input/output then explicit redirections. On failure the
 * applied ones are undone and -1 is returned.
 */
static int redir_all(struct sh_ctx *c, struct sh_io *in, struct sh_io *out,
                     struct redir *r, int nr, struct rsave **psv, int *nsv)
{
	struct rsave *sv = *psv;
	int i;

	*nsv = 0;
	if (nr) {
		sv = sh_malloc((nr + 2) * sizeof(*sv));
		if (!sv)
			return -1;
		*psv = sv;
	}
	for (i = 0; i < 2; i++) {
		struct sh_io *io = i ? out : in;

		if (!io)
			continue;
		sv[*nsv].fd = i;
		sv[*nsv].old = c->fd[i];
		sv[*nsv].cap = NULL;
		sv[(*nsv)++].var = NULL;
		c->fd[i] = sh_io_ref(io);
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
static int redir_add(struct sh_ctx *c, int run, const struct tok *t, struct redir **r, int *nr)
{
	struct redir *nr_;

	if (*nr >= SH_MAX_REDIR) {
		sh_eprintf(c, "too many redirections\n");
		c->err = SH_EFATAL;
		return -1;
	}
	nr_ = sh_realloc(*r, (*nr + 1) * sizeof(**r));
	if (!nr_) {
		c->err = SH_EFATAL;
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
		sh_free(r[i].arg);
		sh_free(r[i].var);
	}
	sh_free(r);
}

/* ---- running commands ---- */

void sh_call_func(struct sh_ctx *c, struct sh_func *fn, int argc, char **argv)
{
	struct sh_frame fr;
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
	exec_text(c, fn->body, fn->len, 1);
	if (c->flow == FL_RETURN || c->flow == FL_BREAK || c->flow == FL_CONTINUE)
		c->flow = FL_NONE;
	func_release(c, fn);
	c->loops = loops;
	frame_restore(c, &fr);
	c->argc = fr.argc;
	c->argv = fr.argv;
	sh_free(fr.owned);
	c->frame = fr.up;
}

static void run_command(struct sh_ctx *c, int argc, char **argv)
{
	const struct sh_cmd *cmd;
	struct sh_func *fn;
	int i;

	if (c->xtrace) {
		sh_write(c, 2, "+", 1);
		for (i = 0; i < argc; i++)
			sh_fdprintf(c, 2, " %s", argv[i]);
		sh_write(c, 2, "\n", 1);
	}
	if ((fn = func_find(c, argv[0], strlen(argv[0]))))
		sh_call_func(c, fn, argc, argv);
	else if ((cmd = sh_find_cmd(argv[0])))
		c->status = cmd->fn(c, argc, argv);
	else if (!c->notfound || (c->status = c->notfound(c, argc, argv)) < 0) {
		sh_eprintf(c, "%s: not found\n", argv[0]);
		c->status = 127;
	}
	if (sh_break(c) && !c->err)
		c->err = SH_EINTR;
}

static int is_assign(const struct tok *t)
{
	const char *p = t->s;

	if (!is_name1(*p))
		return 0;
	while (p < t->e && is_namec(*p))
		p++;
	return p < t->e && *p == '=';
}

static void do_assign(struct sh_ctx *c, const struct tok *t)
{
	const char *eq = memchr(t->s, '=', t->e - t->s);
	int len;
	char *v = expand_str(c, eq + 1, t->e, X_STR, &len);

	if (v && !c->err)
		sh_setvarn(c, t->s, eq - t->s, v, len);
	sh_free(v);
}

static SH_NOINLINE void parse_simple(struct sh_ctx *c, int ex, struct sh_io *in, int *piped, struct sh_bufio **out)
{
	struct fields f = { { NULL, 0, 0 }, 0, 0, { NULL, 0, 0 }, 0, 0 };
	struct redir *r = NULL;
	struct rsave sv2[2], *sv = sv2;
	int run = RUN(c, ex), nwords = 0, nr = 0, nsv, i;
	char **argv, *p;
	struct tok t;

	c->subst_status = -1;
	for (;;) {
		lex_peek(c, &t);
		if (c->err)
			goto done;
		if (t.type == T_WORD) {
			lex_next(c, &t);
			if (!nwords && is_assign(&t)) {
				if (run)
					do_assign(c, &t);
				continue;
			}
			if (run)
				expand_word(c, t.s, t.e, &f);
			nwords++;
		} else if (t.type == T_REDIR) {
			lex_next(c, &t);
			if (redir_add(c, run, &t, &r, &nr))
				goto done;
		} else
			break;
	}
	*piped = t.type == T_PIPE;
	if (!run || c->err)
		goto done;
	if (*piped)
		*out = bufio_new(SH_CAPTURE_MAX);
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
	argv = sh_malloc((f.n + 1) * sizeof(*argv));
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
	sh_free(argv);
done:
	if (sv != sv2)
		sh_free(sv);
	redir_free(r, nr);
	fields_free(&f);
}

/* ---- arithmetic commands: x:=expr, x+=n, i++, (( expr )) ---- */

static int arith_assign_at(const struct tok *t, const char *e)
{
	const char *p = t->s;

	if (!is_name1(*p))
		return 0;
	while (p < e && is_namec(*p))
		p++;
	/* x++ and x-- only when alone (so that "c++ file.c" stays a command) */
	if (p + 1 < e && (*p == '+' || *p == '-') && p[1] == *p) {
		for (p += 2; p < e && (*p == ' ' || *p == '\t'); p++)
			;
		return p >= e || *p == ';' || *p == '\n' || *p == ')' || *p == '&' || *p == '|' || *p == '#';
	}
	while (p < e && (*p == ' ' || *p == '\t'))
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
			q = scan_dollar(p, e);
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
			if (!cmd && p > s && (p[-1] == ' ' || p[-1] == '\t') &&
			    !(p + 1 < e && p[1] >= '0' && p[1] <= '9'))
				return p;
			break;
		}
		p++;
	}
	return cmd ? NULL : e;
}

static void parse_arith(struct sh_ctx *c, int ex, const char *p, int cmd)
{
	const char *q = arith_end(p, c->src->end, cmd);
	char *s;
	sh_int v;

	if (!q) {
		c->err = SH_EINCOMPLETE;
		return;
	}
	c->src->p = cmd ? q + 2 : q;
	if (!RUN(c, ex))
		return;
	s = expand_str(c, p, q, X_HD, NULL);
	if (!s || c->err) {
		sh_free(s);
		return;
	}
	if (sh_eval(c, s, &v))
		c->status = cmd ? 2 : 1;
	else
		c->status = cmd ? !v : 0;
	sh_free(s);
}

/* ---- functions ---- */

static int funcdef_at(struct sh_ctx *c, const struct tok *t)
{
	const char *p = t->s, *e = c->src->end;

	if (!is_name1(*p))
		return 0;
	for (p++; p < t->e; p++)
		if (!is_namec(*p))
			return 0;
	while (p < e && (*p == ' ' || *p == '\t'))
		p++;
	if (p >= e || *p++ != '(')
		return 0;
	while (p < e && (*p == ' ' || *p == '\t'))
		p++;
	return p < e && *p == ')';
}

static void parse_funcdef(struct sh_ctx *c, int ex)
{
	struct tok name, t;
	const char *b;
	int k;

	lex_next(c, &name);
	lex_next(c, &t);
	lex_next(c, &t);
	skip_nl(c);
	lex_peek(c, &t);
	if (c->err)
		return;
	k = t.type == T_WORD ? compound_kind(&t) : t.type == T_LPAR ? K_GROUP : K_NONE;
	if (!k) {
		syntax_error(c, &t);
		return;
	}
	b = t.s;
	compound_body(c, 0, k);
	if (!RUN(c, ex))
		return;
	if (func_define(c, name.s, name.e - name.s, b, c->src->p - b))
		sh_eprintf(c, "out of memory\n");
	c->status = 0;
}

/* ---- compound commands ---- */

static void do_if(struct sh_ctx *c, int ex)
{
	int done = 0, st = 0, take;
	struct tok t;

	lex_next(c, &t);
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
		lex_next(c, &t);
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
		syntax_error(c, &t);
		return;
	}
	if (RUN(c, ex))
		c->status = done ? st : 0;
}

static void do_while(struct sh_ctx *c, int ex, int until)
{
	struct sh_src start;
	struct tok t;
	int st = 0, run;

	lex_next(c, &t);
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
		if (sh_break(c)) {
			c->err = SH_EINTR;
			break;
		}
	}
	c->loops--;
	if (!c->err && !c->flow)
		c->status = st;
}

static void do_for(struct sh_ctx *c, int ex)
{
	struct fields f = { { NULL, 0, 0 }, 0, 0, { NULL, 0, 0 }, 0, 0 };
	struct sh_src start;
	struct tok name, t;
	int run = RUN(c, ex), i, st = 0;
	const char *p;

	lex_next(c, &t);
	lex_next(c, &name);
	if (c->err)
		return;
	if (name.type != T_WORD || !is_name1(*name.s)) {
		syntax_error(c, &name);
		return;
	}
	skip_nl(c);
	lex_peek(c, &t);
	if (is_kw(&t, "in")) {
		lex_next(c, &t);
		for (;;) {
			lex_next(c, &t);
			if (t.type != T_WORD)
				break;
			if (run)
				expand_word(c, t.s, t.e, &f);
		}
		if (t.type != T_SEMI && t.type != T_NL) {
			syntax_error(c, &t);
			goto out;
		}
	} else {
		if (t.type == T_SEMI)
			lex_next(c, &t);
		for (i = 0; run && i < c->argc; i++) {
			sb_add(&f.b, c->argv[i], strlen(c->argv[i]) + 1);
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
		sh_setvarn(c, name.s, name.e - name.s, p, strlen(p));
		parse_list(c, 1);
		if (expect_kw(c, "done"))
			break;
		st = c->status;
		if (loop_flow(c))
			break;
		if (sh_break(c)) {
			c->err = SH_EINTR;
			break;
		}
	}
	/* the source pointer is after "done" of the last iteration run */
	c->loops--;
	if (!c->err && !c->flow)
		c->status = st;
out:
	fields_free(&f);
}

static void do_case(struct sh_ctx *c, int ex)
{
	char *subj = NULL, *pat;
	struct tok w, t;
	int matched = 0, hit, run, len;

	lex_next(c, &t);
	lex_next(c, &w);
	if (c->err)
		return;
	if (w.type != T_WORD) {
		syntax_error(c, &w);
		return;
	}
	if (RUN(c, ex))
		subj = expand_str(c, w.s, w.e, X_STR, NULL);
	if (expect_kw(c, "in"))
		goto out;
	for (;;) {
		skip_nl(c);
		lex_next(c, &t);
		if (c->err || is_kw(&t, "esac"))
			break;
		if (t.type == T_LPAR)
			lex_next(c, &t);
		hit = 0;
		for (;;) {
			if (t.type != T_WORD) {
				syntax_error(c, &t);
				goto out;
			}
			if (subj && !matched && !hit && RUN(c, ex)) {
				pat = expand_str(c, t.s, t.e, X_PAT, &len);
				if (pat)
					hit = pmatch(pat, pat + len, subj, subj + strlen(subj));
				sh_free(pat);
			}
			lex_next(c, &t);
			if (t.type == T_PIPE) {
				lex_next(c, &t);
				continue;
			}
			if (t.type == T_RPAR)
				break;
			syntax_error(c, &t);
			goto out;
		}
		run = hit && RUN(c, ex);
		parse_list(c, run);
		if (run)
			matched = 1;
		lex_peek(c, &t);
		if (t.type == T_DSEMI)
			lex_next(c, &t);
		else if (!is_kw(&t, "esac")) {
			syntax_error(c, &t);
			break;
		}
	}
	if (RUN(c, ex) && !matched)
		c->status = 0;
out:
	sh_free(subj);
}

static void compound_body(struct sh_ctx *c, int ex, int kind)
{
	struct tok t;

	if (++c->nest > SH_MAX_NEST || stack_low(c)) {
		sh_eprintf(c, "nesting too deep\n");
		c->err = SH_EFATAL;
	}
	if (!c->err) {
		switch (kind) {
		case K_IF:    do_if(c, ex); break;
		case K_WHILE: do_while(c, ex, 0); break;
		case K_UNTIL: do_while(c, ex, 1); break;
		case K_FOR:   do_for(c, ex); break;
		case K_CASE:  do_case(c, ex); break;
		case K_BRACE:
			lex_next(c, &t);
			parse_list(c, ex);
			expect_kw(c, "}");
			break;
		case K_GROUP:
			lex_next(c, &t);
			parse_list(c, ex);
			skip_nl(c);
			lex_next(c, &t);
			if (t.type != T_RPAR)
				syntax_error(c, &t);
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
static SH_NOINLINE void parse_compound(struct sh_ctx *c, int ex, int kind, struct sh_io *in,
                                       int *piped, struct sh_bufio **out)
{
	struct sh_src *s = c->src;
	struct redir *r = NULL;
	struct rsave sv2[2], *sv = sv2;
	const char *start = s->p, *cmd_end, *hd_op, *hd_end;
	int run = RUN(c, ex), nr = 0, nsv;
	struct tok t;

	compound_body(c, 0, kind);
	while (!c->err) {
		lex_peek(c, &t);
		if (t.type != T_REDIR)
			break;
		lex_next(c, &t);
		if (redir_add(c, run, &t, &r, &nr))
			break;
	}
	if (c->err)
		goto out;
	lex_peek(c, &t);
	*piped = t.type == T_PIPE;
	if (!run)
		goto out;
	if (*piped)
		*out = bufio_new(SH_CAPTURE_MAX);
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
		sh_free(sv);
	redir_free(r, nr);
}

static void parse_command(struct sh_ctx *c, int ex, struct sh_io *in, int *piped, struct sh_bufio **out)
{
	struct tok t;
	int k;

	*piped = 0;
	*out = NULL;
	lex_peek(c, &t);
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
		syntax_error(c, &t);
		return;
	}
	parse_simple(c, ex, in, piped, out);
	return;
chkpipe:
	lex_peek(c, &t);
	if (t.type == T_PIPE) {
		*piped = 1;
		if (RUN(c, ex))
			*out = bufio_new(SH_CAPTURE_MAX);
	}
}

/* pipes run sequentially: each stage's output is collected in memory and
 * becomes the next stage's input.
 */
static void parse_pipeline(struct sh_ctx *c, int ex)
{
	struct sh_bufio *in = NULL, *out;
	int neg = 0, piped;
	struct tok t;

	lex_peek(c, &t);
	if (is_kw(&t, "!")) {
		lex_next(c, &t);
		neg = 1;
	}
	for (;;) {
		parse_command(c, ex, in ? &in->io : NULL, &piped, &out);
		if (in)
			sh_io_unref(&in->io);
		in = NULL;
		if (out && out->overflow)
			sh_eprintf(c, "pipe: output truncated\n");
		if (c->err || !piped) {
			if (out)
				sh_io_unref(&out->io);
			break;
		}
		lex_next(c, &t);
		skip_nl(c);
		in = out;
	}
	if (neg && RUN(c, ex))
		c->status = !c->status;
}

static void parse_and_or(struct sh_ctx *c, int ex)
{
	struct tok t;
	int run;

	parse_pipeline(c, ex);
	for (;;) {
		lex_peek(c, &t);
		if (c->err || (t.type != T_AND && t.type != T_OR))
			return;
		lex_next(c, &t);
		skip_nl(c);
		run = ex && (t.type == T_AND ? c->status == 0 : c->status != 0);
		parse_pipeline(c, run);
	}
}

static void parse_list(struct sh_ctx *c, int ex)
{
	struct tok t;

	for (;;) {
		for (;;) {
			lex_peek(c, &t);
			if (c->err)
				return;
			if (t.type != T_NL && t.type != T_SEMI)
				break;
			lex_next(c, &t);
		}
		if (is_terminator(&t))
			return;
		parse_and_or(c, ex);
		if (c->err)
			return;
		lex_peek(c, &t);
		if (t.type != T_SEMI && t.type != T_NL && t.type != T_AMP)
			return;
		lex_next(c, &t);
	}
}

/* ---- entry points ---- */

/* 1 if the stack used since the outermost exec_text() is over the limit */
int stack_low(struct sh_ctx *c)
{
	char here;
	unsigned long used;

	if (!c->stack_max || !c->stack_top)
		return 0;
	used = &here < c->stack_top ? c->stack_top - &here : &here - c->stack_top;
	return used > c->stack_max;
}

int exec_text(struct sh_ctx *c, const char *text, int len, int ex)
{
	struct sh_src src, *old = c->src;
	struct tok t;

	if (!c->depth)
		c->stack_top = (char *)&src;
	if (c->depth >= SH_MAX_DEPTH || stack_low(c)) {
		sh_eprintf(c, "nesting too deep\n");
		c->err = SH_EFATAL;
		return 1;
	}
	src.base = src.p = text;
	src.end = text + len;
	src.hd_op = src.hd_end = NULL;
	c->src = &src;
	c->depth++;
	parse_list(c, ex);
	if (!c->err) {
		lex_next(c, &t);
		if (t.type != T_EOF)
			syntax_error(c, &t);
	}
	c->depth--;
	c->src = old;
	return c->status;
}

/* dry run: returns 0, SH_EINCOMPLETE or SH_ESYNTAX (message printed) */
int sh_check(struct sh_ctx *c, const char *text, int len)
{
	int err;

	exec_text(c, text, len, 0);
	err = c->err;
	c->err = 0;
	return err;
}

char *sh_capture(struct sh_ctx *c, const char *p, int len, int *outlen)
{
	struct sh_bufio *b = bufio_new(SH_CAPTURE_MAX);
	struct sh_io *save = c->fd[1];
	int loops = c->loops;

	if (!b)
		return NULL;
	c->fd[1] = sh_io_ref(&b->io);
	c->loops = 0;
	exec_text(c, p, len, 1);
	/* "exec file" in it: the file runs in place of the rest, captured */
	sh_run_exec(c);
	/* the descriptor may have been changed by "exec" in the meantime */
	sh_io_unref(c->fd[1]);
	c->fd[1] = save;
	c->loops = loops;
	if (c->flow != FL_NONE)
		c->flow = FL_NONE;
	if (b->overflow)
		sh_eprintf(c, "$(..): output truncated\n");
	c->subst_status = c->status;
	return bufio_take(b, outlen);
}
