/*
 * esh - internal declarations shared by the core modules.
 */
#ifndef SH_PRIV_H
#define SH_PRIV_H

#include <string.h>
#include <stdio.h>
#include "sh.h"

/* keeps large frames of recursive parse functions apart */
#ifdef __GNUC__
#define SH_NOINLINE __attribute__((noinline))
#else
#define SH_NOINLINE
#endif

/* error states (c->err): anything non-zero unwinds to the top level */
enum { SH_EOK = 0, SH_ESYNTAX, SH_EINCOMPLETE, SH_EINTR, SH_EFATAL };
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
struct sh_src {
	const char *base, *p, *end;
	const char *hd_op, *hd_end;
};

struct sh_strbuf {
	char *s;
	int len, cap;
};

/* NUL-separated list of fields being built by expansion */
struct fields {
	struct sh_strbuf b;
	int n, open;
	/* globbing, in X_FIELDS mode: the current field as a pattern (its
	 * quoted *?[]\ escaped), wild 1 if an unquoted * ? or [...] came
	 * (2: a "[" so far), where the field starts in b
	 */
	struct sh_strbuf pat;
	int wild, start;
};

struct sh_var {
	struct sh_var *next;
	char *val;
	char name[1];
};

struct sh_func {
	struct sh_func *next;
	int refs, dead, len;
	char *body;
	char name[1];
};

struct sh_local {
	struct sh_local *next;
	char *val;               /* NULL if it was unset */
	char name[1];
};

struct sh_frame {
	struct sh_frame *up;
	struct sh_local *locals;
	int argc;                /* caller's positional parameters */
	char **argv;
	char **owned;            /* storage allocated by 'set --' in this frame */
};

struct sh_bufio {
	struct sh_io io;
	char *data;
	int len, cap, pos, max, overflow;
};

struct sh_conio {
	struct sh_io io;
	struct sh_ctx *c;
};

struct sh_ctx {
	struct sh_stream *con;
	struct sh_conio conio;
	struct sh_io *fd[SH_MAX_FD];
	struct sh_src *src;
	struct sh_var *vars;
	struct sh_func *funcs;
	struct sh_frame root, *frame;
	int argc;
	char **argv;
	char *arg0;
	int status, flow, flow_n, err, depth, nest, loops;
	char *exec_s;            /* FL_EXEC: the script's text, exec_len bytes, */
	struct sh_func *exec_fn; /* or the function (referenced) to call, */
	int exec_len, exec_argc; /* and the arguments (one block), or NULL */
	char **exec_argv;
	int brk, xtrace, last_cr, subst_status;   /* brk: BRK_* */
	char *cin;               /* line being read by a command on the console */
	unsigned char erase;     /* extra erase key, in addition to ^H and ^? */
	unsigned char noecho;    /* "stty -echo": the line editor echoes nothing */
	int cin_len, cin_pos;
	unsigned long last_poll, rnd;
	unsigned char ta[16];    /* type-ahead collected while polling for ^C */
	int ta_len;
	sh_cmd_fn notfound;
	void *user;
	char num[24];
	char cwd[SH_PATH_MAX];   /* current directory, "" for the root */
	char *stack_top;         /* stack at the outermost exec_text() */
	unsigned long stack_max; /* bytes usable from there, 0: unchecked */
	int hist_len;
	char hist[SH_HIST_SIZE];
};

/* exec.c */
int  stack_low(struct sh_ctx *c);

/* exec.c: a function called (argv[0] its name) */
void sh_call_func(struct sh_ctx *c, struct sh_func *fn, int argc, char **argv);

/* shell.c: a script file loaded, and its syntax checked if asked (0,
 * else the status after telling why); "exec"'s script (b's text) or
 * function (fn, argv[0] its name) made pending, then run in place of the
 * text which ended
 */
int  sh_load_script(struct sh_ctx *c, const char *name, struct sh_strbuf *b, int check);
int  sh_set_exec(struct sh_ctx *c, struct sh_strbuf *b, struct sh_func *fn, int argc, char **argv);
void sh_run_exec(struct sh_ctx *c);

