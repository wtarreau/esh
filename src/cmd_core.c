/*
 * esh - core builtins.
 */
#include "sh_priv.h"

static int c_true(struct sh_ctx *c, int argc, char **argv)
{
	(void)c; (void)argc; (void)argv;
	return 0;
}

static int c_false(struct sh_ctx *c, int argc, char **argv)
{
	(void)c; (void)argc; (void)argv;
	return 1;
}

/* writes b to stdout, reports errors (e.g. stdout closed or read-only) */
static int write_out(struct sh_ctx *c, const char *cmd, struct sh_strbuf *b)
{
	if (!b->len || sh_write(c, 1, sb_str(b), b->len) == b->len)
		return 0;
	sh_eprintf(c, "%s: write error\n", cmd);
	return 1;
}

static int c_echo(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_strbuf b = { NULL, 0, 0 };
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
			sb_addc(&b, ' ');
		if (!esc)
			sb_adds(&b, argv[i]);
		else if (sh_unescape(argv[i], &b)) {
			nl = 0;
			break;
		}
	}
	if (nl)
		sb_addc(&b, '\n');
	i = write_out(c, argv[0], &b);
	sb_free(&b);
	return i;
}

/*
 * The format is processed by sh_snprintf() one conversion at a time: its
 * specification is copied as is, with '*' replaced by the argument, and
 * the argument converted to the type expected by the conversion.
 */
static int c_printf(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_strbuf b = { NULL, 0, 0 }, f = { NULL, 0, 0 }, e = { NULL, 0, 0 };
	const char *p, *a;
	char spec[48];
	int ai = 2, used, n, stop, ret = 0;
	sh_int v;

	if (argc < 2)
		return sh_usage(c, argv[0]);
	stop = sh_unescape(argv[1], &f);
	do {
		used = 0;
		for (p = sb_str(&f); *p; p++) {
			if (*p != '%') {
				sb_addc(&b, *p);
				continue;
			}
			spec[0] = '%';
			for (n = 1, p++; *p && strchr("-+ #0123456789.*", *p) && n < 32; p++) {
				if (*p != '*') {
					spec[n++] = *p;
					continue;
				}
				v = 0;
				if (ai < argc && sh_arg_int(c, argv[ai++], &v))
					ret = 1;
				used = 1;
				n += sh_snprintf(spec + n, sizeof(spec) - n, "%d", (int)v);
			}
			/* length modifiers are ignored: the conversion decides */
			while (*p && strchr("hlLjzt", *p) && p[1])
				p++;
			if (!*p)
				break;
			if (*p == '%') {
				sb_addc(&b, '%');
				continue;
			}
			a = ai < argc ? argv[ai++] : NULL;
			used |= a != NULL;
			if (strchr("diuxXo", *p)) {
				v = 0;
				if (a && *a && sh_arg_int(c, a, &v))
					ret = 1;
				sh_snprintf(spec + n, sizeof(spec) - n, "l%c", *p);
				sb_printf(&b, spec, v);
			} else if (*p == 'c') {
				/* first character of the argument, nothing if empty */
				if (a && *a) {
					sh_snprintf(spec + n, sizeof(spec) - n, "c");
					sb_printf(&b, spec, *a);
				}
			} else if (*p == 's' || *p == 'b') {
				e.len = 0;
				if (*p == 'b' && a)
					sh_unescape(a, &e);
				sh_snprintf(spec + n, sizeof(spec) - n, "s");
				sb_printf(&b, spec, *p == 'b' ? sb_str(&e) : a ? a : "");
			} else {
				sh_eprintf(c, "printf: bad format '%%%c'\n", *p);
				ret = 1;
				stop = 1;
				break;
			}
		}
	} while (!stop && used && ai < argc);
	if (write_out(c, argv[0], &b))
		ret = 1;
	sb_free(&b);
	sb_free(&f);
	sb_free(&e);
	return ret;
}

/* ---- test / [ ---- */

struct targs {
	struct sh_ctx *c;
	char **a;
	int n, i, err;
};

static int t_or(struct targs *t);

static int t_int(struct targs *t, const char *s, sh_int *v)
{
	if (sh_parse_int(s, v)) {
		if (!t->err)
			sh_eprintf(t->c, "test: %s: integer expected\n", s);
		t->err = 1;
		return -1;
	}
	return 0;
}

