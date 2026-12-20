/*
 * esh - core builtins.
 */
#include "espux_proc.h"
#include "sh_priv.h"

static int c_true(struct esh_ctx *c, int argc, char **argv)
{
	(void)c; (void)argc; (void)argv;
	return 0;
}

static int c_false(struct esh_ctx *c, int argc, char **argv)
{
	(void)c; (void)argc; (void)argv;
	return 1;
}

/* writes b to stdout, reports errors (e.g. stdout closed or read-only) */
static int write_out(struct esh_ctx *c, const char *cmd, struct esh_strbuf *b)
{
	if (!b->len || esh_write(c, 1, esh_sb_str(b), b->len) == b->len)
		return 0;
	esh_eprintf(c, "%s: write error\n", cmd);
	return 1;
}

static int c_echo(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_strbuf b = { NULL, 0, 0 };
	int i = 1, nl = 1, esc = 0, first;
	const char *p;

	for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		for (p = argv[i] + 1; *p == 'n' || *p == 'e'; p++)
			;
		if (*p)
			break;
		for (p = argv[i] + 1; *p; p++) {
			if (*p == 'n')
				nl = 0;
			else
				esc = 1;
		}
	}
	for (first = i; i < argc; i++) {
		if (i > first)
			esh_sb_addc(&b, ' ');
		if (!esc)
			esh_sb_adds(&b, argv[i]);
		else if (esh_unescape(argv[i], &b)) {
			nl = 0;
			break;
		}
	}
	if (nl)
		esh_sb_addc(&b, '\n');
	i = write_out(c, argv[0], &b);
	esh_sb_free(&b);
	return i;
}

/*
 * The format is processed by esh_snprintf() one conversion at a time: its
 * specification is copied as is, with '*' replaced by the argument, and
 * the argument converted to the type expected by the conversion.
 */
static int c_printf(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_strbuf b = { NULL, 0, 0 }, f = { NULL, 0, 0 }, e = { NULL, 0, 0 };
	const char *p, *a;
	char spec[48];
	int ai = 2, used, n, stop, ret = 0;
	esh_int v;

	if (argc < 2)
		return esh_usage(c, argv[0]);
	stop = esh_unescape(argv[1], &f);
	do {
		used = 0;
		for (p = esh_sb_str(&f); *p; p++) {
			if (*p != '%') {
				esh_sb_addc(&b, *p);
				continue;
			}
			spec[0] = '%';
			for (n = 1, p++; *p && strchr("-+ #0123456789.*", *p) && n < 32; p++) {
				if (*p != '*') {
					spec[n++] = *p;
					continue;
				}
				v = 0;
				if (ai < argc && esh_arg_int(c, argv[ai++], &v))
					ret = 1;
				used = 1;
				n += esh_snprintf(spec + n, sizeof(spec) - n, "%d", (int)v);
			}
			/* length modifiers are ignored: the conversion decides */
			while (*p && strchr("hlLjzt", *p) && p[1])
				p++;
			if (!*p)
				break;
			if (*p == '%') {
				esh_sb_addc(&b, '%');
				continue;
			}
			a = ai < argc ? argv[ai++] : NULL;
			used |= a != NULL;
			if (strchr("diuxXo", *p)) {
				v = 0;
				if (a && *a && esh_arg_int(c, a, &v))
					ret = 1;
				esh_snprintf(spec + n, sizeof(spec) - n, "l%c", *p);
				esh_sb_printf(&b, spec, v);
			} else if (*p == 'c') {
				/* first character of the argument, nothing if empty */
				if (a && *a) {
					esh_snprintf(spec + n, sizeof(spec) - n, "c");
					esh_sb_printf(&b, spec, *a);
				}
			} else if (*p == 's' || *p == 'b') {
				e.len = 0;
				if (*p == 'b' && a)
					esh_unescape(a, &e);
				esh_snprintf(spec + n, sizeof(spec) - n, "s");
				esh_sb_printf(&b, spec, *p == 'b' ? esh_sb_str(&e) : a ? a : "");
			} else {
				esh_eprintf(c, "printf: bad format '%%%c'\n", *p);
				ret = 1;
				stop = 1;
				break;
			}
		}
	} while (!stop && used && ai < argc);
	if (write_out(c, argv[0], &b))
		ret = 1;
	esh_sb_free(&b);
	esh_sb_free(&f);
	esh_sb_free(&e);
	return ret;
}

