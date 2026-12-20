/*
 * esh - contexts, command registry, REPL and script entry points.
 */
#include "sh_priv.h"
#include "espux_proc.h"

struct esh_cmd_table *esh_tables;

#ifdef ESH_VERSION_H
#include ESH_VERSION_H
const char *esh_version = ESH_VERSION;
#ifdef ESH_BUILD
const char *esh_build = ESH_BUILD;
#else
const char *esh_build;
#endif
#else
const char *esh_version;
const char *esh_build;
#endif

void esh_register(struct esh_cmd_table *t)
{
	struct esh_cmd_table *p;

	for (p = esh_tables; p; p = p->next)
		if (p == t)
			return;
	t->next = esh_tables;
	esh_tables = t;
}

const struct esh_cmd *esh_find_cmd(const char *name)
{
	struct esh_cmd_table *t;
	int i;

	for (t = esh_tables; t; t = t->next)
		for (i = 0; i < t->count; i++)
			if (!strcmp(t->cmds[i].name, name))
				return &t->cmds[i];
	return NULL;
}

void esh_help(struct esh_ctx *c, const struct esh_cmd *cmd, int usage)
{
	int (*pr)(struct esh_ctx *, const char *, ...) = usage ? esh_eprintf : esh_printf;
	int i;

	pr(c, "%s%s\n", usage ? "usage: " : "", cmd->help ? cmd->help : cmd->name);
	for (i = 0; i < cmd->nsub; i++)
		pr(c, "  %s %s\n", cmd->name, cmd->sub[i].help ? cmd->sub[i].help : cmd->sub[i].name);
}

int esh_usage(struct esh_ctx *c, const char *name)
{
	const struct esh_cmd *cmd = esh_find_cmd(name);

	if (cmd)
		esh_help(c, cmd, 1);
	else
		esh_eprintf(c, "usage: %s\n", name);
	return 2;
}

int esh_subcmd(struct esh_ctx *c, int argc, char **argv)
{
	const struct esh_cmd *cmd = esh_find_cmd(argv[0]);
	int i;

	if (!cmd)
		return 2;
	if (argc > 1) {
		for (i = 0; i < cmd->nsub; i++)
			if (!strcmp(cmd->sub[i].name, argv[1]))
				return cmd->sub[i].fn(c, argc - 1, argv + 1);
		if (!strcmp(argv[1], "help")) {
			esh_help(c, cmd, 0);
			return 0;
		}
		esh_eprintf(c, "%s: unknown sub-command '%s'\n", argv[0], argv[1]);
	}
	esh_help(c, cmd, 1);
	return 2;
}

static void core_init(void)
{
	static int done;

	if (done)
		return;
	done = 1;
#if ESH_NET
	esh_register(&esh_http_cmds);
	esh_register(&esh_net_cmds);
#if ESH_OTA
	esh_register(&esh_ota_cmds);
#endif
#endif
#if ESH_EDIT
	esh_register(&esh_edit_cmds);
#endif
#if ESH_DISP
	esh_register(&esh_disp_cmds);
#endif
#if ESH_CLOCK
	esh_register(&esh_time_cmds);
#endif
#if ESH_XMODEM
	esh_register(&esh_xmodem_cmds);
#endif
#if ESH_JSON
	esh_register(&esh_json_cmds);
#endif
#if ESH_KV
	esh_register(&esh_kv_cmds);
#endif
	esh_register(&esh_file_cmds);
	esh_register(&esh_core_cmds);
}

void esh_set_name(struct esh_ctx *c, const char *name)
{
	strncpy(c->name, name, sizeof(c->name) - 1);
	c->name[sizeof(c->name) - 1] = 0;
	if (c->attached)
		ux_proc_set_name(c->name);
}

/* c's task joins the processes as c first runs something, there: the
 * task which made c may not be the one which runs it ("&", "httpd -b"),
 * and some code makes its own tasks for shells (ebasic's SHELL). A
 * program's shell joins its caller's, the same task: one process.
 */
static void attach(struct esh_ctx *c)
{
	if (c->attached || ux_proc_attach(c->name) < 0)
		return;
	c->attached = 1;
	/* what "ps" compares the most it used with */
	if (c->stack_max)
		ux_proc_set_stack(c->stack_max + ESH_STACK_RESERVE);
}