/* -e: exists, -f: file, -d: directory, -s: non-empty file */
static int t_file(struct sh_ctx *c, const char *name, int op)
{
	char path[SH_PATH_MAX];
	long size = 0;
	int r;

	if (!sh_path(c, name, path, sizeof(path)))
		return 0;
	r = port_fs_stat(path, &size);
	if (r < 0)
		return 0;
	return op == 'e' || (op == 'd' ? r == 1 : r == 0 && (op == 'f' || size > 0));
}

static int t_prim(struct targs *t)
{
	static const char *const bops[] = { "=", "==", "!=", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt", "-ge", NULL };
	const char *a, *op, *b;
	sh_int x, y;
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
		default: return sh_getvar(t->c, b) != NULL;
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

static int c_test(struct sh_ctx *c, int argc, char **argv)
{
	struct targs t;
	int r;

	if (!strcmp(argv[0], "[")) {
		if (strcmp(argv[argc - 1], "]")) {
			sh_eprintf(c, "[: missing ']'\n");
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
		sh_eprintf(c, "test: unexpected '%s'\n", t.a[t.i]);
		return 2;
	}
	return t.err ? 2 : !r;
}

/* ---- variables and parameters ---- */

static void put_quoted(struct sh_ctx *c, const char *s)
{
	const char *p;

	for (p = s; *p && (is_namec(*p) || strchr("-+./:,@%", *p)); p++)
		;
	if (*s && !*p) {
		sh_puts(c, s);
		return;
	}
	sh_write(c, 1, "'", 1);
	for (p = s; *p; p++) {
		if (*p == '\'')
			sh_puts(c, "'\\''");
		else
			sh_write(c, 1, p, 1);
	}
	sh_write(c, 1, "'", 1);
}

static int c_set(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_var *v;
	int i = 1;

	if (argc == 1) {
		for (v = c->vars; v; v = v->next) {
			sh_printf(c, "%s=", v->name);
			put_quoted(c, v->val);
			sh_write(c, 1, "\n", 1);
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
			sh_eprintf(c, "set: unknown option %s\n", argv[i]);
			return 2;
		}
	}
	if (i < argc || (i > 1 && !strcmp(argv[i - 1], "--")))
		sh_set_args(c, NULL, argc - i, argv + i);
	return 0;
}

static int c_unset(struct sh_ctx *c, int argc, char **argv)
{
	int i = 1, fn = 0;

	if (i < argc && !strcmp(argv[i], "-f")) {
		fn = 1;
		i++;
	} else if (i < argc && !strcmp(argv[i], "-v"))
		i++;
	for (; i < argc; i++) {
		if (fn)
			func_unset(c, argv[i]);
		else
			sh_unsetvar(c, argv[i]);
	}
	return 0;
}

static int c_local(struct sh_ctx *c, int argc, char **argv)
{
	const char *eq;
	int i, n;

	for (i = 1; i < argc; i++) {
		eq = strchr(argv[i], '=');
		n = eq ? eq - argv[i] : (int)strlen(argv[i]);
		if (sh_local(c, argv[i], n)) {
			sh_eprintf(c, "local: only valid in a function\n");
			return 1;
		}
		if (eq)
			sh_setvarn(c, argv[i], n, eq + 1, strlen(eq + 1));
	}
	return 0;
}

static int c_shift(struct sh_ctx *c, int argc, char **argv)
{
	sh_int n = 1;

	if (argc > 1 && sh_arg_int(c, argv[1], &n))
		return 2;
	if (n < 0 || n > c->argc)
		return 1;
	c->argc -= n;
	c->argv += n;
	return 0;
}

/* ---- control flow ---- */

static int flow_arg(struct sh_ctx *c, int argc, char **argv, sh_int def, sh_int *n)
{
	*n = def;
	if (argc > 1 && sh_arg_int(c, argv[1], n))
		return -1;
	return 0;
}

static int c_break(struct sh_ctx *c, int argc, char **argv)
{
	sh_int n;

	if (flow_arg(c, argc, argv, 1, &n) || n < 1)
		return 1;
	if (!c->loops)
		return 0;
	c->flow = argv[0][0] == 'b' ? FL_BREAK : FL_CONTINUE;
	c->flow_n = n > c->loops ? c->loops : n;
	return 0;
}

static int c_return(struct sh_ctx *c, int argc, char **argv)
{
	sh_int n;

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
static int c_exec(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_func *fn;
	struct sh_strbuf b;
	int r;

	if (argc < 2)
		return sh_usage(c, argv[0]);
	/* a function first, as for any command: a tail call */
	fn = func_find(c, argv[1], strlen(argv[1]));
	if (fn)
		r = sh_set_exec(c, NULL, fn, argc - 1, argv + 1);
	else {
		r = sh_load_script(c, argv[1], &b, 0);
		if (r)
			return r;
		r = sh_set_exec(c, &b, NULL, argc - 2, argv + 2);
	}
	if (r) {
		sh_eprintf(c, "exec: out of memory\n");
		return 1;
	}
	return 0;
}

static int c_source(struct sh_ctx *c, int argc, char **argv)
{
	if (argc < 2)
		return sh_usage(c, argv[0]);
	return sh_source(c, argv[1], argc - 2, argv + 2);
}

/* ---- I/O ---- */

static int c_read(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_strbuf line = { NULL, 0, 0 };
	const char *prompt = NULL, *ifs, *p, *s, *e;
	int i, sep = 0, to = -1, r, nv;
	sh_int v;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-r")) {
			;
		} else if (!strcmp(argv[i], "-F") && i + 1 < argc) {
			sep = argv[++i][0];
		} else if (!strcmp(argv[i], "-p") && i + 1 < argc) {
			prompt = argv[++i];
		} else if (!strcmp(argv[i], "-t") && i + 1 < argc) {
			if (sh_arg_int(c, argv[++i], &v))
				return 2;
			to = v;
		} else if (!strcmp(argv[i], "--")) {
			i++;
			break;
		} else
			break;
	}
	r = sh_read_line(c, 0, &line, prompt, to);
	nv = argc - i;
	if (!nv) {
		sh_setvar(c, "REPLY", sb_str(&line));
	} else {
		ifs = sh_getvar(c, "IFS");
		if (!ifs)
			ifs = " \t\n";
		p = sb_str(&line);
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
			sh_setvarn(c, argv[i], strlen(argv[i]), s, p - s);
			if (sep && p < e)
				p++;
		}
	}
	sb_free(&line);
	if (c->brk)
		return 130;
	return r == 0 ? 0 : r == SH_TIMEOUT ? 2 : 1;
}

static int c_inkey(struct sh_ctx *c, int argc, char **argv)
{
	sh_int to = -1;
	char ch[2] = { 0, 0 };
	int k;

	if (argc < 2)
		return sh_usage(c, argv[0]);
	if (argc > 2 && sh_arg_int(c, argv[2], &to))
		return 2;
	/* single raw key on the console, not a line */
	if (sh_fd_is_console(c, 0))
		k = sh_con_getc(c, (int)to);
	else
		k = sh_getc(c, 0, (int)to);
	if (k == 3 && sh_fd_is_console(c, 0))
		c->brk = BRK_PENDING;
	if (k >= 0)
		ch[0] = k;
	sh_setvar(c, argv[1], ch);
	return k < 0;
}

static int c_sleep(struct sh_ctx *c, int argc, char **argv)
{
	unsigned long ms = 0, chunk;
	const char *p;
	int frac = 100;

	if (argc < 2)
		return sh_usage(c, argv[0]);
	for (p = argv[1]; *p >= '0' && *p <= '9'; p++)
		ms = ms * 10 + *p - '0';
	ms *= 1000;
	if (*p == '.')
		for (p++; *p >= '0' && *p <= '9' && frac; p++, frac /= 10)
			ms += (*p - '0') * frac;
	if (*p) {
		sh_eprintf(c, "sleep: bad duration\n");
		return 2;
	}
	while (ms) {
		chunk = ms > 50 ? 50 : ms;
		port_sleep_ms(chunk);
		ms -= chunk;
		if (sh_break(c))
			return 130;
	}
	return 0;
}

/* ---- console settings ---- */

/* "^H", "^?", a single character or a number */
static int parse_key(struct sh_ctx *c, const char *s)
{
	sh_int v;

	if (s[0] == '^' && s[1] && !s[2])
		return s[1] == '?' ? 127 : (s[1] & 0x1f);
	if (s[0] && !s[1])
		return (unsigned char)s[0];
	if (!sh_parse_int(s, &v) && v >= 0 && v < 256)
		return v;
	sh_eprintf(c, "stty: bad key '%s' (use ^X, ^? or a character)\n", s);
	return -1;
}

static int c_stty(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_stream *s = c->con;
	long speed;
	sh_int v;
	int i, k;

	if (argc == 1) {
		if (s->ctl && !s->ctl(s, SH_CTL_GET_SPEED, &speed))
			sh_printf(c, "speed %ld baud; ", speed);
		sh_printf(c, "erase ^H ^?");
		if (c->erase)
			sh_printf(c, (c->erase < 32) ? " ^%c" : " %c", c->erase < 32 ? c->erase + '@' : c->erase);
		sh_printf(c, "; %secho\n", c->noecho ? "-" : "");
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
			if (sh_arg_int(c, argv[i], &v))
				return 2;
			speed = v;
			if (!s->ctl) {
				sh_eprintf(c, "stty: the speed of this console cannot be changed\n");
				return 1;
			}
			if (s->ctl(s, SH_CTL_SET_SPEED, &speed)) {
				sh_eprintf(c, "stty: unsupported speed %ld\n", speed);
				return 1;
			}
		} else
			return sh_usage(c, argv[0]);
	}
	return 0;
}

