/*
 * esh - internal declarations shared by the core modules.
 */
#ifndef SH_PRIV_H
#define SH_PRIV_H

#include <string.h>
#include <stdio.h>
#include "sh.h"

/* blanks between tokens: with ESH_COMPACT, also the byte marking what
 * the compaction drops (DEL), which the parser sees as a blank
 */
#define ESH_DEL 0x7f
#if ESH_COMPACT
#define esh_blank(ch) ((ch) == ' ' || (ch) == '\t' || (ch) == ESH_DEL)
#else
#define esh_blank(ch) ((ch) == ' ' || (ch) == '\t')
#endif

/* keeps large frames of recursive parse functions apart */
#ifdef __GNUC__
#define ESH_NOINLINE __attribute__((noinline))
#else
#define ESH_NOINLINE
#endif

/* error states (c->err): anything non-zero unwinds to the top level */
enum { ESH_EOK = 0, ESH_ESYNTAX, ESH_EINCOMPLETE, ESH_EINTR, ESH_EFATAL };
/* c->brk: ^C seen, possibly already echoed by the line editor */
enum { BRK_NONE = 0, BRK_PENDING, BRK_ECHOED };
/* pending control flow (c->flow) */
enum { FL_NONE = 0, FL_BREAK, FL_CONTINUE, FL_RETURN, FL_EXIT,
       FL_EXEC };              /* "exec file": c->exec_* runs instead */
/* token types */
enum { T_EOF, T_NL, T_SEMI, T_DSEMI, T_AMP, T_AND, T_PIPE, T_OR, T_LPAR, T_RPAR, T_REDIR, T_WORD };
/* redirection operators */
enum { R_IN, R_OUT, R_APP, R_RDWR, R_HD, R_HDT, R_DUPIN, R_DUPOUT };
/* expansion modes: split fields, single string, case pattern, here-doc/arith */
enum { X_FIELDS, X_STR, X_PAT, X_HD };

/* redirections: fd is the descriptor, or FD_VAR when it is allocated into
 * the variable named by [vs, ve) as in "{fd}<file"
 */
#define FD_VAR (-2)
struct tok {
	int type, op, fd;
	const char *s, *e;
	const char *vs, *ve;
};

/* source text being executed; here-doc bodies are skipped at the newline
 * following the operator (hd_op) up to hd_end.
 */
struct esh_strbuf {
	char *s;
	int len, cap;
};

struct esh_src {
	const char *base, *p, *end;
	const char *hd_op, *hd_end;
	const char *amp;         /* the last lone '&' of the text, or NULL */
};

/* a loaded file's text, released as it runs (esh_exec_buf()): kept in the
 * context, not in each level's esh_src, as only the file's level has one
 */
struct esh_rel {
	struct esh_strbuf *buf;  /* the file's text */
	struct esh_src *src;     /* its level, NULL until it starts */
	int lists;               /* its outermost list's depth (c->lists) */
	int lines;               /* lines dropped before src->base */
};

/* NUL-separated list of fields being built by expansion */
struct fields {
	struct esh_strbuf b;
	int n, open;
	/* globbing, in X_FIELDS mode: the current field as a pattern (its
	 * quoted *?[]\ escaped), wild 1 if an unquoted * ? or [...] came
	 * (2: a "[" so far), where the field starts in b
	 */
	struct esh_strbuf pat;
	int wild, start;
};

struct esh_var {
	struct esh_var *next;
	char *val;
	char name[1];
};

struct esh_func {
	struct esh_func *next;
	int refs, dead, len;
	char *body;
	char name[1];
};

struct esh_local {
	struct esh_local *next;
	char *val;               /* NULL if it was unset */
	char name[1];
};

struct esh_frame {
	struct esh_frame *up;
	struct esh_local *locals;
	int argc;                /* caller's positional parameters */
	char **argv;
	char **owned;            /* storage allocated by 'set --' in this frame */
};

struct esh_bufio {
	struct esh_io io;
	char *data;
	int len, cap, pos, max, overflow;
};

struct esh_conio {
	struct esh_io io;
	struct esh_ctx *c;
};

