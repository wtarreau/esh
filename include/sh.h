/*
 * esh - small Bourne-like shell for embedded systems. Public API used by
 * ports and by extension commands.
 */
#ifndef SH_H
#define SH_H

#include <stdarg.h>
#include <stdint.h>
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
 * I/O objects behind file descriptors 0..SH_MAX_FD-1 (console, files,
 * sockets, memory buffers...). Extensions may define their own by
 * embedding a struct sh_io as first member and calling sh_io_init().
 * They are reference-counted since several descriptors may share one
 * (e.g. after "exec 4>&3"): sh_io_init() gives the caller the first
 * reference, and close() is called when the last one is dropped.
 */
struct sh_io;
struct sh_io_ops {
	int  (*getch)(struct sh_io *io, int timeout_ms);      /* byte, SH_EOF, SH_TIMEOUT */
	int  (*write)(struct sh_io *io, const char *buf, int len);
	long (*seek)(struct sh_io *io, long off, int whence);  /* may be NULL */
	void (*close)(struct sh_io *io);                       /* may be NULL */
};
struct sh_io {
	const struct sh_io_ops *ops;
	int unget;
	int refs;
};

/* commands: return the exit status (0 = success) */
typedef int (*sh_cmd_fn)(struct sh_ctx *c, int argc, char **argv);
struct sh_subcmd {
	const char *name;
	sh_cmd_fn fn;
	const char *help;   /* "name args - description" */
};
struct sh_cmd {
	const char *name;
	sh_cmd_fn fn;
	const char *help;   /* "usage - description", may span lines */
	const struct sh_subcmd *sub;    /* its sub-commands, SH_SUB(tbl) */
	int nsub;
};

/* the sub-commands of an entry: { "kv", c_kv, "kv ...", SH_SUB(kv_sub) },
 * dispatched by sh_subcmd(), listed by "help kv" and wrong usages
 */
#define SH_SUB(tbl) (tbl), (int)(sizeof(tbl) / sizeof((tbl)[0]))
struct sh_cmd_table {
	const struct sh_cmd *cmds;
	int count;
	struct sh_cmd_table *next;
};

/*
 * SH_CMD_TABLE(wifi_cmds, { "wifi", cmd_wifi, "wifi connect|scan|status" }, ...);
 * then sh_register(&wifi_cmds) once at init. Most entries leave out the
 * sub-commands, which -Wextra would report for each.
 */
#define SH_CMD_TABLE(id, ...)                                              \
	_Pragma("GCC diagnostic push")                                     \
	_Pragma("GCC diagnostic ignored \"-Wmissing-field-initializers\"") \
	static const struct sh_cmd id##_list[] = { __VA_ARGS__ };          \
	_Pragma("GCC diagnostic pop")                                      \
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
/* stack the shell may use below the sh_repl/sh_run/sh_source call, which
 * should leave room for the deepest libc and port calls: deeper nesting
 * is refused. 0 (the default) does not check.
 */
void sh_set_stack(struct sh_ctx *c, unsigned long bytes);
/* dst given the variables, functions and current directory of src, for
 * a shell going on in the background with what its creator defined: 0,
 * -1 if out of memory (dst then has part of them)
 */
int  sh_copy_env(struct sh_ctx *dst, struct sh_ctx *src);
/* the version of the program, sent by "http" as "User-Agent: esh/<v>",
 * NULL if unknown; set at build time by SH_VERSION_H (a header defining
 * ESH_VERSION, as tools/version.sh -o writes), or by the program
 */
extern const char *sh_version;
void *sh_user(struct sh_ctx *c);
struct sh_stream *sh_console(struct sh_ctx *c);
int  sh_exited(struct sh_ctx *c);
int  sh_status(struct sh_ctx *c);

/* commands */
void sh_register(struct sh_cmd_table *t);
const struct sh_cmd *sh_find_cmd(const char *name);
/* dispatches argv[1] to the sub-commands of argv[0]'s entry (called with
 * argc-1, argv+1); "cmd help" prints the help
 */
int  sh_subcmd(struct sh_ctx *c, int argc, char **argv);
/* the whole help of the command (its line and sub-commands), on stdout
 * or as a usage on stderr
 */