/* ---- information ---- */

static int c_help(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_cmd_table *t;
	const char *last = NULL, *next;
	int i, w, col = 0;

	if (argc > 1) {
		const struct sh_cmd *cmd = sh_find_cmd(argv[1]);

		if (!cmd) {
			sh_eprintf(c, "%s: no such command\n", argv[1]);
			return 1;
		}
		sh_printf(c, "%s\n", cmd->help ? cmd->help : cmd->name);
		return 0;
	}
	/* in alphabetical order, 7 columns of 10: each pass prints the
	 * smallest name after the last one, so no list is needed; a longer
	 * name takes two columns
	 */
	for (;;) {
		next = NULL;
		for (t = sh_tables; t; t = t->next)
			for (i = 0; i < t->count; i++)
				if ((!last || strcmp(t->cmds[i].name, last) > 0) &&
				    (!next || strcmp(t->cmds[i].name, next) < 0))
					next = t->cmds[i].name;
		if (!next)
			break;
		w = strlen(next) < 10 ? 1 : 2;
		if (col + w > 7) {
			sh_write(c, 1, "\n", 1);
			col = 0;
		}
		sh_printf(c, "%-*s", w * 10, next);
		col += w;
		last = next;
	}
	if (col)
		sh_write(c, 1, "\n", 1);
	sh_puts(c, "Type 'help <cmd>' for usage.\n");
	return 0;
}