/* ---- test / [ ---- */

struct targs {
	struct esh_ctx *c;
	char **a;
	int n, i, err;
};

static int t_or(struct targs *t);

static int t_int(struct targs *t, const char *s, esh_int *v)
{
	if (esh_parse_int(s, v)) {
		if (!t->err)
			esh_eprintf(t->c, "test: %s: integer expected\n", s);
		t->err = 1;
		return -1;
	}
	return 0;
}

/* -e: exists, -f: file, -d: directory, -s: non-empty file */
static int t_file(struct esh_ctx *c, const char *name, int op)
{
	char path[ESH_PATH_MAX];
	long size = 0;
	int r;

	if (!esh_path(c, name, path, sizeof(path)))
		return 0;
	r = esh_port_fs_stat(path, &size);
	if (r < 0)
		return 0;
	return op == 'e' || (op == 'd' ? r == 1 : r == 0 && (op == 'f' || size > 0));
}

static int t_prim(struct targs *t)
{
	static const char *const bops[] = { "=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt", "-ge", NULL };
	const char *a, *op, *b;
	esh_int x, y;
	int r, k;

	if (t->i >= t->n) {
		t->err = 1;
		return 0;
	}
	a = t->a[t->i];
	if (!strcmp(a, "!") && t->i + 1 < t->n) {
		t->i++;
		return !t_prim(t);
	}
	if (!strcmp(a, "(") && t->i + 1 < t->n) {
		t->i++;
		r = t_or(t);
		if (t->i >= t->n || strcmp(t->a[t->i], ")"))
			t->err = 1;
		t->i++;
		return r;
	}
	if (t->i + 2 < t->n) {
		op = t->a[t->i + 1];
		for (k = 0; bops[k] && strcmp(bops[k], op); k++)
			;
		if (bops[k]) {
			b = t->a[t->i + 2];
			t->i += 3;
			if (k <= 1) return !strcmp(a, b);
			if (k == 2) return strcmp(a, b) != 0;
			if (k == 3) return strcmp(a, b) < 0;
			if (k == 4) return strcmp(a, b) > 0;
			if (t_int(t, a, &x) || t_int(t, b, &y))
				return 0;
			switch (k) {
			case 5: return x == y;
			case 6: return x != y;
			case 7: return x < y;
			case 8: return x <= y;
			case 9: return x > y;
			default: return x >= y;
			}
		}
	}
	if (a[0] == '-' && a[1] && !a[2] && strchr("znefdsv", a[1]) && t->i + 1 < t->n) {
		b = t->a[t->i + 1];
		t->i += 2;
		switch (a[1]) {
		case 'z': return !*b;
		case 'n': return *b != 0;
		case 'e': case 'f': case 'd': case 's': return t_file(t->c, b, a[1]);
		default: return esh_getvar(t->c, b) != NULL;
		}
	}
	t->i++;
	return *a != 0;
}

static int t_and(struct targs *t)
{
	int r = t_prim(t);

	while (t->i < t->n && !strcmp(t->a[t->i], "-a")) {
		t->i++;
		r = t_prim(t) && r;
	}
	return r;
}

static int t_or(struct targs *t)
{
	int r = t_and(t);

	while (t->i < t->n && !strcmp(t->a[t->i], "-o")) {
		t->i++;
		r = t_and(t) || r;
	}
	return r;
}