struct esh_ctx {
	struct esh_stream *con;
	struct esh_conio conio;
	struct esh_io *fd[ESH_MAX_FD];
	struct esh_src *src;
	struct esh_var *vars;
	struct esh_func *funcs;
	struct esh_frame root, *frame;
	int argc;
	char **argv;
	char *arg0;
	int status, flow, flow_n, err, depth, nest, loops;
	char *exec_s;            /* FL_EXEC: the script's text, exec_len bytes, */
	struct esh_func *exec_fn; /* or the function (referenced) to call, */
	int exec_len, exec_argc; /* and the arguments (one block), or NULL */
	char **exec_argv;
	int brk, xtrace, last_cr, subst_status;   /* brk: BRK_* */
#if ESH_COMPACT
	int compact;             /* in esh_compact()'s parse (silent) */
	const char *rpar_end;    /* past the last ')' lexed as an operator */
#endif
	char *cin;               /* line being read by a command on the console */
	unsigned char erase;     /* extra erase key, in addition to ^H and ^? */
	unsigned char noecho;    /* "stty -echo": the line editor echoes nothing */
	int cin_len, cin_pos;
	unsigned long last_poll, rnd;
	unsigned char ta[16];    /* type-ahead collected while polling for ^C */
	int ta_len;
	/* a process of the platform (espux_proc.h) from the first command
	 * run, in the task which runs it: "ps" lists it, "kill" reaches it
	 */
	unsigned char attached;
	int hup;                 /* "kill -HUP": the shell ends, its line stopped */
	struct esh_ctx *up;      /* a program's caller, which a hang up ends too */
	char name[24];           /* esh_set_name(): console, telnet a.b.c.d:p... */
	char running[40];        /* the command line running, "" at the prompt */
	esh_cmd_fn notfound;
	void *user;
	char num[24];
	char cwd[ESH_PATH_MAX];   /* current directory, "" for the root */
	char *stack_top;         /* stack at the outermost esh_exec_text() */
	struct esh_rel rel;      /* the file being released, if any */
	int lists;               /* lists being parsed, all levels */
	unsigned long stack_max; /* bytes usable from there, 0: unchecked */
	int hist_len;
	char hist[ESH_HIST_SIZE];
};

/* exec.c */
int  esh_stack_low(struct esh_ctx *c);
/* shell.c: argv[0] run as an esh program ("#!"), -1 if it is none */
int  esh_run_program(struct esh_ctx *c, int argc, char **argv);
/* shell.c: text run in a shell of its own in the background ("&") */
int  esh_run_bg(struct esh_ctx *c, const char *text, int len);

/* exec.c: a function called (argv[0] its name) */
void esh_call_func(struct esh_ctx *c, struct esh_func *fn, int argc, char **argv);

/* shell.c: a script file loaded, and its syntax checked if asked (0,
 * else the status after telling why); "exec"'s script (b's text) or
 * function (fn, argv[0] its name) made pending, then run in place of the
 * text which ended
 */
int  esh_load_script(struct esh_ctx *c, const char *name, struct esh_strbuf *b);
int  esh_source_file(struct esh_ctx *c, const char *name, int argc, char **argv);
/* "ps": the processes, ids, names and what they run, printed on c */
void esh_procs_print(struct esh_ctx *c);
/* a signal sent to c's process ("kill" on the boards) read: 1 if one
 * came, c->hup set (and its callers') for a hang up
 */
int  esh_signalled(struct esh_ctx *c);
/* the jobs of "&" which ended leave their place (on Linux, reaped: a
 * zombie would still answer "kill -0")
 */
void esh_bg_reap(void);
/* argv's words, joined, shown by "ps" as what c runs */
void esh_show_running(struct esh_ctx *c, int argc, char **argv);
int  esh_set_exec(struct esh_ctx *c, struct esh_strbuf *b, struct esh_func *fn, int argc, char **argv);
void esh_run_exec(struct esh_ctx *c);

/* util.c */
int  esh_sb_reserve(struct esh_strbuf *b, int need);
int  esh_sb_add(struct esh_strbuf *b, const char *p, int n);
int  esh_sb_addc(struct esh_strbuf *b, int ch);
int  esh_sb_adds(struct esh_strbuf *b, const char *s);
int  esh_sb_printf(struct esh_strbuf *b, const char *fmt, ...) ESH_PRINTF(2, 3);
char *esh_sb_str(struct esh_strbuf *b);
char *esh_sb_take(struct esh_strbuf *b);
void esh_sb_free(struct esh_strbuf *b);
void esh_fields_close(struct fields *f);
void esh_fields_free(struct fields *f);
char *esh_strdup(const char *s);
char *esh_strndup(const char *s, int n);
int  esh_is_name1(int ch);
int  esh_is_namec(int ch);
int  esh_is_name(const char *s);
int  esh_pmatch(const char *p, const char *pe, const char *s, const char *se);
int  esh_unescape(const char *s, struct esh_strbuf *out);

