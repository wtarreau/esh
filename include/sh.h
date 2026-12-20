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

typedef long esh_int;

#ifdef __GNUC__
#define ESH_PRINTF(f, a) __attribute__((format(printf, f, a)))
#else
#define ESH_PRINTF(f, a)
#endif
struct esh_ctx;

/*
 * I/O objects behind file descriptors 0..ESH_MAX_FD-1 (console, files,
 * sockets, memory buffers...). Extensions may define their own by
 * embedding a struct esh_io as first member and calling esh_io_init().
 * They are reference-counted since several descriptors may share one
 * (e.g. after "exec 4>&3"): esh_io_init() gives the caller the first
 * reference, and close() is called when the last one is dropped.
 */
struct esh_io;
struct esh_io_ops {
	int  (*getch)(struct esh_io *io, int timeout_ms);      /* byte, ESH_EOF, ESH_TIMEOUT */
	int  (*write)(struct esh_io *io, const char *buf, int len);
	long (*seek)(struct esh_io *io, long off, int whence);  /* may be NULL */
	void (*close)(struct esh_io *io);                       /* may be NULL */
};
struct esh_io {
	const struct esh_io_ops *ops;
	int unget;
	int refs;
};

/* commands: return the exit status (0 = success) */
typedef int (*esh_cmd_fn)(struct esh_ctx *c, int argc, char **argv);
struct esh_subcmd {
	const char *name;
	esh_cmd_fn fn;
	const char *help;   /* "name args - description" */
};
struct esh_cmd {
	const char *name;
	esh_cmd_fn fn;
	const char *help;   /* "usage - description", may span lines */
	const struct esh_subcmd *sub;    /* its sub-commands, ESH_SUB(tbl) */
	int nsub;
};

/* the sub-commands of an entry: { "kv", c_kv, "kv ...", ESH_SUB(kv_sub) },
 * dispatched by esh_subcmd(), listed by "help kv" and wrong usages
 */
#define ESH_SUB(tbl) (tbl), (int)(sizeof(tbl) / sizeof((tbl)[0]))
struct esh_cmd_table {
	const struct esh_cmd *cmds;
	int count;
	struct esh_cmd_table *next;
};

/*
 * ESH_CMD_TABLE(wifi_cmds, { "wifi", cmd_wifi, "wifi connect|scan|status" }, ...);
 * then esh_register(&wifi_cmds) once at init. Most entries leave out the
 * sub-commands, which -Wextra would report for each.
 */