static int c_test(struct esh_ctx *c, int argc, char **argv)
{
	struct targs t;
	int r;

	if (!strcmp(argv[0], "[")) {
		if (strcmp(argv[argc - 1], "]")) {
			esh_eprintf(c, "[: missing ']'\n");
			return 2;
		}
		argc--;
	}
	if (argc < 2)
		return 1;
	t.c = c;
	t.a = argv + 1;
	t.n = argc - 1;
	t.i = t.err = 0;
	r = t_or(&t);
	if (!t.err && t.i < t.n) {
		esh_eprintf(c, "test: unexpected '%s'\n", t.a[t.i]);
		return 2;
	}
	return t.err ? 2 : !r;
}

/* ---- variables and parameters ---- */

static void put_quoted(struct esh_ctx *c, const char *s)
{
	const char *p;

	for (p = s; *p && (esh_is_namec(*p) || strchr("-+./:,@%", *p)); p++)
		;
	if (*s && !*p) {
		esh_puts(c, s);
		return;
	}
	esh_write(c, 1, "'", 1);
	for (p = s; *p; p++) {
		if (*p == '\'')
			esh_puts(c, "'\\''");
		else
			esh_write(c, 1, p, 1);
	}
	esh_write(c, 1, "'", 1);
}

static int c_set(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_var *v, *vn;
	struct esh_func *f, *fn;
	const char *last;
	int i = 1;

	/* in alphabetical order: each time the first name after the last
	 * one shown (no sort, no memory: there are a few dozens)
	 */
	if (argc == 1) {
		for (last = ""; ; last = vn->name) {
			for (vn = NULL, v = c->vars; v; v = v->next)
				if (strcmp(v->name, last) > 0 && (!vn || strcmp(v->name, vn->name) < 0))
					vn = v;
			if (!vn)
				break;
			esh_printf(c, "%s=", vn->name);
			put_quoted(c, vn->val);
			esh_write(c, 1, "\n", 1);
		}
		/* the functions too, which "unset -f" removes: names only,
		 * "type" shows their bodies
		 */
		for (last = ""; ; last = fn->name) {
			for (fn = NULL, f = c->funcs; f; f = f->next)
				if (!f->dead && strcmp(f->name, last) > 0 &&
				    (!fn || strcmp(f->name, fn->name) < 0))
					fn = f;
			if (!fn)
				break;
			esh_printf(c, "%s()\n", fn->name);
		}
		return 0;
	}
	for (; i < argc && (argv[i][0] == '-' || argv[i][0] == '+') && argv[i][1]; i++) {
		if (!strcmp(argv[i], "--")) {
			i++;
			break;
		}
		if (argv[i][1] == 'x')
			c->xtrace = argv[i][0] == '-';
		else {
			esh_eprintf(c, "set: unknown option %s\n", argv[i]);
			return 2;
		}
	}
	if (i < argc || (i > 1 && !strcmp(argv[i - 1], "--")))
		esh_set_args(c, NULL, argc - i, argv + i);
	return 0;
}

static int c_unset(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_getopt g = ESH_GETOPT_INIT;
	int i, fn = 0, o;

	while ((o = esh_getopt(c, &g, argc, argv, "fv")) != -1) {
		if (o == '?')
			return esh_usage(c, argv[0]);
		fn = o == 'f';
	}
	for (i = g.ind; i < argc; i++) {
		if (fn)
			esh_func_unset(c, argv[i]);
		else
			esh_unsetvar(c, argv[i]);
	}
	return 0;
}

static int c_local(struct esh_ctx *c, int argc, char **argv)
{
	const char *eq;
	int i, n;

	for (i = 1; i < argc; i++) {
		eq = strchr(argv[i], '=');
		n = eq ? eq - argv[i] : (int)strlen(argv[i]);
		if (esh_local(c, argv[i], n)) {
			esh_eprintf(c, "local: only valid in a function\n");
			return 1;
		}
		if (eq)
			esh_setvarn(c, argv[i], n, eq + 1, strlen(eq + 1));
	}
	return 0;
}

static int c_shift(struct esh_ctx *c, int argc, char **argv)
{
	esh_int n = 1;

	if (argc > 1 && esh_arg_int(c, argv[1], &n))
		return 2;
	if (n < 0 || n > c->argc)
		return 1;
	c->argc -= n;
	c->argv += n;
	return 0;
}

