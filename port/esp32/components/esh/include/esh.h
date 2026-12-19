/*
 * esh - the shell as a component of an ESP-IDF or ESP8266_RTOS_SDK
 * application: a shell on the console and one per telnet client, to
 * inspect and change a running application.
 *
 * The component registers and starts nothing by itself: the application
 * calls esh_init(), registers the command groups it wants, and starts the
 * services it wants (the shell on the console, telnet, the Bluetooth
 * keyboard, buttons). The firmware of esp32shell (main/main.c) does all
 * of them; esh_start() does the same from an esh_config:
 *
 *     void app_main(void)
 *     {
 *         struct esh_config cfg = ESH_CONFIG_DEFAULT();
 *
 *         ... NVS, network, file systems ...
 *         esh_mount("", "/littlefs", 0, NULL, NULL);  // files, if any
 *         esh_register(&my_cmds);                 // the application's commands
 *         esh_start(&cfg);
 *         ... the application goes on ...
 *     }
 *
 * An application with its own console (ebasic's SHELL) only calls
 * esh_init() and registers what it wants, then runs a shell on a stream
 * of its own, from a task of esh_stack() bytes:
 *
 *     esh_init(NULL);                     // ESH_CONFIG_EMBEDDED()
 *     esh_register(&esh_fs_cmds);         // the groups it wants
 *     ...
 *     c = esh_new_shell(&my_stream);      // once, kept for the next times
 *     esh_repl(c);                        // until "exit"
 *     esh_run(c, "ls -l", 5);             // or one command line
 */
#ifndef ESH_H
#define ESH_H

/* menuconfig's settings on ESP; elsewhere (the Wio Terminal), the same
 * CONFIG_ESH_* given by the build
 */
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#include "sh.h"

/* who reads the console */
#define ESH_CONSOLE_NONE  0     /* telnet only */
#define ESH_CONSOLE_UART  1     /* UART0 */
#define ESH_CONSOLE_USB   2     /* the USB Serial/JTAG port */

struct esh_config {
	int console;            /* ESH_CONSOLE_* */
	int uart_baud;          /* when esh installs the UART driver */
	int telnet_port;        /* 0: no telnet server */
	int sessions;           /* telnet sessions at once */
	int stack;              /* of each shell task, in bytes */
	const char *profile;    /* sourced by each console shell, or NULL */
	const char *autorun;    /* exec'd by the first one, or NULL */
	const char *tz;         /* initial $TZ of the shells, NULL or "": UTC */
	const char *version;    /* the firmware's, shown in the banner, or NULL */
	/* for esh_start() only */
	int bt_keyboard;        /* starts the Bluetooth keyboard, when built in */
	const char *buttons;    /* pins of buttons followed, "12,13", or NULL */
};

#if CONFIG_ESH_CONSOLE_USB
#define ESH_CONSOLE_CFG ESH_CONSOLE_USB
#elif CONFIG_ESH_CONSOLE_NONE
#define ESH_CONSOLE_CFG ESH_CONSOLE_NONE
#else
#define ESH_CONSOLE_CFG ESH_CONSOLE_UART
#endif
#ifndef CONFIG_ESH_UART_BAUD
#define CONFIG_ESH_UART_BAUD 115200
#endif
#ifndef CONFIG_ESH_TZ
#define CONFIG_ESH_TZ ""
#endif
#ifndef CONFIG_ESH_SESSIONS
#define CONFIG_ESH_SESSIONS 1
#endif
#ifndef CONFIG_ESH_BUTTONS
#define CONFIG_ESH_BUTTONS ""
#endif