/* util.c */
int  sb_add(struct sh_strbuf *b, const char *p, int n);
int  sb_addc(struct sh_strbuf *b, int ch);
int  sb_adds(struct sh_strbuf *b, const char *s);
int  sb_printf(struct sh_strbuf *b, const char *fmt, ...) SH_PRINTF(2, 3);
char *sb_str(struct sh_strbuf *b);
char *sb_take(struct sh_strbuf *b);
void sb_free(struct sh_strbuf *b);
void fields_close(struct fields *f);
void fields_free(struct fields *f);
char *sh_strdup(const char *s);
char *sh_strndup(const char *s, int n);
int  is_name1(int ch);
int  is_namec(int ch);
int  is_name(const char *s);
int  pmatch(const char *p, const char *pe, const char *s, const char *se);
int  sh_unescape(const char *s, struct sh_strbuf *out);

/* io.c */
struct sh_bufio *bufio_new(int max);
struct sh_bufio *bufio_str(char *s, int len);     /* takes ownership of s */
char *bufio_take(struct sh_bufio *b, int *len);
int  sh_con_getc(struct sh_ctx *c, int timeout_ms);
void sh_con_write(struct sh_ctx *c, const char *p, int n);
int  sh_read_line(struct sh_ctx *c, int fd, struct sh_strbuf *b, const char *prompt, int timeout_ms);
extern const struct sh_io_ops sh_conio_ops;

/* vars.c */
const char *sh_getvarn(struct sh_ctx *c, const char *name, int n);
int  sh_setvarn(struct sh_ctx *c, const char *name, int n, const char *val, int vlen);
int  sh_unsetvarn(struct sh_ctx *c, const char *name, int n);
int  sh_local(struct sh_ctx *c, const char *name, int n);
void frame_restore(struct sh_ctx *c, struct sh_frame *fr);
struct sh_func *func_find(struct sh_ctx *c, const char *name, int n);
int  func_define(struct sh_ctx *c, const char *name, int n, const char *body, int len);
int  func_unset(struct sh_ctx *c, const char *name);
void func_release(struct sh_ctx *c, struct sh_func *f);
void vars_free(struct sh_ctx *c);

/* lex.c */
void lex_next(struct sh_ctx *c, struct tok *t);
void lex_peek(struct sh_ctx *c, struct tok *t);
const char *scan_squote(const char *p, const char *e);
const char *scan_dquote(const char *p, const char *e);
const char *scan_dollar(const char *p, const char *e);
const char *scan_parens(const char *p, const char *e);
int  heredoc_locate(struct sh_ctx *c, const char *d, int dl, int strip, const char **b, const char **be);

/* expand.c */
void expand(struct sh_ctx *c, const char *p, const char *e, int mode, struct fields *f);
void expand_word(struct sh_ctx *c, const char *p, const char *e, struct fields *f);
char *expand_str(struct sh_ctx *c, const char *p, const char *e, int mode, int *len);

#if SH_NET
/* cmd_net.c: "host/port" of a /dev/tcp/host/port redirection */
struct sh_io *sh_tcp_open(struct sh_ctx *c, const char *spec);
#endif

/* exec.c */
int  exec_text(struct sh_ctx *c, const char *text, int len, int ex);
int  sh_check(struct sh_ctx *c, const char *text, int len);
char *sh_capture(struct sh_ctx *c, const char *p, int len, int *outlen);
void syntax_error(struct sh_ctx *c, const struct tok *t);

/* lineedit.c */
void hist_add(struct sh_ctx *c, const char *line);
const char *hist_get(struct sh_ctx *c, int idx);

/* shell.c */
int  sh_finish(struct sh_ctx *c);
extern struct sh_cmd_table *sh_tables;

/* command tables */
extern struct sh_cmd_table sh_core_cmds;
extern struct sh_cmd_table sh_file_cmds;
#if SH_EDIT
extern struct sh_cmd_table sh_edit_cmds;
#endif
#if SH_NET
extern struct sh_cmd_table sh_net_cmds;
extern struct sh_cmd_table sh_http_cmds;
#endif
#if SH_DISP
extern struct sh_cmd_table sh_disp_cmds;
#endif
#if SH_CLOCK
extern struct sh_cmd_table sh_time_cmds;
#endif
#if SH_XMODEM
extern struct sh_cmd_table sh_xmodem_cmds;
#endif
#if SH_JSON
extern struct sh_cmd_table sh_json_cmds;
#endif
#if SH_KV
extern struct sh_cmd_table sh_kv_cmds;
#endif

#endif