/* ---- control flow ---- */

static int flow_arg(struct esh_ctx *c, int argc, char **argv, esh_int def, esh_int *n)
{
	*n = def;
	if (argc > 1 && esh_arg_int(c, argv[1], n))
		return -1;
	return 0;
}

static int c_break(struct esh_ctx *c, int argc, char **argv)
{
	esh_int n;

	if (flow_arg(c, argc, argv, 1, &n) || n < 1)
		return 1;
	if (!c->loops)
		return 0;
	c->flow = argv[0][0] == 'b' ? FL_BREAK : FL_CONTINUE;
	c->flow_n = n > c->loops ? c->loops : n;
	return 0;
}

static int c_return(struct esh_ctx *c, int argc, char **argv)
{
	esh_int n;

	if (flow_arg(c, argc, argv, c->status, &n))
		return 2;
	c->flow = argv[0][0] == 'r' ? FL_RETURN : FL_EXIT;
	return (int)n & 255;
}

/* "exec" alone with redirections is handled by the parser. "exec name
 * [args...]" replaces the script being run (the file sourced, the line
 * typed, the "$(..)") with the function name, called with args, or else
 * with the file name, at the same nesting level: functions
 * and loops are left, the rest of the script is not run, an empty file
 * just ends it. Only if the file cannot be loaded, it is told and the
 * script goes on (status 1); a syntax error shows when the file runs.
 */
static int c_exec(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_func *fn;
	struct esh_strbuf b;
	int r;

	if (argc < 2)
		return esh_usage(c, argv[0]);
	/* a function first, as for any command: a tail call */
	fn = esh_func_find(c, argv[1], strlen(argv[1]));
	if (fn)
		r = esh_set_exec(c, NULL, fn, argc - 1, argv + 1);
	else {
		r = esh_load_script(c, argv[1], &b);
		if (r)
			return r;
		r = esh_set_exec(c, &b, NULL, argc - 2, argv + 2);
		/* "ps" shows the file run, as typed, not its first line */
		if (!r)
			esh_show_running(c, argc - 1, argv + 1);
	}
	if (r) {
		esh_eprintf(c, "exec: out of memory\n");
		return 1;
	}
	return 0;
}

static int c_ps(struct esh_ctx *c, int argc, char **argv)
{
	(void)argv;
	if (argc != 1)
		return esh_usage(c, "ps");
	esh_bg_reap();
	esh_procs_print(c);
	return 0;
}

static const struct { const char *name; int sig; } sigs[] = {
	{ "HUP", UX_SIGHUP }, { "INT", UX_SIGINT }, { "KILL", UX_SIGKILL }, { "TERM", UX_SIGTERM },
};

/* kill [-sig] id...: a signal to processes, TERM by default, -0 only
 * telling whether they exist. On the boards each one is a ^C to what
 * the shell runs, HUP also ending the shell (the console's then runs
 * "autorun" again); on Linux they act as they always do.
 */
static int c_kill(struct esh_ctx *c, int argc, char **argv)
{
	esh_int id, n;
	int i = 1, k, st = 0, sig = UX_SIGTERM;
	ux_err_t r;

	if (argc > 1 && argv[1][0] == '-' && argv[1][1]) {
		/* -0: nothing sent, only whether it exists */
		sig = -1;
		for (k = 0; k < (int)(sizeof(sigs) / sizeof(sigs[0])); k++)
			if (!strcmp(argv[1] + 1, sigs[k].name))
				sig = sigs[k].sig;
		if (sig < 0 && !esh_parse_int(argv[1] + 1, &n) && n >= 0 && n < 65)
			sig = (int)n;
		if (sig < 0) {
			esh_eprintf(c, "kill: unknown signal: %s\n", argv[1]);
			return 2;
		}
		i++;
	}
	if (i >= argc)
		return esh_usage(c, "kill");
	esh_bg_reap();
	for (; i < argc; i++) {
		/* a number only: "kill x" read as $((x)) was 0, often itself */
		if (esh_parse_int(argv[i], &id)) {
			esh_eprintf(c, "kill: not a process id: %s\n", argv[i]);
			st = 2;
			continue;
		}
		r = ux_proc_kill((long)id, sig);
		if (r == UX_ENOENT)
			esh_eprintf(c, "kill: no process %ld\n", (long)id);
		else if (r != UX_OK)
			esh_eprintf(c, "kill: %ld: not permitted\n", (long)id);
		if (r != UX_OK && !st)
			st = 1;
	}
	return st;
}