/* a signal read (the boards' "kill"): a hang up ends the shell, and the
 * caller of the program it runs; 1 if it is one at all
 */
static int signalled(struct esh_ctx *c, int sig)
{
	if (sig == UX_SIGHUP)
		for (; c; c = c->up)
			c->hup = 1;
	return sig != 0;
}

int esh_signalled(struct esh_ctx *c)
{
	return signalled(c, ux_proc_pending());
}

/* what c runs, for "ps": the first line of text (len bytes), "" for
 * nothing; shown as its process's
 */
static void set_running(struct esh_ctx *c, const char *text, int len)
{
	const char *e = text + len, *nl;
	int n = 0, max = sizeof(c->running) - 1;

	/* a file's comments ("#!esh"...) say less than its first command */
	while (text < e && (*text == '#' || *text == '\n') &&
	       (nl = memchr(text, '\n', e - text)) && nl + 1 < e) {
		len -= nl + 1 - text;
		text = nl + 1;
	}
	while (n < len && n < max && text[n] != '\n') {
		c->running[n] = text[n];
		n++;
	}
	c->running[n] = 0;
	if (c->attached)
		ux_proc_set_running(n ? c->running : NULL, n);
}

void esh_show_running(struct esh_ctx *c, int argc, char **argv)
{
	char buf[sizeof(c->running)];
	int i, n = 0, l;

	for (i = 0; i < argc && n < (int)sizeof(buf) - 1; i++) {
		if (i)
			buf[n++] = ' ';
		l = strlen(argv[i]);
		if (l > (int)sizeof(buf) - 1 - n)
			l = sizeof(buf) - 1 - n;
		memcpy(buf + n, argv[i], l);
		n += l;
	}
	set_running(c, buf, n);
}

/* ---- "&" ---- */

/* the background's input and output: closed */
static int bg_getch(struct esh_stream *s, int timeout_ms)
{
	(void)s, (void)timeout_ms;
	return ESH_EOF;
}

static int bg_write(struct esh_stream *s, const void *buf, int len)
{
	(void)s, (void)buf;
	return len;
}

static struct esh_stream bg_stream = { bg_getch, bg_write, NULL, 0, NULL, NULL, NULL };

/* the processes of "&" running, ids + 1 (0: a free slot, -1: one
 * starting), under esh_port_lock(): ESH_MAX_BG at once
 */
static long bg_ids[ESH_MAX_BG];

struct bg_job {
	struct esh_ctx *c;
	int len;
	char text[];
};

/* the jobs which ended leave their slot: on Linux reaped (no zombies),
 * on the boards gone from the processes
 */
void esh_bg_reap(void)
{
	long id;
	int i, st;

	esh_port_lock(1);
	while (ux_proc_reap(&id, &st) > 0)
		for (i = 0; i < ESH_MAX_BG; i++)
			if (bg_ids[i] == id + 1)
				bg_ids[i] = 0;
	for (i = 0; i < ESH_MAX_BG; i++)
		if (bg_ids[i] > 0 && ux_proc_kill(bg_ids[i] - 1, 0) != UX_OK)
			bg_ids[i] = 0;
	esh_port_lock(0);
}

static int bg_task(void *arg)
{
	struct bg_job *j = arg;
	int st;

	st = esh_run(j->c, j->text, j->len);
	esh_destroy(j->c);
	esh_free(j);
	return st;
}

/* "text &": run by a shell of its own in a process of its own (a task
 * on the boards, a forked copy on Unix), with a copy of the caller's
 * variables, functions and directory, input and output closed; listed
 * by "ps" as "bg", stopped by "kill", ending with the text. ESH_MAX_BG
 * of them at once.
 */