#define ESH_CMD_TABLE(id, ...)                                              \
	_Pragma("GCC diagnostic push")                                     \
	_Pragma("GCC diagnostic ignored \"-Wmissing-field-initializers\"") \
	static const struct esh_cmd id##_list[] = { __VA_ARGS__ };          \
	_Pragma("GCC diagnostic pop")                                      \
	struct esh_cmd_table id = { id##_list,                              \
		sizeof(id##_list) / sizeof(id##_list[0]), 0 }

/* context life cycle */
struct esh_ctx *esh_new(struct esh_stream *con);
void esh_destroy(struct esh_ctx *c);
int  esh_repl(struct esh_ctx *c);                         /* interactive loop until exit/EOF */
int  esh_run(struct esh_ctx *c, const char *text, int len);
int  esh_source(struct esh_ctx *c, const char *name, int argc, char **argv);
void esh_set_args(struct esh_ctx *c, const char *arg0, int argc, char **argv);
void esh_set_notfound(struct esh_ctx *c, esh_cmd_fn fn);  /* return <0 if not found */
void esh_set_user(struct esh_ctx *c, void *user);
/* what "ps" calls the shell: "console", "telnet a.b.c.d:port"... ("shell"
 * by default)
 */
void esh_set_name(struct esh_ctx *c, const char *name);
/* stack the shell may use below the esh_repl/esh_run/esh_source call, which
 * should leave room for the deepest libc and port calls: deeper nesting
 * is refused. 0 (the default) does not check.
 */
void esh_set_stack(struct esh_ctx *c, unsigned long bytes);
/* dst given the variables, functions and current directory of src, for
 * a shell going on in the background with what its creator defined: 0,
 * -1 if out of memory (dst then has part of them)
 */
int  esh_copy_env(struct esh_ctx *dst, struct esh_ctx *src);
/* the version of the program, sent by "http" as "User-Agent: esh/<v>",
 * NULL if unknown; set at build time by ESH_VERSION_H (a header defining
 * ESH_VERSION, as tools/version.sh -o writes), or by the program
 */
extern const char *esh_version;
/* when it was built ("2026-12-20 23:20 UTC"), shown by "version", NULL if
 * unknown: two images of the same version are told apart by it
 */
extern const char *esh_build;
void *esh_user(struct esh_ctx *c);
struct esh_stream *esh_console(struct esh_ctx *c);
int  esh_exited(struct esh_ctx *c);
/* 1 if c ended on "kill -HUP" (the console then runs "autorun" again) */
int  esh_hungup(struct esh_ctx *c);
int  esh_status(struct esh_ctx *c);

/* commands */
void esh_register(struct esh_cmd_table *t);
const struct esh_cmd *esh_find_cmd(const char *name);
/* dispatches argv[1] to the sub-commands of argv[0]'s entry (called with
 * argc-1, argv+1); "cmd help" prints the help
 */
int  esh_subcmd(struct esh_ctx *c, int argc, char **argv);
/* the whole help of the command (its line and sub-commands), on stdout
 * or as a usage on stderr
 */
void esh_help(struct esh_ctx *c, const struct esh_cmd *cmd, int usage);
int  esh_usage(struct esh_ctx *c, const char *name);    /* prints the help, returns 2 */

/* I/O for commands; fd 0/1/2 follow redirections */
int  esh_write(struct esh_ctx *c, int fd, const void *buf, int len);
int  esh_puts(struct esh_ctx *c, const char *s);
int  esh_printf(struct esh_ctx *c, const char *fmt, ...) ESH_PRINTF(2, 3);
int  esh_eprintf(struct esh_ctx *c, const char *fmt, ...) ESH_PRINTF(2, 3);
int  esh_fdprintf(struct esh_ctx *c, int fd, const char *fmt, ...) ESH_PRINTF(3, 4);
int  esh_vfdprintf(struct esh_ctx *c, int fd, const char *fmt, va_list ap) ESH_PRINTF(3, 0);
/* libc-independent formatting: %[-+ 0#][width|*][.prec|.*][l|ll]{d,i,u,x,X,o,c,s,p} */
int  esh_snprintf(char *buf, int size, const char *fmt, ...) ESH_PRINTF(3, 4);
int  esh_vsnprintf(char *buf, int size, const char *fmt, va_list ap) ESH_PRINTF(3, 0);
int  esh_getc(struct esh_ctx *c, int fd, int timeout_ms);
/* console line editor: returns length, -1 on EOF, -2 on ^C */
int  esh_readline(struct esh_ctx *c, const char *prompt, char *buf, int size, const char *init);
int  esh_break(struct esh_ctx *c);                       /* non-zero once ^C was hit */
/* waits up to ms for a key or a signal (where the console can be woken,
 * else 50 ms at most), then esh_break() looks at once: a command which
 * waits loops on both, as sleep does
 */
void esh_wait(struct esh_ctx *c, unsigned long ms);
void esh_hexdump(struct esh_ctx *c, unsigned long addr, const void *buf, int len);
int  esh_fd_is_console(struct esh_ctx *c, int fd);

/* I/O objects and file descriptors */
void esh_io_init(struct esh_io *io, const struct esh_io_ops *ops);
int  esh_io_getc(struct esh_io *io, int timeout_ms);
struct esh_io *esh_io_ref(struct esh_io *io);
void esh_io_unref(struct esh_io *io);                  /* closes on last reference */
/* file name -> path from the root of the file system, resolved against
 * the current directory; NULL if too long
 */
const char *esh_path(struct esh_ctx *c, const char *name, char *buf, int size);
struct esh_io *esh_file_open(struct esh_ctx *c, const char *name, const char *mode);
struct esh_io *esh_get_io(struct esh_ctx *c, int fd);
int  esh_fd_arg(struct esh_ctx *c, const char *spec);   /* "3" -> 3 if open, else error, -1 */
/* installs io (taking over the caller's reference) on descriptor <spec>
 * which is either a number, or a variable name receiving the number of the
 * first free descriptor >= 3. Returns the descriptor or -1 (io released).
 */
int  esh_fd_new(struct esh_ctx *c, const char *spec, struct esh_io *io);
void esh_fd_set(struct esh_ctx *c, int fd, struct esh_io *io); /* replaces, NULL closes */
int  esh_fd_free(struct esh_ctx *c);                    /* first free fd >= 3, or -1 */

/* variables and numbers */
const char *esh_getvar(struct esh_ctx *c, const char *name);
int  esh_setvar(struct esh_ctx *c, const char *name, const char *val);
int  esh_setvar_int(struct esh_ctx *c, const char *name, esh_int v);
int  esh_unsetvar(struct esh_ctx *c, const char *name);
int  esh_parse_int(const char *s, esh_int *v);          /* 0x.., 0b.., 0.., decimal */
int  esh_eval(struct esh_ctx *c, const char *expr, esh_int *v);
int  esh_arg_int(struct esh_ctx *c, const char *s, esh_int *v);  /* expression, prints errors */

/* options of a command, as POSIX's getopt() but with its state in g, so
 * that shells running at once do not mix theirs:
 *
 *     struct esh_getopt g = ESH_GETOPT_INIT;
 *
 *     while ((o = esh_getopt(c, &g, argc, argv, "vp:")) != -1)
 *         switch (o) {
 *         case 'v': verbose = 1; break;
 *         case 'p': port = g.arg; break;
 *         default:  return esh_usage(c, argv[0]);
 *         }
 *     ... the operands from argv[g.ind] ...
 *
 * spec lists the letters, ':' after those taking a value ("-p 80" or
 * "-p80"). Flags may be grouped ("-vq"). The options end at the first
 * operand, at "-" alone (an operand) or after "--" (skipped). Returns
 * the letter, -1 at the end, or '?' after printing "cmd: unknown option
 * -x" or "cmd: -x needs a value". g.ind may start beyond 1, after
 * operands which come first.
 */
struct esh_getopt {
	int ind;                /* the next argument */
	const char *arg;        /* the value of the option returned */
	int pos;                /* in a group of flags: the next letter */
};
#define ESH_GETOPT_INIT { 1, NULL, 0 }
int  esh_getopt(struct esh_ctx *c, struct esh_getopt *g, int argc, char **argv, const char *spec);

#if ESH_DISP
/* a display for "disp" (cmd_disp.c), w x h pixels: draw() sends a
 * rectangle of the framebuffer of palette indexes (bpp 4 or 8, fb_w
 * pixels per row, colors 0xRRGGBB), light() sets the backlight (0-100,
 * NULL: none; turned on at the first drawing), lock(1) / lock(0) around
 * the drawing when several tasks may draw (NULL: none), a recursive lock
 * (a message of "disp" may go to a console on the display). Without one,
 * "disp" draws in PNG pictures only.
 */
struct esh_display {
	int w, h;
	void (*draw)(int x, int y, int w, int h, const uint8_t *fb, int fb_w, int bpp,
	             const uint32_t *pal);
	void (*light)(int pct);
	void (*lock)(int on);
	int bpp;                /* the most bits per pixel the display
	                         * shows: 1 (black and white), 0 or 8 any
	                         */
};
void esh_disp_device(const struct esh_display *d);

/* a console drawn on the display, in the pixels "disp" draws in, by
 * espux's VT100 terminal with the 8x8 or 8x16 font (font_h): open
 * clears it (<0 without display or memory), write takes UTF-8 or
 * Latin-1 (<0 when closed), cursor shows or removes the cursor (to blink
 * it while waiting for keys), reply gives the bytes of the answer to
 * ESC[6n as if typed (<0: none), cols its width (<0 when closed)
 */
int  esh_disp_con_open(int font_h);
void esh_disp_con_close(void);
int  esh_disp_con_write(const void *buf, int len);
void esh_disp_con_cursor(int on);
int  esh_disp_con_reply(void);
int  esh_disp_con_cols(void);
#endif

#if ESH_CLOCK
/* times in a TZ zone, as "date" handles them (cmd_time.c) */
int  esh_time_parse(const char *tz, const char *spec, long long ref, long long *t);
void esh_time_format(const char *tz, long long t, const char *fmt, char *buf, int size);
#endif

#endif