static int c_source(struct esh_ctx *c, int argc, char **argv)
{
	if (argc < 2)
		return esh_usage(c, argv[0]);
	return esh_source_file(c, argv[1], argc - 2, argv + 2);
}

/* ---- I/O ---- */

static int c_read(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_strbuf line = { NULL, 0, 0 };
	struct esh_getopt g = ESH_GETOPT_INIT;
	const char *prompt = NULL, *ifs, *p, *s, *e;
	int i, sep = 0, to = -1, r, nv, o;
	esh_int v;

	while ((o = esh_getopt(c, &g, argc, argv, "rF:p:t:")) != -1) {
		switch (o) {
		case 'r':
			break;
		case 'F':
			sep = g.arg[0];
			break;
		case 'p':
			prompt = g.arg;
			break;
		case 't':
			if (esh_arg_int(c, g.arg, &v))
				return 2;
			to = v;
			break;
		default:
			return esh_usage(c, argv[0]);
		}
	}
	i = g.ind;
	r = esh_read_line(c, 0, &line, prompt, to);
	nv = argc - i;
	if (!nv) {
		esh_setvar(c, "REPLY", esh_sb_str(&line));
	} else {
		ifs = esh_getvar(c, "IFS");
		if (!ifs)
			ifs = " \t\n";
		p = esh_sb_str(&line);
		e = p + line.len;
		for (; i < argc; i++, nv--) {
			if (!sep)
				while (p < e && strchr(ifs, *p))
					p++;
			s = p;
			if (nv == 1) {
				/* last variable gets the rest */
				p = e;
				if (!sep)
					while (p > s && strchr(ifs, p[-1]))
						p--;
			} else if (sep) {
				while (p < e && *p != sep)
					p++;
			} else {
				while (p < e && !strchr(ifs, *p))
					p++;
			}
			esh_setvarn(c, argv[i], strlen(argv[i]), s, p - s);
			if (sep && p < e)
				p++;
		}
	}
	esh_sb_free(&line);
	if (c->brk)
		return 130;
	return r == 0 ? 0 : r == ESH_TIMEOUT ? 2 : 1;
}

static int c_inkey(struct esh_ctx *c, int argc, char **argv)
{
	esh_int to = -1;
	char ch[2] = { 0, 0 };
	int k;

	if (argc < 2)
		return esh_usage(c, argv[0]);
	if (argc > 2 && esh_arg_int(c, argv[2], &to))
		return 2;
	/* single raw key on the console, not a line */
	if (esh_fd_is_console(c, 0))
		k = esh_con_getc(c, (int)to);
	else
		k = esh_getc(c, 0, (int)to);
	if (k == 3 && esh_fd_is_console(c, 0))
		c->brk = BRK_PENDING;
	if (k >= 0)
		ch[0] = k;
	esh_setvar(c, argv[1], ch);
	return k < 0;
}

static int c_sleep(struct esh_ctx *c, int argc, char **argv)
{
	unsigned long ms = 0, t0, el;
	const char *p;
	int frac = 100;

	if (argc < 2)
		return esh_usage(c, argv[0]);
	for (p = argv[1]; *p >= '0' && *p <= '9'; p++)
		ms = ms * 10 + *p - '0';
	ms *= 1000;
	if (*p == '.')
		for (p++; *p >= '0' && *p <= '9' && frac; p++, frac /= 10)
			ms += (*p - '0') * frac;
	if (*p) {
		esh_eprintf(c, "sleep: bad duration\n");
		return 2;
	}
	/* woken by a key or a signal only, where the console can be */
	t0 = esh_port_ms();
	while ((el = esh_port_ms() - t0) < ms) {
		esh_wait(c, ms - el);
		if (esh_break(c))
			return 130;
	}
	return 0;
}