int esh_run_bg(struct esh_ctx *c, const char *text, int len)
{
	const char *why = "out of memory";
	struct bg_job *j;
	long id;
	int i;

	esh_bg_reap();
	esh_port_lock(1);
	for (i = 0; i < ESH_MAX_BG && bg_ids[i]; i++)
		;
	/* held while the job starts */
	if (i < ESH_MAX_BG)
		bg_ids[i] = -1;
	esh_port_lock(0);
	if (i == ESH_MAX_BG) {
		esh_eprintf(c, "&: too many jobs\n");
		return 1;
	}
	j = esh_malloc(sizeof(*j) + len + 1);
	if (j && !(j->c = esh_port_bg_shell(&bg_stream)))
		why = "no background here";
	else if (j && !esh_copy_env(j->c, c)) {
		esh_set_name(j->c, "bg");
		memcpy(j->text, text, len);
		j->text[len] = 0;
		j->len = len;
		id = esh_port_spawn("bg", bg_task, j, 0);
		if (id >= 0) {
			esh_port_lock(1);
			bg_ids[i] = id + 1;
			esh_port_lock(0);
#ifndef UX_BOARD
			/* the job runs on a copy of them */
			esh_destroy(j->c);
			esh_free(j);
#endif
			return 0;
		}
		/* a task's stack refused, a full table, or no processes */
		why = "no room for a process, or no background here";
	}
	if (j && j->c)
		esh_destroy(j->c);
	esh_free(j);
	esh_port_lock(1);
	bg_ids[i] = 0;
	esh_port_lock(0);
	esh_eprintf(c, "&: %s\n", why);
	return 1;
}

/* a top-level command line starting: a "kill" sent while the shell ran
 * nothing is forgotten, else it cut that line short; not for a
 * program's (depth > 0), which a "kill" just sent to its caller's line
 * must stop
 */
static void begin(struct esh_ctx *c, const char *text, int len)
{
	int sig;

	attach(c);
	if (!c->depth) {
		/* a hang up is never forgotten */
		sig = ux_proc_pending();
		if (sig == UX_SIGHUP)
			signalled(c, sig);
		esh_bg_reap();
	}
	set_running(c, text, len);
}

struct esh_ctx *esh_new(struct esh_stream *con)
{
	struct esh_ctx *c;
	int i;

	core_init();
	c = esh_malloc(sizeof(*c));
	if (!c)
		return NULL;
	memset(c, 0, sizeof(*c));
	c->con = con;
	esh_io_init(&c->conio.io, &esh_conio_ops);
	c->conio.c = c;
	for (i = 0; i < 3; i++)
		c->fd[i] = esh_io_ref(&c->conio.io);
	c->frame = &c->root;
	c->rnd = esh_port_ms() * 2654435761UL + 1;
	c->last_poll = esh_port_ms();
	esh_setvar(c, "IFS", " \t\n");
	esh_setvar(c, "PS1", "$ ");
	esh_setvar(c, "PS2", "> ");
	esh_set_name(c, "shell");
	return c;
}

static void exec_drop(struct esh_ctx *c);

void esh_destroy(struct esh_ctx *c)
{
	int i;

	if (!c)
		return;
	/* in the task which ran it */
	if (c->attached)
		ux_proc_detach();
	for (i = 0; i < ESH_MAX_FD; i++)
		esh_fd_set(c, i, NULL);
#if ESH_DISP
	esh_disp_release(c);
#endif
	esh_vars_free(c);
	esh_free(c->cin);
	exec_drop(c);
	esh_free(c->root.owned);
	esh_free(c->arg0);
	esh_free(c);
}

void esh_set_args(struct esh_ctx *c, const char *arg0, int argc, char **argv)
{
	char **v, *p;
	int i, size;

	if (arg0) {
		esh_free(c->arg0);
		c->arg0 = esh_strdup(arg0);
	}
	/* one block: pointer array followed by the strings */
	size = (argc + 1) * sizeof(char *);
	for (i = 0; i < argc; i++)
		size += strlen(argv[i]) + 1;
	v = esh_malloc(size);
	if (!v)
		return;
	p = (char *)(v + argc + 1);
	for (i = 0; i < argc; i++) {
		v[i] = p;
		strcpy(p, argv[i]);
		p += strlen(p) + 1;
	}
	v[argc] = NULL;
	esh_free(c->frame->owned);
	c->frame->owned = v;
	c->argc = argc;
	c->argv = v;
}

