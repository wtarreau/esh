/*
 * esh - the shell as a component of an ESP-IDF or ESP8266_RTOS_SDK
 * application: a shell on the console and one per telnet client, to
 * inspect and change a running application.
 *
 * The application sets up what it needs (NVS, network, Wi-Fi, file
 * systems) and calls esh_start(). esh initializes nothing else besides the
 * IP stack, which its sockets need, and the console driver when it reads
 * the console. Its commands act on what is running: "wifi connect" changes
 * the network joined by the application, like an administrator would.
 *
 *     void app_main(void)
 *     {
 *         struct esh_config cfg = ESH_CONFIG_DEFAULT();
 *
 *         ... NVS, network, file systems ...
 *         esh_mount("", "/littlefs", 0, NULL);   // files, if any
 *         sh_register(&my_cmds);                 // the application's commands
 *         esh_start(&cfg);
 *         ... the application goes on ...
 *     }
 */
#ifndef ESH_H
#define ESH_H

#include "sdkconfig.h"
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
	const char *autorun;    /* script run on the console first, or NULL */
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
#ifndef CONFIG_ESH_SESSIONS
#define CONFIG_ESH_SESSIONS 1
#endif

/* the settings of menuconfig (menu "esh") */
#define ESH_CONFIG_DEFAULT() {                          \
	.console = ESH_CONSOLE_CFG,                     \
	.uart_baud = CONFIG_ESH_UART_BAUD,              \
	.telnet_port = CONFIG_ESH_TELNET_PORT,          \
	.sessions = CONFIG_ESH_SESSIONS,                \
	.stack = CONFIG_ESH_STACK,                      \
	.autorun = "autorun",                           \
}

/* starts the shells; once only. cfg NULL: ESH_CONFIG_DEFAULT(). 0 if OK */
int esh_start(const struct esh_config *cfg);

/* file systems mounted by the application, seen by the shell: name "" is
 * the root, another name (without '/') a directory at the root, e.g. "sd".
 * path is the VFS mount point, e.g. "/littlefs". info, if not NULL, gives
 * the size and use in kB for "df". Before or after esh_start(), e.g. when
 * a card is inserted. 0 if OK.
 */
#define ESH_FLAT 1              /* no directories (SPIFFS) */

int esh_mount(const char *name, const char *path, int flags,
              int (*info)(const char *path, long *total_kb, long *used_kb));
int esh_unmount(const char *name);

#endif