/* ---- console settings ---- */

/* "^H", "^?", a single character or a number */
static int parse_key(struct esh_ctx *c, const char *s)
{
	esh_int v;

	if (s[0] == '^' && s[1] && !s[2])
		return s[1] == '?' ? 127 : (s[1] & 0x1f);
	if (s[0] && !s[1])
		return (unsigned char)s[0];
	if (!esh_parse_int(s, &v) && v >= 0 && v < 256)
		return v;
	esh_eprintf(c, "stty: bad key '%s' (use ^X, ^? or a character)\n", s);
	return -1;
}

static int c_stty(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_stream *s = c->con;
	long speed;
	esh_int v;
	int i, k;

	if (argc == 1) {
		if (s->ctl && !s->ctl(s, ESH_CTL_GET_SPEED, &speed))
			esh_printf(c, "speed %ld baud; ", speed);
		esh_printf(c, "erase ^H ^?");
		if (c->erase)
			esh_printf(c, (c->erase < 32) ? " ^%c" : " %c", c->erase < 32 ? c->erase + '@' : c->erase);
		esh_printf(c, "; %secho\n", c->noecho ? "-" : "");
		return 0;
	}
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "echo") || !strcmp(argv[i], "-echo")) {
			c->noecho = argv[i][0] == '-';
		} else if (!strcmp(argv[i], "erase") && i + 1 < argc) {
			if ((k = parse_key(c, argv[++i])) < 0)
				return 2;
			c->erase = k;
		} else if ((!strcmp(argv[i], "speed") && i + 1 < argc) || (argv[i][0] >= '0' && argv[i][0] <= '9')) {
			if (!strcmp(argv[i], "speed"))
				i++;
			if (esh_arg_int(c, argv[i], &v))
				return 2;
			speed = v;
			if (!s->ctl) {
				esh_eprintf(c, "stty: the speed of this console cannot be changed\n");
				return 1;
			}
			if (s->ctl(s, ESH_CTL_SET_SPEED, &speed)) {
				esh_eprintf(c, "stty: unsupported speed %ld\n", speed);
				return 1;
			}
		} else
			return esh_usage(c, argv[0]);
	}
	return 0;
}

/* ---- information ---- */

static int c_help(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_cmd_table *t;
	const char *last = NULL, *next;
	int i, w, col = 0;

	if (argc > 1) {
		const struct esh_cmd *cmd = esh_find_cmd(argv[1]);

		if (!cmd) {
			esh_eprintf(c, "%s: no such command\n", argv[1]);
			return 1;
		}
		esh_help(c, cmd, 0);
		return 0;
	}
	/* in alphabetical order, 7 columns of 10: each pass prints the
	 * smallest name after the last one, so no list is needed; a longer
	 * name takes two columns
	 */
	for (;;) {
		next = NULL;
		for (t = esh_tables; t; t = t->next)
			for (i = 0; i < t->count; i++)
				if ((!last || strcmp(t->cmds[i].name, last) > 0) &&
				    (!next || strcmp(t->cmds[i].name, next) < 0))
					next = t->cmds[i].name;
		if (!next)
			break;
		w = strlen(next) < 10 ? 1 : 2;
		if (col + w > 7) {
			esh_write(c, 1, "\n", 1);
			col = 0;
		}
		esh_printf(c, "%-*s", w * 10, next);
		col += w;
		last = next;
	}
	if (col)
		esh_write(c, 1, "\n", 1);
	esh_puts(c, "Type 'help <cmd>' for usage.\n");
	return 0;
}