void esh_set_notfound(struct esh_ctx *c, esh_cmd_fn fn) { c->notfound = fn; }
void esh_set_user(struct esh_ctx *c, void *user) { c->user = user; }
void esh_set_stack(struct esh_ctx *c, unsigned long bytes) { c->stack_max = bytes; }
void *esh_user(struct esh_ctx *c) { return c->user; }
struct esh_stream *esh_console(struct esh_ctx *c) { return c->con; }
int esh_exited(struct esh_ctx *c) { return c->flow == FL_EXIT; }
int esh_hungup(struct esh_ctx *c) { return c->hup; }
int esh_status(struct esh_ctx *c) { return c->status; }

/* polls the console for ^C at most every 50ms; other keys are kept */
void esh_wait(struct esh_ctx *c, unsigned long ms)
{
	struct esh_stream *s = c->con;

	if (s->wait)
		s->wait(s, ms > 0x40000000UL ? 0x40000000 : (int)ms);
	else
		esh_port_sleep_ms(ms > 50 ? 50 : ms);
	/* what woke it is looked at now */
	c->last_poll = esh_port_ms() - 50;
}

int esh_break(struct esh_ctx *c)
{
	unsigned long now;
	int ch, n;

	if (c->brk)
		return 1;
	now = esh_port_ms();
	if (now - c->last_poll < 50)
		return 0;
	c->last_poll = now;
	esh_port_yield();
	/* "kill" (the boards): as a ^C, also for a program run by the shell
	 * killed, in the same task
	 */
	if (esh_signalled(c)) {
		c->brk = BRK_PENDING;
		return 1;
	}
	if (!(c->con->flags & ESH_STREAM_TTY))
		return 0;
	/* all that came: past what the type-ahead holds, keys are dropped
	 * but still read, else a ^C behind them was never seen (a few Enters
	 * typed while a script ran made it deaf to ^C for good). Bounded, in
	 * case keys come faster than they are read.
	 */
	for (n = 0; n < 256; n++) {
		ch = c->con->getch(c->con, 0);
		/* the connection lost (telnet): as a ^C, else what ran there
		 * went on for nobody, unstoppable, holding the session
		 */
		if (ch == ESH_EOF) {
			c->brk = BRK_PENDING;
			c->ta_len = 0;
			return 1;
		}
		if (ch < 0)
			break;
		if (ch == 3) {
			c->brk = BRK_PENDING;
			c->ta_len = 0;
			return 1;
		}
		if (c->ta_len < (int)sizeof(c->ta))
			c->ta[c->ta_len++] = ch;
	}
	return 0;
}

/* the pending "exec" forgotten */
static void exec_drop(struct esh_ctx *c)
{
	esh_free(c->exec_s);
	esh_free(c->exec_argv);
	if (c->exec_fn)
		esh_func_release(c, c->exec_fn);
	c->exec_s = NULL;
	c->exec_fn = NULL;
	c->exec_argv = NULL;
	if (c->flow == FL_EXEC)
		c->flow = FL_NONE;
}

/* resets the error state after a top-level execution, returns the status */
int esh_finish(struct esh_ctx *c)
{
	if (c->err == ESH_EINTR || c->brk) {
		if (c->brk != BRK_ECHOED)
			esh_eprintf(c, "^C\n");
		c->status = 130;
	} else if (c->err == ESH_EINCOMPLETE) {
		esh_eprintf(c, "syntax error: unexpected end of file\n");
		c->status = 2;
	} else if (c->err) {
		if (!c->status)
			c->status = c->err == ESH_ESYNTAX ? 2 : 1;
	}
	c->err = 0;
	c->brk = BRK_NONE;
	/* hung up: the line stopped, the shell ends */
	if (c->hup)
		c->flow = FL_EXIT;
	set_running(c, "", 0);
	/* unread console input is not handed to the next command */
	c->cin_len = c->cin_pos = 0;
	c->nest = 0;
	c->loops = 0;
	exec_drop(c);
	if (c->flow != FL_EXIT)
		c->flow = FL_NONE;
	return c->status;
}

/* a loaded file's syntax error, found as it runs (files are not checked
 * first, as with other shells: what follows an "exit" may be anything):
 * it ends the file, status 2, not its callers (^C and fatal errors do)
 */
static void syntax_over(struct esh_ctx *c, const char *name)
{
	if (c->err != ESH_ESYNTAX && c->err != ESH_EINCOMPLETE)
		return;
	if (c->err == ESH_EINCOMPLETE)
		esh_eprintf(c, "%s: unexpected end of file\n", name ? name : "syntax error");
	c->err = 0;
	c->status = 2;
}

