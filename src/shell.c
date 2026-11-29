/*
 * esh - contexts, command registry, REPL and script entry points.
 */
#include "sh_priv.h"

struct sh_cmd_table *sh_tables;

#ifdef SH_VERSION_H
#include SH_VERSION_H
const char *sh_version = ESH_VERSION;
#else
const char *sh_version;
#endif

void sh_register(struct sh_cmd_table *t)
{
	struct sh_cmd_table *p;

	for (p = sh_tables; p; p = p->next)
		if (p == t)
			return;
	t->next = sh_tables;
	sh_tables = t;
}

const struct sh_cmd *sh_find_cmd(const char *name)
{
	struct sh_cmd_table *t;
	int i;

	for (t = sh_tables; t; t = t->next)
		for (i = 0; i < t->count; i++)
			if (!strcmp(t->cmds[i].name, name))
				return &t->cmds[i];
	return NULL;
}

void sh_help(struct sh_ctx *c, const struct sh_cmd *cmd, int usage)
{
	int (*pr)(struct sh_ctx *, const char *, ...) = usage ? sh_eprintf : sh_printf;
	int i;

	pr(c, "%s%s\n", usage ? "usage: " : "", cmd->help ? cmd->help : cmd->name);
	for (i = 0; i < cmd->nsub; i++)
		pr(c, "  %s %s\n", cmd->name, cmd->sub[i].help ? cmd->sub[i].help : cmd->sub[i].name);
}

int sh_usage(struct sh_ctx *c, const char *name)
{
	const struct sh_cmd *cmd = sh_find_cmd(name);

	if (cmd)
		sh_help(c, cmd, 1);
	else
		sh_eprintf(c, "usage: %s\n", name);
	return 2;
}

int sh_subcmd(struct sh_ctx *c, int argc, char **argv)
{
	const struct sh_cmd *cmd = sh_find_cmd(argv[0]);
	int i;

	if (!cmd)
		return 2;
	if (argc > 1) {
		for (i = 0; i < cmd->nsub; i++)
			if (!strcmp(cmd->sub[i].name, argv[1]))
				return cmd->sub[i].fn(c, argc - 1, argv + 1);
		if (!strcmp(argv[1], "help")) {
			sh_help(c, cmd, 0);
			return 0;
		}
		sh_eprintf(c, "%s: unknown sub-command '%s'\n", argv[0], argv[1]);
	}
	sh_help(c, cmd, 1);
	return 2;
}

static void core_init(void)
{
	static int done;

	if (done)
		return;
	done = 1;
#if SH_NET
	sh_register(&sh_http_cmds);
	sh_register(&sh_net_cmds);
#endif
#if SH_EDIT
	sh_register(&sh_edit_cmds);
#endif
#if SH_DISP
	sh_register(&sh_disp_cmds);
#endif
#if SH_CLOCK
	sh_register(&sh_time_cmds);
#endif
#if SH_XMODEM
	sh_register(&sh_xmodem_cmds);
#endif
#if SH_JSON
	sh_register(&sh_json_cmds);
#endif
#if SH_KV
	sh_register(&sh_kv_cmds);
#endif
	sh_register(&sh_file_cmds);
	sh_register(&sh_core_cmds);
}

struct sh_ctx *sh_new(struct sh_stream *con)
{
	struct sh_ctx *c;
	int i;

	core_init();
	c = sh_malloc(sizeof(*c));
	if (!c)
		return NULL;
	memset(c, 0, sizeof(*c));
	c->con = con;
	sh_io_init(&c->conio.io, &sh_conio_ops);
	c->conio.c = c;
	for (i = 0; i < 3; i++)
		c->fd[i] = sh_io_ref(&c->conio.io);
	c->frame = &c->root;
	c->rnd = port_ms() * 2654435761UL + 1;
	c->last_poll = port_ms();
	sh_setvar(c, "IFS", " \t\n");
	sh_setvar(c, "PS1", "$ ");
	sh_setvar(c, "PS2", "> ");
	return c;
}

static void exec_drop(struct sh_ctx *c);

void sh_destroy(struct sh_ctx *c)
{
	int i;

	if (!c)
		return;
	for (i = 0; i < SH_MAX_FD; i++)
		sh_fd_set(c, i, NULL);
	vars_free(c);
	sh_free(c->cin);
	exec_drop(c);
	sh_free(c->root.owned);
	sh_free(c->arg0);
	sh_free(c);
}