/* io.c */
struct esh_bufio *esh_bufio_new(int max);
struct esh_bufio *esh_bufio_str(char *s, int len);     /* takes ownership of s */
char *esh_bufio_take(struct esh_bufio *b, int *len);
int  esh_con_getc(struct esh_ctx *c, int timeout_ms);
void esh_con_write(struct esh_ctx *c, const char *p, int n);
int  esh_read_line(struct esh_ctx *c, int fd, struct esh_strbuf *b, const char *prompt, int timeout_ms);
extern const struct esh_io_ops esh_conio_ops;

/* vars.c */
const char *esh_getvarn(struct esh_ctx *c, const char *name, int n);
int  esh_setvarn(struct esh_ctx *c, const char *name, int n, const char *val, int vlen);
int  esh_unsetvarn(struct esh_ctx *c, const char *name, int n);
int  esh_local(struct esh_ctx *c, const char *name, int n);
void esh_frame_restore(struct esh_ctx *c, struct esh_frame *fr);
struct esh_func *esh_func_find(struct esh_ctx *c, const char *name, int n);
int  esh_func_define(struct esh_ctx *c, const char *name, int n, const char *body, int len);
int  esh_func_unset(struct esh_ctx *c, const char *name);
void esh_func_release(struct esh_ctx *c, struct esh_func *f);
void esh_vars_free(struct esh_ctx *c);

/* lex.c */
void esh_lex_next(struct esh_ctx *c, struct tok *t);
void esh_lex_peek(struct esh_ctx *c, struct tok *t);
const char *esh_scan_squote(const char *p, const char *e);
const char *esh_scan_bquote(const char *p, const char *e);
const char *esh_scan_dquote(const char *p, const char *e);
const char *esh_scan_dollar(const char *p, const char *e);
const char *esh_scan_parens(const char *p, const char *e);
int  esh_heredoc_locate(struct esh_ctx *c, const char *d, int dl, int strip, const char **b, const char **be);

/* expand.c */
void esh_expand(struct esh_ctx *c, const char *p, const char *e, int mode, struct fields *f);
void esh_expand_word(struct esh_ctx *c, const char *p, const char *e, struct fields *f);
char *esh_expand_str(struct esh_ctx *c, const char *p, const char *e, int mode, int *len);

#if ESH_NET
/* cmd_net.c: "host/port" of a /dev/tcp/host/port redirection */
struct esh_io *esh_tcp_open(struct esh_ctx *c, const char *spec);
#endif

/* exec.c */
int  esh_exec_text(struct esh_ctx *c, const char *text, int len, int ex);
#if ESH_COMPACT
/* b's script compacted (b->s may change) */
void esh_compact(struct esh_ctx *c, struct esh_strbuf *b);
/* an expression's blanks marked to go, as esh_compact() does */
void esh_eval_mark(struct esh_ctx *c, char *s, char *e, char open, char close);
#endif
/* a loaded file's text run, released as it runs (b->s may change) */
int  esh_exec_buf(struct esh_ctx *c, struct esh_strbuf *b);
int  esh_check(struct esh_ctx *c, const char *text, int len);
char *esh_capture(struct esh_ctx *c, const char *p, int len, int *outlen);
void esh_syntax_error(struct esh_ctx *c, const struct tok *t);

/* lineedit.c */
void esh_hist_add(struct esh_ctx *c, const char *line);
const char *esh_hist_get(struct esh_ctx *c, int idx);

/* shell.c */
int  esh_finish(struct esh_ctx *c);
extern struct esh_cmd_table *esh_tables;

/* command tables */
extern struct esh_cmd_table esh_core_cmds;
extern struct esh_cmd_table esh_file_cmds;
#if ESH_EDIT
extern struct esh_cmd_table esh_edit_cmds;
#endif
#if ESH_NET
extern struct esh_cmd_table esh_net_cmds;
extern struct esh_cmd_table esh_http_cmds;
#if ESH_OTA
extern struct esh_cmd_table esh_ota_cmds;
#endif
#endif
#if ESH_DISP
extern struct esh_cmd_table esh_disp_cmds;
/* the display's hold by shell c, if any, ended (disp show) */
void esh_disp_release(struct esh_ctx *c);
#endif
#if ESH_CLOCK
extern struct esh_cmd_table esh_time_cmds;
#endif
#if ESH_XMODEM
extern struct esh_cmd_table esh_xmodem_cmds;
#endif
#if ESH_JSON
extern struct esh_cmd_table esh_json_cmds;
#endif
#if ESH_KV
extern struct esh_cmd_table esh_kv_cmds;
#endif

#endif