/* text run by c, or b's (a loaded file's), shown by "ps" as argv's
 * words if given (a program, as typed), else as its first line
 */
static int run_as(struct esh_ctx *c, struct esh_strbuf *b, const char *text, int len,
                  int argc, char **argv)
{
	/* a file (b) is not checked first: its errors are found as it runs */
	int r = b ? 0 : esh_check(c, text, len);

	/* an "exit" of an earlier run or session is over */
	c->flow = FL_NONE;
	begin(c, text, len);
	if (argv)
		esh_show_running(c, argc, argv);
	if (r) {
		c->err = r;
		c->status = 2;
		return esh_finish(c);
	}
	/* a file's text (b): released as it runs */
	if (b) {
		esh_exec_buf(c, b);
		syntax_over(c, argv ? argv[0] : NULL);
	} else
		esh_exec_text(c, text, len, 1);
	esh_run_exec(c);
	return esh_finish(c);
}

int esh_run(struct esh_ctx *c, const char *text, int len)
{
	return run_as(c, NULL, text, len, 0, NULL);
}

/* 1 if the file name is an esh program: its first line starts with
 * "#!esh", or "#!/" and a path ending in "/esh" ("#!/esh",
 * "#!/usr/bin/esh"), then a blank or its end. "#!/bin/sh" is another
 * program's, which a port may still run (the Unix one).
 */
static int is_program(struct esh_ctx *c, const char *name)
{
	struct esh_io *io = esh_file_open(c, name, "r");
	char line[64], *e;
	int ch, n = 0;

	if (!io)
		return 0;
	while (n < (int)sizeof(line) - 1 && (ch = esh_io_getc(io, -1)) >= 0 && ch != '\n')
		line[n++] = ch;
	esh_io_unref(io);
	line[n] = 0;
	if (n < 5 || line[0] != '#' || line[1] != '!')
		return 0;
	for (e = line + 2; *e && *e != ' ' && *e != '\t' && *e != '\r'; e++)
		;
	if (e - line == 5)
		return !strncmp(line + 2, "esh", 3);
	return line[2] == '/' && !strncmp(e - 4, "/esh", 4);
}

/* argv[0], a file starting with "#!" for esh, run as a program: in a
 * shell of its own on the same console and in the same task, with
 * fresh variables and functions, the caller's directory, time zone and
 * redirected descriptors, and its own arguments; it ends with the file.
 * It nests as a function call would, on the caller's stack. -1 if argv[0] is no
 * such file; else its status, a ^C ending the caller's command too.
 */
int esh_run_program(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_strbuf b;
	struct esh_ctx *p;
	const char *tz;
	int i, st;

	if (!is_program(c, argv[0]))
		return -1;
	if (esh_load_script(c, argv[0], &b))
		return 1;
	p = esh_new(c->con);
	if (!p) {
		esh_sb_free(&b);
		esh_eprintf(c, "%s: out of memory\n", argv[0]);
		return 1;
	}
	esh_set_name(p, argv[0]);
	p->up = c;
	p->notfound = c->notfound;
	memcpy(p->cwd, c->cwd, sizeof(p->cwd));
	if ((tz = esh_getvar(c, "TZ")))
		esh_setvar(p, "TZ", tz);
	for (i = 0; i < 3; i++)
		if (c->fd[i] && c->fd[i] != &c->conio.io)
			esh_fd_set(p, i, c->fd[i]);
	/* the same task: nested as a call, with the caller's stack */
	p->depth = c->depth;
	p->stack_top = c->stack_top;
	p->stack_max = c->stack_max;
	esh_set_args(p, argv[0], argc - 1, argv + 1);
	st = run_as(p, &b, b.s, b.len, argc, argv);
	esh_sb_free(&b);
	/* a ^C stops the caller too: it was told already */
	if (st == 130 && !c->brk)
		c->brk = BRK_ECHOED;
	esh_destroy(p);
	/* the task's process shows the caller's line again */
	if (c->attached)
		ux_proc_set_running(c->running[0] ? c->running : NULL, strlen(c->running));
	return st;
}