void sh_set_args(struct sh_ctx *c, const char *arg0, int argc, char **argv)
{
	char **v, *p;
	int i, size;

	if (arg0) {
		sh_free(c->arg0);
		c->arg0 = sh_strdup(arg0);
	}
	/* one block: pointer array followed by the strings */
	size = (argc + 1) * sizeof(char *);
	for (i = 0; i < argc; i++)
		size += strlen(argv[i]) + 1;
	v = sh_malloc(size);
	if (!v)
		return;
	p = (char *)(v + argc + 1);
	for (i = 0; i < argc; i++) {
		v[i] = p;
		strcpy(p, argv[i]);
		p += strlen(p) + 1;
	}
	v[argc] = NULL;
	sh_free(c->frame->owned);
	c->frame->owned = v;
	c->argc = argc;
	c->argv = v;
}

void sh_set_notfound(struct sh_ctx *c, sh_cmd_fn fn) { c->notfound = fn; }
void sh_set_user(struct sh_ctx *c, void *user) { c->user = user; }
void sh_set_stack(struct sh_ctx *c, unsigned long bytes) { c->stack_max = bytes; }
void *sh_user(struct sh_ctx *c) { return c->user; }
struct sh_stream *sh_console(struct sh_ctx *c) { return c->con; }
int sh_exited(struct sh_ctx *c) { return c->flow == FL_EXIT; }
int sh_status(struct sh_ctx *c) { return c->status; }

/* polls the console for ^C at most every 50ms; other keys are kept */
int sh_break(struct sh_ctx *c)
{
	unsigned long now;
	int ch;

	if (c->brk)
		return 1;
	now = port_ms();
	if (now - c->last_poll < 50)
		return 0;
	c->last_poll = now;
	port_yield();
	if (!(c->con->flags & SH_STREAM_TTY))
		return 0;
	while (c->ta_len < (int)sizeof(c->ta)) {
		ch = c->con->getch(c->con, 0);
		if (ch < 0)
			break;
		if (ch == 3) {
			c->brk = BRK_PENDING;
			c->ta_len = 0;
			return 1;
		}
		c->ta[c->ta_len++] = ch;
	}
	return 0;
}

/* the pending "exec" forgotten */
static void exec_drop(struct sh_ctx *c)
{
	sh_free(c->exec_s);
	sh_free(c->exec_argv);
	if (c->exec_fn)
		func_release(c, c->exec_fn);
	c->exec_s = NULL;
	c->exec_fn = NULL;
	c->exec_argv = NULL;
	if (c->flow == FL_EXEC)
		c->flow = FL_NONE;
}

/* resets the error state after a top-level execution, returns the status */
int sh_finish(struct sh_ctx *c)
{
	if (c->err == SH_EINTR || c->brk) {
		if (c->brk != BRK_ECHOED)
			sh_eprintf(c, "^C\n");
		c->status = 130;
	} else if (c->err == SH_EINCOMPLETE) {
		sh_eprintf(c, "syntax error: unexpected end of file\n");
		c->status = 2;
	} else if (c->err) {
		if (!c->status)
			c->status = c->err == SH_ESYNTAX ? 2 : 1;
	}
	c->err = 0;
	c->brk = BRK_NONE;
	/* unread console input is not handed to the next command */
	c->cin_len = c->cin_pos = 0;
	c->nest = 0;
	c->loops = 0;
	exec_drop(c);
	if (c->flow != FL_EXIT)
		c->flow = FL_NONE;
	return c->status;
}

int sh_run(struct sh_ctx *c, const char *text, int len)
{
	int r = sh_check(c, text, len);

	if (r) {
		c->err = r;
		c->status = 2;
		return sh_finish(c);
	}
	exec_text(c, text, len, 1);
	sh_run_exec(c);
	return sh_finish(c);
}

int sh_load_script(struct sh_ctx *c, const char *name, struct sh_strbuf *b, int check)
{
	struct sh_io *io = sh_file_open(c, name, "r");
	int ch, r;

	b->s = NULL;
	b->len = b->cap = 0;
	if (!io) {
		sh_eprintf(c, "%s: cannot open\n", name);
		return 1;
	}
	while ((ch = sh_io_getc(io, -1)) >= 0) {
		if (b->len >= SH_SCRIPT_MAX) {
			sh_eprintf(c, "%s: file too large\n", name);
			sh_io_unref(io);
			sb_free(b);
			return 1;
		}
		sb_addc(b, ch);
	}
	sh_io_unref(io);
	sb_str(b);
	r = check ? sh_check(c, b->s, b->len) : 0;
	if (r) {
		if (r == SH_EINCOMPLETE)
			sh_eprintf(c, "%s: unexpected end of file\n", name);
		sb_free(b);
		return 2;
	}
	return 0;
}


/* b's text (taken over) or the function fn, and a copy of the
 * arguments, made the pending "exec", which unwinds functions and loops
 * (FL_EXEC); 0, or 1 out of memory
 */