void sh_help(struct sh_ctx *c, const struct sh_cmd *cmd, int usage);
int  sh_usage(struct sh_ctx *c, const char *name);    /* prints the help, returns 2 */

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

/* I/O objects and file descriptors */
void sh_io_init(struct sh_io *io, const struct sh_io_ops *ops);
int  sh_io_getc(struct sh_io *io, int timeout_ms);
struct sh_io *sh_io_ref(struct sh_io *io);
void sh_io_unref(struct sh_io *io);                  /* closes on last reference */
/* file name -> path from the root of the file system, resolved against
 * the current directory; NULL if too long
 */
const char *sh_path(struct sh_ctx *c, const char *name, char *buf, int size);
struct sh_io *sh_file_open(struct sh_ctx *c, const char *name, const char *mode);
struct sh_io *sh_get_io(struct sh_ctx *c, int fd);
int  sh_fd_arg(struct sh_ctx *c, const char *spec);   /* "3" -> 3 if open, else error, -1 */
/* installs io (taking over the caller's reference) on descriptor <spec>
 * which is either a number, or a variable name receiving the number of the
 * first free descriptor >= 3. Returns the descriptor or -1 (io released).
 */
int  sh_fd_new(struct sh_ctx *c, const char *spec, struct sh_io *io);
void sh_fd_set(struct sh_ctx *c, int fd, struct sh_io *io); /* replaces, NULL closes */
int  sh_fd_free(struct sh_ctx *c);                    /* first free fd >= 3, or -1 */

/* variables and numbers */
const char *sh_getvar(struct sh_ctx *c, const char *name);
int  sh_setvar(struct sh_ctx *c, const char *name, const char *val);
int  sh_setvar_int(struct sh_ctx *c, const char *name, sh_int v);
int  sh_unsetvar(struct sh_ctx *c, const char *name);
int  sh_parse_int(const char *s, sh_int *v);          /* 0x.., 0b.., 0.., decimal */
int  sh_eval(struct sh_ctx *c, const char *expr, sh_int *v);
int  sh_arg_int(struct sh_ctx *c, const char *s, sh_int *v);  /* expression, prints errors */

#if SH_DISP
/* a display for "disp" (cmd_disp.c), w x h pixels: draw() sends a
 * rectangle of the framebuffer of palette indexes (bpp 4 or 8, fb_w
 * pixels per row, colors 0xRRGGBB), light() sets the backlight (0-100,
 * NULL: none; turned on at the first drawing), lock(1) / lock(0) around
 * the drawing when several tasks may draw (NULL: none), a recursive lock
 * (a message of "disp" may go to a console on the display). Without one,
 * "disp" draws in PNG pictures only.
 */
struct sh_display {
	int w, h;
	void (*draw)(int x, int y, int w, int h, const uint8_t *fb, int fb_w, int bpp,
	             const uint32_t *pal);
	void (*light)(int pct);
	void (*lock)(int on);
	int bpp;                /* the most bits per pixel the display
	                         * shows: 1 (black and white), 0 or 8 any
	                         */
};
void sh_disp_device(const struct sh_display *d);

/* a console drawn on the display, in the pixels "disp" draws in, by
 * espux's VT100 terminal with the 8x8 or 8x16 font (font_h): open
 * clears it (<0 without display or memory), write takes UTF-8 or
 * Latin-1 (<0 when closed), cursor shows or removes the cursor (to blink
 * it while waiting for keys), reply gives the bytes of the answer to
 * ESC[6n as if typed (<0: none), cols its width (<0 when closed)
 */
int  sh_disp_con_open(int font_h);
void sh_disp_con_close(void);
int  sh_disp_con_write(const void *buf, int len);
void sh_disp_con_cursor(int on);
int  sh_disp_con_reply(void);
int  sh_disp_con_cols(void);
#endif

#if SH_CLOCK
/* times in a TZ zone, as "date" handles them (cmd_time.c) */
int  sh_time_parse(const char *tz, const char *spec, long long ref, long long *t);
void sh_time_format(const char *tz, long long t, const char *fmt, char *buf, int size);
#endif

#endif