int esh_load_script(struct esh_ctx *c, const char *name, struct esh_strbuf *b)
{
	struct esh_io *io = esh_file_open(c, name, "r");
	char path[ESH_PATH_MAX];
	long size;
	int ch;

	b->s = NULL;
	b->len = b->cap = 0;
	if (!io) {
		esh_eprintf(c, "%s: cannot open\n", name);
		return 1;
	}
	/* one block of the file's size: growing by doubling, a 7 kB script
	 * needed 4 kB and 8 kB at once, too much for a small board's heap
	 */
	if (esh_path(c, name, path, sizeof(path)) && !esh_port_fs_stat(path, &size) &&
	    size > 0 && size <= ESH_SCRIPT_MAX && esh_sb_reserve(b, size)) {
		esh_eprintf(c, "%s: out of memory\n", name);
		esh_io_unref(io);
		return 1;
	}
	while ((ch = esh_io_getc(io, -1)) >= 0) {
		if (b->len >= ESH_SCRIPT_MAX) {
			esh_eprintf(c, "%s: file too large\n", name);
			esh_io_unref(io);
			esh_sb_free(b);
			return 1;
		}
		/* a script cut short where memory ran out would only fail
		 * later as a syntax error
		 */
		if (esh_sb_addc(b, ch)) {
			esh_eprintf(c, "%s: out of memory\n", name);
			esh_io_unref(io);
			esh_sb_free(b);
			return 1;
		}
	}
	esh_io_unref(io);
	esh_sb_str(b);
#if ESH_COMPACT
	/* kept as the parser needs it */
	esh_compact(c, b);
#endif
	return 0;
}



/* b's text (taken over) or the function fn, and a copy of the
 * arguments, made the pending "exec", which unwinds functions and loops
 * (FL_EXEC); 0, or 1 out of memory
 */
int esh_set_exec(struct esh_ctx *c, struct esh_strbuf *b, struct esh_func *fn, int argc, char **argv)
{
	int i, n = (argc + 1) * sizeof(char *);
	char *p;

	for (i = 0; i < argc; i++)
		n += strlen(argv[i]) + 1;
	exec_drop(c);
	c->exec_argv = argc ? esh_malloc(n) : NULL;
	if (argc && !c->exec_argv) {
		if (b)
			esh_sb_free(b);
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
		c->exec_s = esh_sb_str(b);
		c->exec_len = b->len;
	}
	c->flow = FL_EXEC;
	return 0;
}

void esh_run_exec(struct esh_ctx *c)
{
	struct esh_strbuf tb;
	int sargc = c->argc;
	char **sargv = c->argv, **argv, **held = NULL;
	struct esh_func *fn;
	int done = 0;
	char *text;

	/* the script may itself "exec" another one */
	while (c->flow == FL_EXEC && !c->err) {
		done = 1;
		fn = c->exec_fn;
		if (fn) {
			/* a function: called as usual (its own arguments and
			 * locals), at the level of the text which ended
			 */
			argv = c->exec_argv;
			c->exec_fn = NULL;
			c->exec_argv = NULL;
			c->flow = FL_NONE;
			set_running(c, fn->name, strlen(fn->name));
			esh_call_func(c, fn, c->exec_argc, argv);
			esh_func_release(c, fn);
			esh_free(argv);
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
			esh_free(held);
			held = argv;
		}
		/* released as it runs: the buffer may move */
		tb.s = text;
		tb.len = c->exec_len;
		tb.cap = tb.len + 1;
		esh_exec_buf(c, &tb);
		text = tb.s;
		if (c->flow == FL_RETURN)
			c->flow = FL_NONE;
		syntax_over(c, NULL);
		esh_free(text);
	}
	c->argc = sargc;
	c->argv = sargv;
	esh_free(held);
	exec_drop(c);
	/* what "exec" ran replaced the shell, which ends with it, however
	 * it ended (^C, "kill" included): nothing it loaded is left behind
	 * in a shell going on. The console's makes a new shell.
	 */
	if (done)
		c->flow = FL_EXIT;
}

/* a file run as part of the command line going on ("."): its errors and
 * ^C are left to that command line
 */