static int c_type(struct esh_ctx *c, int argc, char **argv)
{
	struct esh_func *f;
	int i, r = 0;

	for (i = 1; i < argc; i++) {
		if ((f = esh_func_find(c, argv[i], strlen(argv[i])))) {
			esh_printf(c, "%s() ", f->name);
			esh_write(c, 1, f->body, f->len);
			esh_write(c, 1, "\n", 1);
		} else if (esh_find_cmd(argv[i]))
			esh_printf(c, "%s is a builtin\n", argv[i]);
		else {
			esh_printf(c, "%s: not found\n", argv[i]);
			r = 1;
		}
	}
	return r;
}

static int c_history(struct esh_ctx *c, int argc, char **argv)
{
	const char *h;
	int i, n = 0;

	(void)argc; (void)argv;
	while (esh_hist_get(c, n))
		n++;
	for (i = n - 1; i >= 0; i--) {
		h = esh_hist_get(c, i);
		esh_printf(c, "%4d  %s\n", n - i, h);
	}
	return 0;
}

/* version: esh's (e.g. 0.1-40-cc1c8f4), also in $VERSION */
static int c_version(struct esh_ctx *c, int argc, char **argv)
{
	const char *v = esh_version && *esh_version ? esh_version : "unknown";

	(void)argc;
	(void)argv;
	esh_setvar(c, "VERSION", v);
	if (esh_build && *esh_build)
		esh_printf(c, "esh %s, built %s\n", v, esh_build);
	else
		esh_printf(c, "esh %s\n", v);
	return 0;
}

ESH_CMD_TABLE(esh_core_cmds,
	{ ":",        c_true,    ": - do nothing, succeed" },
	{ "true",     c_true,    "true - succeed" },
	{ "false",    c_false,   "false - fail" },
	{ "echo",     c_echo,    "echo [-n] [-e] args... - print arguments" },
	{ "version",  c_version, "version - esh's version (also in $VERSION) and build date" },
	{ "printf",   c_printf,  "printf format [args...] - formatted output (%d %x %s %c %b ...)" },
	{ "test",     c_test,    "test expr - evaluate condition (-z -n -e -f -s -v = != < > -eq -lt ... ! -a -o)" },
	{ "[",        c_test,    "[ expr ] - same as test" },
	{ "set",      c_set,     "set [-x|+x] [--] [args...] - list variables and functions, set options or $1..$n" },
	{ "unset",    c_unset,   "unset [-f] name... - remove variables or functions" },
	{ "local",    c_local,   "local name[=value]... - make variables local to a function" },
	{ "shift",    c_shift,   "shift [n] - drop positional parameters" },
	{ "break",    c_break,   "break [n] - leave loops" },
	{ "continue", c_break,   "continue [n] - next loop iteration" },
	{ "return",   c_return,  "return [n] - return from a function or sourced file" },
	{ "exit",     c_return,  "exit [n] - leave the shell" },
	{ "source",   c_source,  "source file [args...] - run a script in the current shell" },
	{ ".",        c_source,  ". file [args...] - same as source" },
	{ "exec",     c_exec,    "exec redirections... | exec function|file [args...] - make redirections permanent "
	                         "(exec 3<file, exec 3<&-), or replace the script being run with a function or file" },
	{ "read",     c_read,    "read [-F sep] [-p prompt] [-t ms] [var...] - read a line and split it" },
	{ "inkey",    c_inkey,   "inkey var [timeout_ms] - read one key from the input" },
	{ "sleep",    c_sleep,   "sleep seconds[.fraction] - wait" },
	{ "ps",       c_ps,      "ps - the processes (shells, jobs, servers...) and what each runs" },
	{ "kill",     c_kill,    "kill [-HUP|-INT|-TERM|-KILL|-n] id... - a signal to these processes (ids from ps), TERM by default, -0 tells if they exist" },
	{ "stty",     c_stty,    "stty [[speed] baud] [erase ^X] [echo|-echo] - console settings" },
	{ "help",     c_help,    "help [cmd] - list commands or show usage" },
	{ "type",     c_type,    "type name... - tell what a name is (shows function bodies)" },
	{ "history",  c_history, "history - show the command history" },
);
