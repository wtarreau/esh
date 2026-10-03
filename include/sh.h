/*
 * esh - small Bourne-like shell for embedded systems. Public API used by
 * ports and by extension commands.
 */
#ifndef SH_H
#define SH_H

#include <stdarg.h>
#include "sh_config.h"
#include "sh_port.h"

typedef long sh_int;

#ifdef __GNUC__
#define SH_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define SH_PRINTF(f, a)
#endif
struct sh_ctx;

/*
 * I/O objects reachable through handles #0..#N (console, files, sockets,
 * memory buffers...). Extensions may define their own by embedding a
 * struct sh_io as first member and calling sh_io_init().
 */
struct sh_io;
struct sh_io_ops {
	int  (*getc)(struct sh_io *io, int timeout_ms);       /* byte, SH_EOF, SH_TIMEOUT */
	int  (*write)(struct sh_io *io, const char *buf, int len);
	long (*seek)(struct sh_io *io, long off, int whence);  /* may be NULL */
	void (*close)(struct sh_io *io);                       /* may be NULL */
};
struct sh_io {
	const struct sh_io_ops *ops;
	int unget;
};

/* commands: return the exit status (0 = success) */
typedef int (*sh_cmd_fn)(struct sh_ctx *c, int argc, char **argv);
struct sh_cmd {
	const char *name;
	sh_cmd_fn fn;
	const char *help;   /* "usage: one line description" */
};
struct sh_cmd_table {
	const struct sh_cmd *cmds;
	int count;
	struct sh_cmd_table *next;
};

/*
 * SH_CMD_TABLE(wifi_cmds, { "wifi", cmd_wifi, "wifi connect|scan|status" }, ...);
 * then sh_register(&wifi_cmds) once at init.
 */
#define SH_CMD_TABLE(id, ...)                                              \
	static const struct sh_cmd id##_list[] = { __VA_ARGS__ };          \
	struct sh_cmd_table id = { id##_list,                              \
		sizeof(id##_list) / sizeof(id##_list[0]), 0 }

/* context life cycle */
struct sh_ctx *sh_new(struct sh_stream *con);
void sh_destroy(struct sh_ctx *c);
int  sh_repl(struct sh_ctx *c);                         /* interactive loop until exit/EOF */
int  sh_run(struct sh_ctx *c, const char *text, int len);
int  sh_source(struct sh_ctx *c, const char *name, int argc, char **argv);
void sh_set_args(struct sh_ctx *c, const char *arg0, int argc, char **argv);
void sh_set_notfound(struct sh_ctx *c, sh_cmd_fn fn);  /* return <0 if not found */
void sh_set_user(struct sh_ctx *c, void *user);
void *sh_user(struct sh_ctx *c);
struct sh_stream *sh_console(struct sh_ctx *c);
int  sh_exited(struct sh_ctx *c);
int  sh_status(struct sh_ctx *c);

/* commands */
void sh_register(struct sh_cmd_table *t);
const struct sh_cmd *sh_find_cmd(const char *name);
/* dispatches argv[1] to tbl[] (called with argc-1, argv+1) */
int  sh_subcmd(struct sh_ctx *c, int argc, char **argv, const struct sh_cmd *tbl, int n);
int  sh_usage(struct sh_ctx *c, const char *name);    /* prints help line, returns 2 */

/* I/O for commands; fd 0/1/2 follow redirections */
int  sh_write(struct sh_ctx *c, int fd, const void *buf, int len);
int  sh_puts(struct sh_ctx *c, const char *s);
int  sh_printf(struct sh_ctx *c, const char *fmt, ...) SH_PRINTF(2, 3);
int  sh_eprintf(struct sh_ctx *c, const char *fmt, ...) SH_PRINTF(2, 3);
int  sh_fdprintf(struct sh_ctx *c, int fd, const char *fmt, ...) SH_PRINTF(3, 4);
int  sh_vfdprintf(struct sh_ctx *c, int fd, const char *fmt, va_list ap) SH_PRINTF(3, 0);
/* libc-independent formatting: %[-+ 0#][width|*][.prec|.*][l|ll]{d,i,u,x,X,o,c,s,p} */
int  sh_snprintf(char *buf, int size, const char *fmt, ...) SH_PRINTF(3, 4);
int  sh_vsnprintf(char *buf, int size, const char *fmt, va_list ap) SH_PRINTF(3, 0);
int  sh_getc(struct sh_ctx *c, int fd, int timeout_ms);
/* console line editor: returns length, -1 on EOF, -2 on ^C */
int  sh_readline(struct sh_ctx *c, const char *prompt, char *buf, int size, const char *init);
int  sh_break(struct sh_ctx *c);                       /* non-zero once ^C was hit */
void sh_hexdump(struct sh_ctx *c, unsigned long addr, const void *buf, int len);
int  sh_fd_is_console(struct sh_ctx *c, int fd);

/* handles */
void sh_io_init(struct sh_io *io, const struct sh_io_ops *ops);
int  sh_io_getc(struct sh_io *io, int timeout_ms);
void sh_io_close(struct sh_io *io);
struct sh_io *sh_file_open(const char *name, const char *mode);
struct sh_io *sh_get_io(struct sh_ctx *c, int fd);
int  sh_handle(struct sh_ctx *c, const char *spec);   /* "#n" -> n if open, else error, -1 */
/* stores io as "#n" (explicit) or in the first free slot whose "#n" name is
 * assigned to variable <spec>. Closes io on failure. Returns n or -1.
 */
int  sh_handle_new(struct sh_ctx *c, const char *spec, struct sh_io *io);
int  sh_handle_close(struct sh_ctx *c, int fd);

/* variables and numbers */
const char *sh_getvar(struct sh_ctx *c, const char *name);
int  sh_setvar(struct sh_ctx *c, const char *name, const char *val);
int  sh_setvar_int(struct sh_ctx *c, const char *name, sh_int v);
int  sh_unsetvar(struct sh_ctx *c, const char *name);
int  sh_parse_int(const char *s, sh_int *v);          /* 0x.., 0b.., 0.., decimal */
int  sh_eval(struct sh_ctx *c, const char *expr, sh_int *v);
int  sh_arg_int(struct sh_ctx *c, const char *s, sh_int *v);  /* expression, prints errors */

#endif