int esh_source_file(struct esh_ctx *c, const char *name, int argc, char **argv)
{
	struct esh_strbuf b;
	int sargc = c->argc;
	char **sargv = c->argv;

	c->status = esh_load_script(c, name, &b);
	if (c->status)
		return c->status;
	if (argc > 0) {
		c->argc = argc;
		c->argv = argv;
	}
	esh_exec_buf(c, &b);
	esh_sb_free(&b);
	syntax_over(c, name);
	if (c->flow == FL_RETURN)
		c->flow = FL_NONE;
	/* "exec" in the file: its script goes on in its place */
	esh_run_exec(c);
	c->argc = sargc;
	c->argv = sargv;
	return c->status;
}

/* a file run on its own, like esh_run(): a port's autorun. The state it
 * leaves (a ^C, an error) is reset as after a command line, else the
 * next one found it: the first command typed did nothing and the ^C
 * came out after the next one.
 */
int esh_source(struct esh_ctx *c, const char *name, int argc, char **argv)
{
	c->flow = FL_NONE;
	begin(c, name, strlen(name));
	esh_source_file(c, name, argc, argv);
	return esh_finish(c);
}

int esh_repl(struct esh_ctx *c)
{
	struct esh_strbuf acc = { NULL, 0, 0 };
	int tty = c->con->flags & ESH_STREAM_TTY;
	const char *ps;
	char *line;
	int n, r;

	line = esh_malloc(ESH_LINE_MAX);
	if (!line)
		return 1;
	/* a new session after "exit" */
	c->flow = FL_NONE;
	/* listed, and reached by "kill", at its prompt already */
	attach(c);
	while (c->flow != FL_EXIT) {
#if ESH_DISP
		/* a hold never outlives its command line, nor autorun */
		esh_disp_release(c);
#endif
		ps = esh_getvar(c, acc.len ? "PS2" : "PS1");
		n = esh_readline(c, ps ? ps : "", line, ESH_LINE_MAX, NULL);
		if (n == -2) {
			acc.len = 0;
			continue;
		}
		if (n < 0) {
			if (acc.len) {
				esh_eprintf(c, "syntax error: unexpected end of file\n");
				c->status = 2;
			}
			break;
		}
		if (tty)
			esh_hist_add(c, line);
		esh_sb_add(&acc, line, n);
		esh_sb_addc(&acc, '\n');
		r = esh_check(c, acc.s, acc.len);
		if (r == ESH_EINCOMPLETE && acc.len < ESH_SCRIPT_MAX)
			continue;
		if (r == ESH_EINCOMPLETE)
			esh_eprintf(c, "input too long\n");
		if (!r) {
			begin(c, acc.s, acc.len);
			esh_exec_text(c, acc.s, acc.len, 1);
			esh_run_exec(c);
			esh_finish(c);
		} else
			c->status = 2;
		acc.len = 0;
	}
	esh_sb_free(&acc);
	esh_free(line);
	return c->status;
}

/* ---- "ps" ---- */

static void stack_kb(char *buf, int size, long bytes)
{
	esh_snprintf(buf, size, "%ld.%ldk", bytes / 1024, bytes % 1024 * 10 / 1024);
}

static int ps_row(const struct ux_proc *p, void *arg)
{
	struct esh_ctx *c = arg;
	char parent[12], used[12], size[12], stack[24];

	if (p->parent >= 0)
		esh_snprintf(parent, sizeof(parent), "%ld", p->parent);
	else
		strcpy(parent, "-");
	/* the most used of its stack, of its size: what "ps" can tell of
	 * the boards' RAM
	 */
	if (p->stack > 0 && p->stack_used >= 0) {
		stack_kb(used, sizeof(used), p->stack_used);
		stack_kb(size, sizeof(size), p->stack);
		esh_snprintf(stack, sizeof(stack), "%s/%s", used, size);
	} else
		strcpy(stack, "-");
	esh_printf(c, "%c %5ld %6s  %-23s %-11s %s\n", p->self ? '*' : ' ', p->id, parent,
	           p->name, stack, p->running[0] ? p->running : "-");
	return esh_break(c);
}

/* the processes: on the boards the shells, jobs and servers; on Linux
 * the system's, those with a command line
 */
void esh_procs_print(struct esh_ctx *c)
{
	esh_printf(c, "     ID PARENT  NAME                    STACK       RUNNING\n");
	ux_proc_list(ps_row, c);
}