static int c_type(struct sh_ctx *c, int argc, char **argv)
{
	struct sh_func *f;
	int i, r = 0;

	for (i = 1; i < argc; i++) {
		if ((f = func_find(c, argv[i], strlen(argv[i])))) {
			sh_printf(c, "%s() ", f->name);
			sh_write(c, 1, f->body, f->len);
			sh_write(c, 1, "\n", 1);
		} else if (sh_find_cmd(argv[i]))
			sh_printf(c, "%s is a builtin\n", argv[i]);
		else {
			sh_printf(c, "%s: not found\n", argv[i]);
			r = 1;
		}
	}
	return r;
}

static int c_history(struct sh_ctx *c, int argc, char **argv)
{
	const char *h;
	int i, n = 0;

	(void)argc; (void)argv;
	while (hist_get(c, n))
		n++;
	for (i = n - 1; i >= 0; i--) {
		h = hist_get(c, i);
		sh_printf(c, "%4d  %s\n", n - i, h);
	}
	return 0;
}

/* version: esh's (e.g. 0.1-40-cc1c8f4), also in $VERSION */
static int c_version(struct sh_ctx *c, int argc, char **argv)
{
	const char *v = sh_version && *sh_version ? sh_version : "unknown";

	(void)argc;
	(void)argv;
	sh_setvar(c, "VERSION", v);
	sh_printf(c, "esh %s\n", v);
	return 0;
}

SH_CMD_TABLE(sh_core_cmds,
	{ ":",        c_true,    ": - do nothing, succeed" },
	{ "true",     c_true,    "true - succeed" },
	{ "false",    c_false,   "false - fail" },
	{ "echo",     c_echo,    "echo [-n] [-e] args... - print arguments" },
	{ "version",  c_version, "version - esh's version, also in $VERSION" },
	{ "printf",   c_printf,  "printf format [args...] - formatted output (%d %x %s %c %b ...)" },
	{ "test",     c_test,    "test expr - evaluate condition (-z -n -e -f -s -v = != < > -eq -lt ... ! -a -o)" },
	{ "[",        c_test,    "[ expr ] - same as test" },
	{ "set",      c_set,     "set [-x|+x] [--] [args...] - list variables, set options or $1..$n" },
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
	{ "stty",     c_stty,    "stty [[speed] baud] [erase ^X] [echo|-echo] - console settings" },
	{ "help",     c_help,    "help [cmd] - list commands or show usage" },
	{ "type",     c_type,    "type name... - tell what a name is (shows function bodies)" },
	{ "history",  c_history, "history - show the command history" },
);