int sh_set_exec(struct sh_ctx *c, struct sh_strbuf *b, struct sh_func *fn, int argc, char **argv)
{
	int i, n = (argc + 1) * sizeof(char *);
	char *p;

	for (i = 0; i < argc; i++)
		n += strlen(argv[i]) + 1;
	exec_drop(c);
	c->exec_argv = argc ? sh_malloc(n) : NULL;
	if (argc && !c->exec_argv) {
		if (b)
			sb_free(b);
		return 1;
	}
	p = (char *)(c->exec_argv + argc + 1);
	for (i = 0; i < argc; i++) {
		c->exec_argv[i] = p;
		strcpy(p, argv[i]);
		p += strlen(p) + 1;
	}
	if (argc)
		c->exec_argv[argc] = NULL;
	c->exec_argc = argc;
	if (fn) {
		fn->refs++;
		c->exec_fn = fn;
	} else {
		c->exec_s = sb_str(b);
		c->exec_len = b->len;
	}
	c->flow = FL_EXEC;
	return 0;
}

void sh_run_exec(struct sh_ctx *c)
{
	int sargc = c->argc;
	char **sargv = c->argv, **argv, **held = NULL;
	struct sh_func *fn;
	char *text;

	/* the script may itself "exec" another one */
	while (c->flow == FL_EXEC && !c->err) {
		fn = c->exec_fn;
		if (fn) {
			/* a function: called as usual (its own arguments and
			 * locals), at the level of the text which ended
			 */
			argv = c->exec_argv;
			c->exec_fn = NULL;
			c->exec_argv = NULL;
			c->flow = FL_NONE;
			sh_call_func(c, fn, c->exec_argc, argv);
			func_release(c, fn);
			sh_free(argv);
			continue;
		}
		text = c->exec_s;
		argv = c->exec_argv;
		c->exec_s = NULL;
		c->exec_argv = NULL;
		c->flow = FL_NONE;
		/* without arguments, it sees those of the script it replaces
		 * (held until replaced in turn)
		 */
		if (argv) {
			c->argc = c->exec_argc;
			c->argv = argv;
			sh_free(held);
			held = argv;
		}
		exec_text(c, text, c->exec_len, 1);
		if (c->flow == FL_RETURN)
			c->flow = FL_NONE;
		/* unchecked when loaded, its syntax error ends it like the
		 * level it replaced, not the callers (^C and fatal errors do)
		 */
		if (c->err == SH_ESYNTAX || c->err == SH_EINCOMPLETE) {
			if (c->err == SH_EINCOMPLETE)
				sh_eprintf(c, "syntax error: unexpected end of file\n");
			c->err = 0;
			c->status = 2;
		}
		sh_free(text);
	}
	c->argc = sargc;
	c->argv = sargv;
	sh_free(held);
	exec_drop(c);
}

int sh_source(struct sh_ctx *c, const char *name, int argc, char **argv)
{
	struct sh_strbuf b;
	int sargc = c->argc;
	char **sargv = c->argv;

	c->status = sh_load_script(c, name, &b, 1);
	if (c->status)
		return c->status;
	if (argc > 0) {
		c->argc = argc;
		c->argv = argv;
	}
	exec_text(c, b.s, b.len, 1);
	sb_free(&b);
	if (c->flow == FL_RETURN)
		c->flow = FL_NONE;
	/* "exec" in the file: its script goes on in its place */
	sh_run_exec(c);
	c->argc = sargc;
	c->argv = sargv;
	return c->status;
}

int sh_repl(struct sh_ctx *c)
{
	struct sh_strbuf acc = { NULL, 0, 0 };
	int tty = c->con->flags & SH_STREAM_TTY;
	const char *ps;
	char *line;
	int n, r;

	line = sh_malloc(SH_LINE_MAX);
	if (!line)
		return 1;
	while (c->flow != FL_EXIT) {
		ps = sh_getvar(c, acc.len ? "PS2" : "PS1");
		n = sh_readline(c, ps ? ps : "", line, SH_LINE_MAX, NULL);
		if (n == -2) {
			acc.len = 0;
			continue;
		}
		if (n < 0) {
			if (acc.len) {
				sh_eprintf(c, "syntax error: unexpected end of file\n");
				c->status = 2;
			}
			break;
		}
		if (tty)
			hist_add(c, line);
		sb_add(&acc, line, n);
		sb_addc(&acc, '\n');
		r = sh_check(c, acc.s, acc.len);
		if (r == SH_EINCOMPLETE && acc.len < SH_SCRIPT_MAX)
			continue;
		if (r == SH_EINCOMPLETE)
			sh_eprintf(c, "input too long\n");
		if (!r) {
			exec_text(c, acc.s, acc.len, 1);
			sh_run_exec(c);
			sh_finish(c);
		} else
			c->status = 2;
		acc.len = 0;
	}
	sb_free(&acc);
	sh_free(line);
	return c->status;
}