/* the settings of menuconfig (menu "esh") */
#define ESH_CONFIG_DEFAULT() {                          \
	.console = ESH_CONSOLE_CFG,                     \
	.uart_baud = CONFIG_ESH_UART_BAUD,              \
	.telnet_port = CONFIG_ESH_TELNET_PORT,          \
	.sessions = CONFIG_ESH_SESSIONS,                \
	.stack = CONFIG_ESH_STACK,                      \
	.profile = "profile",                           \
	.autorun = "autorun",                           \
	.tz = CONFIG_ESH_TZ,                            \
	.bt_keyboard = 1,                               \
	.buttons = CONFIG_ESH_BUTTONS,                  \
}

/* for esh_init() alone: the settings of the shells, no service */
#define ESH_CONFIG_EMBEDDED() {                         \
	.console = ESH_CONSOLE_NONE,                    \
	.stack = CONFIG_ESH_STACK,                      \
	.tz = CONFIG_ESH_TZ,                            \
}

/* esh_init(cfg), esh_register_board_cmds(), then the services of cfg:
 * the console (esh_console_open()), telnet, the Bluetooth keyboard, the
 * buttons, and the shell on the console (esh_console_shell()). Once
 * only; cfg NULL: ESH_CONFIG_DEFAULT(). 0 if OK
 */
int esh_start(const struct esh_config *cfg);

/* the settings of the shells (stack, $TZ, version; cfg NULL:
 * ESH_CONFIG_EMBEDDED()) and esh's locks: nothing registered, started
 * or taken. First, once. 0 if OK
 */
int esh_init(const struct esh_config *cfg);

/* the command groups of the board, for esh_register(): the system
 * (wifi, reboot, free, gpio...), the files (mount, df), the hardware
 * (i2c, spi, adc, pwm, rtc...), the jobs (every, at), the buttons and,
 * when built in, the Bluetooth keyboard; esh_register_board_cmds()
 * registers them all
 */
extern struct esh_cmd_table esh_esp_cmds, esh_fs_cmds, esh_hw_cmds, esh_job_cmds,
	esh_btn_cmds, esh_bt_cmds;
void esh_register_board_cmds(void);

/* the services, each when the application wants it, after esh_init():
 *   esh_console_open()   reads the console (ESH_CONSOLE_UART at baud,
 *                        its pins reserved, or ESH_CONSOLE_USB), and
 *                        registers "ctty"
 *   esh_console_shell()  the shell on it, sourcing "profile", the first
 *                        one exec'ing "autorun", a new one whenever one
 *                        ends
 *   esh_telnet_start()   the telnet server, with nsessions at once
 *   esh_bt_start()       the Bluetooth keyboard, when built in
 *   esh_buttons_follow() the buttons on these pins ("12,13") for "button"
 * 0 if OK
 */
int esh_console_open(int kind, int baud);
int esh_console_shell(void);
int esh_telnet_start(int port, int nsessions);
void esh_bt_start(void);
void esh_buttons_follow(const char *pins);

/* a shell on stream s with the settings of esh_init() (stack limit,
 * $TZ), NULL if out of memory; to run in a task of esh_stack() bytes
 */
struct esh_ctx *esh_new_shell(struct esh_stream *s);
int esh_stack(void);

/* file systems mounted by the application, seen by the shell: name "" is
 * the root, another name (without '/') a directory at the root, e.g. "sd".
 * path is the VFS mount point, e.g. "/littlefs". Before or after
 * esh_start(). 0 if OK.
 *
 * info, if not NULL, gives the size and use in kB for "df".
 *
 * check, if not NULL, is for removable media: it is called before a path
 * on the mount is used (at most every 250 ms while it succeeds), by
 * "mount", and when listing the root. It returns 0 if the file system is
 * usable, after mounting it again if needed (a card inserted or swapped
 * since), otherwise -1 and the mount is hidden. It may run in several
 * shells at once.
 */
#define ESH_FLAT 1              /* no directories (SPIFFS) */

int esh_mount(const char *name, const char *path, int flags,
              int (*info)(const char *path, long *total_kb, long *used_kb),
              int (*check)(void));
int esh_unmount(const char *name);

#endif
