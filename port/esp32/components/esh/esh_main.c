/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK component: a shell on the console
 * (UART0 or the USB Serial/JTAG port) and one per telnet client, after a
 * password. Each console shell sources "profile", the first one exec's
 * "autorun".
 *
 * The telnet password is kept with espux's strings (ux_kv_*: NVS on ESP,
 * a file on the Wio, namespace "esh") when the application set them up,
 * otherwise it is drawn at each start. It is
 * printed on the console at every start: whoever has access to the board
 * can read it, and "telnetpw" changes it.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "espux_proc.h"
#include "espux_rtos.h"
#include "espux_sys.h"
#include "espux_net.h"
#include "espux_console.h"
#include "espux_hw.h"
#if UX_ESP_IDF
#include "soc/uart_pins.h"
#endif
#include "esh.h"
#include "esh_priv.h"

static struct esh_config cfg;

/* ---- console: UART0 or the USB Serial/JTAG port (espux) ---- */

#if ESH_DISP
static volatile int con_lcd;    /* the console drawn on the display */
static int typed_lcd;           /* the last key came from the BT keyboard */
#endif

/* a key from the console or the Bluetooth keyboard */
static int con_key(int to)
{
#if CONFIG_ESH_BT_KEYBOARD
	/* the keyboard is polled meanwhile */
	int c, slice;

	for (;;) {
		slice = to < 0 || to > 20 ? 20 : to;
		c = ux_console_getc(slice);
		if (c >= 0) {
#if ESH_DISP
			typed_lcd = 0;
#endif
			return c;
		}
		c = esh_bt_key();
		if (c >= 0) {
#if ESH_DISP
			typed_lcd = 1;
#endif
			return c;
		}
		if (to >= 0) {
			to -= slice;
			if (to <= 0)
				return ESH_TIMEOUT;
		}
	}
#else
	int c = ux_console_getc(to);

	return c < 0 ? ESH_TIMEOUT : c;
#endif
}

static int con_getch(struct esh_stream *s, int to)
{
#if ESH_DISP
	/* on the display: its answers first, then the keys, the cursor
	 * blinking meanwhile
	 */
	int c, on = 0, slice;

	if (!con_lcd)
		return con_key(to);
	if ((c = esh_disp_con_reply()) >= 0)
		return c;
	if (!to)
		return con_key(0);
	for (;;) {
		unsigned long t0 = ux_ms();

		esh_disp_con_cursor(on = !on);
		slice = to < 0 || to > 400 ? 400 : to;
		c = con_key(slice);
		/* a slice ended early: woken (a signal) */
		if (c != ESH_TIMEOUT || (long)(ux_ms() - t0) < slice - 10 ||
		    (to >= 0 && (to -= slice) <= 0))
			break;
	}
	if (on)
		esh_disp_con_cursor(0);
	return c;
#else
	return con_key(to);
#endif
}

static int con_write(struct esh_stream *s, const void *buf, int len)
{
#if ESH_DISP
	if (con_lcd && esh_disp_con_write(buf, len) >= 0)
		return len;
#endif
	return ux_console_write(buf, len);
}

/* stty speed */
/* "esh ready", with the firmware's version when it gives one */
static void banner(struct esh_ctx *c)
{
	if (cfg.version)
		esh_printf(c, "esh %s ready. Type 'help' for commands.\n", cfg.version);
	else
		esh_puts(c, "esh ready. Type 'help' for commands.\n");
}

static int con_ctl(struct esh_stream *s, int op, long *val)
{
	long v;

	/* the UART and the USB port never change the bytes */
	if (op == ESH_CTL_BINARY)
		return 0;
#if ESH_DISP
	/* the display's width, for the line editor */
	if (op == ESH_CTL_GET_COLS) {
		if (!con_lcd)
			return -1;
		*val = esh_disp_con_cols();
		return 0;
	}
#endif
	if (op == ESH_CTL_GET_SPEED) {
		v = ux_console_speed();
		if (v < 0)
			return -1;
		*val = v;
		return 0;
	}
	if (op != ESH_CTL_SET_SPEED)
		return -1;
	return ux_console_set_speed(*val) == UX_OK ? 0 : -1;
}

#if !CONFIG_ESH_BT_KEYBOARD
/* a key, or a wake (a signal for its shell): where the UART can be
 * woken, set by esh_console_open(); on the display, 50 ms at most (its
 * cursor blinks). Not with the Bluetooth keyboard, which is polled.
 */
static int con_wait(struct esh_stream *s, int to)
{
	(void)s;
#if ESH_DISP
	if (con_lcd) {
		ux_sleep_ms(to < 0 || to > 50 ? 50 : to);
		return 0;
	}
#endif
	return ux_console_wait(to);
}
#endif

/* ux_proc_set_wake()'s for the console's process */
static void con_wake(void *arg)
{
	(void)arg;
	ux_console_wake();
}

static struct esh_stream con = {
	con_getch, con_write, NULL, ESH_STREAM_TTY | ESH_STREAM_CRLF, NULL, con_ctl, NULL
};

/* messages from esh, lines ending with LF: on the console it reads,
 * otherwise on the system's
 */
static void msg(const char *s)
{
	const char *e;

	if (cfg.console == ESH_CONSOLE_NONE) {
		printf("%s", s);
		return;
	}
	while ((e = strchr(s, '\n'))) {
		con.write(&con, s, e - s);
		con.write(&con, "\r\n", 2);
		s = e + 1;
	}
	if (*s)
		con.write(&con, s, strlen(s));
}

#if ESH_DISP
/* ctty [lcd [8|16] | serial]: where the console's text goes, the keys
 * coming from everywhere; alone: where the last key came from (the
 * Bluetooth keyboard types on the display)
 */
static int c_ctty(struct esh_ctx *c, int argc, char **argv)
{
	int lcd, fh = 16;

	if (argc == 1)
		lcd = typed_lcd;
	else if (!strcmp(argv[1], "lcd") && argc <= 3) {
		lcd = 1;
		if (argc == 3) {
			if (strcmp(argv[2], "8") && strcmp(argv[2], "16"))
				return esh_usage(c, argv[0]);
			fh = argv[2][0] == '8' ? 8 : 16;
		}
	} else if (!strcmp(argv[1], "serial") && argc == 2)
		lcd = 0;
	else
		return esh_usage(c, argv[0]);
	if (lcd == con_lcd && argc < 3)
		return 0;
	if (lcd && esh_disp_con_open(fh) < 0) {
		esh_eprintf(c, "ctty: no display\n");
		return 1;
	}
	if (!lcd) {
		con_lcd = 0;
		esh_disp_con_close();
		ux_console_write("\r\n", 2);
	} else
		con_lcd = 1;
	return 0;
}

ESH_CMD_TABLE(esh_ctty_cmds,
	{ "ctty", c_ctty, "ctty [lcd [8|16] | serial] - the console on the display or the serial port" },
);
#endif

struct esh_stream *esh_boot_console(void)
{
	return cfg.console == ESH_CONSOLE_NONE ? NULL : &con;
}

int esh_stack(void)
{
	return cfg.stack;
}

/* a shell on stream s, with the configured settings */
struct esh_ctx *esh_new_shell(struct esh_stream *s)
{
	struct esh_ctx *c = esh_new(s);

	if (c) {
		/* below the deepest nesting accepted, for libc, lwIP and
		 * the file system
		 */
		esh_set_stack(c, cfg.stack - ESH_STACK_RESERVE);
		if (cfg.tz && *cfg.tz)
			esh_setvar(c, "TZ", cfg.tz);
	}
	return c;
}

/* 1 if file name exists */
static int exists(const char *name)
{
	void *f = name ? esh_port_fs_open(name, "r") : NULL;

	if (f)
		esh_port_fs_close(f);
	return !!f;
}

/* As a Unix console's getty: a shell, then a new one whenever it ends
 * ("exit", or what "exec" ran stopping, by ^C or "kill" too), so that
 * nothing a stopped program loaded stays. Each sources "profile" (the
 * console's settings: ^C there only stops the file); the first one also
 * runs "autorun" in its place, "exec autorun": what starts the board's
 * program, run again only after a "kill -HUP" of the console's shell, as
 * init reads its configuration again (to restart a program updated over
 * telnet).
 */
static void console_task(void *arg)
{
	struct esh_ctx *c;
	int again = 1, skip = 0;

	/* init, process 1 for good: its shells come and go, "kill -HUP 1"
	 * always reaches the one running
	 */
	ux_proc_attach_init("console");
	ux_proc_set_stack(cfg.stack);
	/* its shells wait in the UART: a signal posts there */
	if (con.wait)
		ux_proc_set_wake(con_wake, NULL);
	/* as iot-core did: a button held at startup to get a shell without
	 * the scripts which would take the board over
	 */
	if ((cfg.profile || cfg.autorun) && esh_buttons_held()) {
		msg("esh: button held, profile and autorun skipped\n");
		skip = 1;
	}
	for (;;) {
		c = esh_new_shell(&con);
		if (!c) {
			msg("esh: out of memory\n");
			vTaskDelay(pdMS_TO_TICKS(1000));
			continue;
		}
		esh_set_name(c, "console");
		if (!skip && exists(cfg.profile))
			esh_source(c, cfg.profile, 0, NULL);
		if (again && !skip && exists(cfg.autorun)) {
			char line[48];

			esh_snprintf(line, sizeof(line), "exec %s", cfg.autorun);
			esh_run(c, line, strlen(line));
		}
		if (!esh_exited(c)) {
			if (again)
				banner(c);
			esh_repl(c);
		}
		again = esh_hungup(c);
		esh_destroy(c);
		/* the held button only spared the first shell */
		skip = 0;
		/* never a busy loop, should the console end at once */
		vTaskDelay(1);
	}
}

/* ---- telnet password ---- */

#define PW_MAX 32

static char password[PW_MAX];	/* "" without password */
static int pw_saved;		/* in NVS */

const char *esh_password(void)
{
	return password[0] ? password : NULL;
}

/* letters and digits that cannot be mistaken for one another */
const char *esh_random_password(void)
{
	static const char set[] = "abcdefghijkmnpqrstuvwxyz23456789";
	static char pw[9];
	int i;

	for (i = 0; i < 8; i++)
		pw[i] = set[ux_random() % (sizeof(set) - 1)];
	pw[i] = 0;
	return pw;
}

int esh_set_password(const char *pw)
{
	int saved;

	if (!*pw || strlen(pw) >= PW_MAX || strpbrk(pw, " \t"))
		return -1;
	saved = ux_kv_set("esh", "telnet_pw", pw) == UX_OK;
	strcpy(password, pw);
	pw_saved = saved;
	return saved ? 0 : 1;
}

#if UX_HAVE_NET
/* the saved password, or a new one, saved if possible */
static void pw_init(void)
{
	if (ux_kv_get("esh", "telnet_pw", password, sizeof(password)) != UX_OK)
		password[0] = 0;
	pw_saved = password[0] != 0;
	if (!pw_saved)
		esh_set_password(esh_random_password());
}
#endif

/* ---- telnet sessions, where espux has a network ---- */

#if UX_HAVE_NET

struct tsession {
	struct esh_stream s;
	int sock, tstate, len, pos;
	int binary;                     /* no CR handling, IAC doubled */
	unsigned char buf[128];
	char peer[24];                  /* a.b.c.d:port, for "ps" */
};

static SemaphoreHandle_t sessions;	/* free session slots */

/* bytes from the client, without the telnet commands; the LF or NUL that
 * clients send after CR is dropped, but in binary mode
 */
static int tel_getch(struct esh_stream *s, int timeout_ms)
{
	struct tsession *t = s->priv;
	unsigned char ch;
	int n;

	for (;;) {
		while (t->pos < t->len) {
			ch = t->buf[t->pos++];
			switch (t->tstate) {
			case 0:
			case 5:
				if (t->tstate == 5 && (ch == '\n' || ch == 0)) {
					t->tstate = 0;
					break;
				}
				if (ch != 255) {
					t->tstate = ch == '\r' && !t->binary ? 5 : 0;
					return ch;
				}
				t->tstate = 1;
				break;
			case 1:
				if (ch == 255) {
					t->tstate = 0;
					return ch;
				}
				t->tstate = ch == 250 ? 3 : (ch >= 251 ? 2 : 0);
				break;
			case 2:
				t->tstate = 0;
				break;
			case 3:
				if (ch == 255)
					t->tstate = 4;
				break;
			case 4:
				t->tstate = ch == 240 ? 0 : 3;
				break;
			}
		}
		n = esh_port_sock_recv(t->sock, t->buf, sizeof(t->buf), timeout_ms);
		if (n == ESH_TIMEOUT)
			return ESH_TIMEOUT;
		if (n <= 0)
			return ESH_EOF;
		t->len = n;
		t->pos = 0;
	}
}

static int tel_write(struct esh_stream *s, const void *buf, int len)
{
	struct tsession *t = s->priv;
	const unsigned char *p = buf, *e;
	int n, done = 0;

	if (!t->binary)
		return esh_port_sock_send(t->sock, buf, len, -1, NULL, NULL);
	/* 255 is telnet's IAC: sent twice */
	while (done < len) {
		e = memchr(p + done, 255, len - done);
		n = e ? e - (p + done) + 1 : len - done;
		if (esh_port_sock_send(t->sock, p + done, n, -1, NULL, NULL) != n ||
		    (e && esh_port_sock_send(t->sock, e, 1, -1, NULL, NULL) != 1))
			return -1;
		done += n;
	}
	return len;
}

/* binary mode: asked to the client (WILL and DO TRANSMIT-BINARY), so that
 * it neither adds nor removes anything around CR
 */
static int tel_ctl(struct esh_stream *s, int op, long *val)
{
	struct tsession *t = s->priv;
	unsigned char nego[6] = { 255, 251, 0, 255, 253, 0 };

	if (op != ESH_CTL_BINARY)
		return -1;
	if (!*val) {
		nego[1] = 252;
		nego[4] = 254;
	}
	t->binary = 0;
	esh_port_sock_send(t->sock, nego, sizeof(nego), -1, NULL, NULL);
	t->binary = *val != 0;
	return 0;
}

/* compares in a time independent of where they differ */
static int pw_equal(const char *a, const char *b)
{
	int i, d = strlen(a) ^ strlen(b);

	for (i = 0; i < PW_MAX && (a[i] || b[i]); i++)
		d |= a[i] ^ b[i];
	return !d;
}

/* 0 once the client gave the password, three attempts */
static int tel_login(struct tsession *t)
{
	char line[PW_MAX], pw[PW_MAX];
	int tries, n, ch;

	if (!password[0])
		return 0;
	for (tries = 0; tries < 3; tries++) {
		tel_write(&t->s, "password: ", 10);
		n = 0;
		for (;;) {
			ch = tel_getch(&t->s, 60000);
			if (ch < 0)
				return -1;
			if (ch == '\r' || ch == '\n')
				break;
			if ((ch == 8 || ch == 127) && n)
				n--;
			else if (ch >= ' ' && n < PW_MAX - 1)
				line[n++] = ch;
		}
		line[n] = 0;
		tel_write(&t->s, "\r\n", 2);
		strcpy(pw, password);	/* "telnetpw" may change it meanwhile */
		if (pw_equal(line, pw))
			return 0;
		ux_sleep_ms(2000);
		tel_write(&t->s, "wrong password\r\n", 16);
	}
	return -1;
}

static void session_task(void *arg)
{
	/* IAC WILL ECHO, IAC WILL SUPPRESS-GO-AHEAD: character mode */
	static const unsigned char nego[] = { 255, 251, 1, 255, 251, 3 };
	struct tsession *t = arg;
	struct esh_ctx *c;

	esh_port_sock_send(t->sock, nego, sizeof(nego), -1, NULL, NULL);
	if (!tel_login(t) && (c = esh_new_shell(&t->s))) {
		char name[32];

		snprintf(name, sizeof(name), "telnet %s", t->peer);
		esh_set_name(c, name);
		banner(c);
		esh_repl(c);
		esh_destroy(c);
	}
	esh_port_sock_close(t->sock);
	free(t);
	xSemaphoreGive(sessions);
	vTaskDelete(NULL);
}

static void telnet_task(void *arg)
{
	struct tsession *t;
	char peer[24];
	int l, sock;

	while ((l = esh_port_tcp_listen(cfg.telnet_port)) < 0)
		ux_sleep_ms(1000);
	for (;;) {
		sock = esh_port_tcp_accept(l, -1, peer, sizeof(peer));
		if (sock < 0)
			continue;
		t = NULL;
		if (xSemaphoreTake(sessions, 0) == pdTRUE) {
			t = calloc(1, sizeof(*t));
			if (!t)
				xSemaphoreGive(sessions);
		}
		if (!t) {
			esh_port_sock_send(sock, "esh: too many sessions\r\n", 24, -1, NULL, NULL);
			esh_port_sock_close(sock);
			continue;
		}
		t->sock = sock;
		strncpy(t->peer, peer, sizeof(t->peer) - 1);
		t->s.getch = tel_getch;
		t->s.write = tel_write;
		t->s.ctl = tel_ctl;
		t->s.flags = ESH_STREAM_TTY | ESH_STREAM_CRLF;
		t->s.priv = t;
		if (xTaskCreate(session_task, "esh-telnet", UX_STACK(cfg.stack), t, 1, NULL) != pdPASS) {
			xSemaphoreGive(sessions);
			esh_port_sock_close(sock);
			free(t);
		}
	}
}
#endif

/* ---- start ---- */

int esh_init(const struct esh_config *conf)
{
	static const struct esh_config def = ESH_CONFIG_EMBEDDED();
	static int done;

	if (done)
		return -1;
	done = 1;
	cfg = conf ? *conf : def;
	/* the services are started by their own calls below */
	cfg.console = ESH_CONSOLE_NONE;
	cfg.telnet_port = 0;
	if (cfg.version)
		esh_version = cfg.version;
	esh_fs_init();
	ux_hw_init();
	esh_buttons_setup();
	return 0;
}

int esh_console_open(int kind, int baud)
{
	/* the application's settings stay if it installed the driver; a
	 * large input buffer for pasted scripts otherwise
	 */
	if (kind == ESH_CONSOLE_UART) {
		ux_console_open(UX_CON_UART, baud, 2048);
#if !CONFIG_ESH_BT_KEYBOARD
		/* waits ended by a key or a signal (the keyboard is polled) */
		if (ux_console_wakeable())
			con.wait = con_wait;
#endif
		/* its pins, out of the commands' reach */
#if UX_ESP8266
		ux_pin_reserve(1ULL << 1 | 1ULL << 3);
#elif UX_ESP_IDF
		ux_pin_reserve(1ULL << U0TXD_GPIO_NUM | 1ULL << U0RXD_GPIO_NUM);
#endif
	} else if (kind == ESH_CONSOLE_USB) {
		if (ux_console_open(UX_CON_USB, 0, 1024) != UX_OK)
			return -1;
	} else
		return -1;
	cfg.console = kind;
#if ESH_DISP
	/* "ctty" moves this console */
	esh_register(&esh_ctty_cmds);
#endif
	return 0;
}

int esh_console_shell(void)
{
	if (cfg.console == ESH_CONSOLE_NONE)
		return -1;
	return xTaskCreate(console_task, "esh", UX_STACK(cfg.stack), NULL, 1, NULL) == pdPASS ? 0 : -1;
}

int esh_telnet_start(int port, int nsessions)
{
#if UX_HAVE_NET
	if (cfg.telnet_port || port <= 0 || nsessions <= 0)
		return -1;
	cfg.telnet_port = port;
	/* the sockets need the IP stack, started once whoever asks */
	ux_net_init();
	sessions = xSemaphoreCreateCounting(nsessions, nsessions);
#if CONFIG_ESH_TELNET_PASSWORD
	{
		char buf[64];

		pw_init();
		esh_snprintf(buf, sizeof(buf), "esh: telnet password: %s%s\n", password,
		            pw_saved ? "" : " (not saved)");
		msg(buf);
	}
#endif
	if (!sessions || xTaskCreate(telnet_task, "esh-telnetd", UX_STACK(3072), NULL, 1, NULL) != pdPASS) {
		msg("esh: no telnet server\n");
		return -1;
	}
	return 0;
#else
	(void)port, (void)nsessions;
	return -1;
#endif
}

int esh_start(const struct esh_config *conf)
{
	static const struct esh_config def = ESH_CONFIG_DEFAULT();
	const struct esh_config *c = conf ? conf : &def;

	if (esh_init(c))
		return -1;
	esh_register_board_cmds();
	if (c->console != ESH_CONSOLE_NONE && esh_console_open(c->console, c->uart_baud))
		return -1;
	if (c->telnet_port)
		esh_telnet_start(c->telnet_port, c->sessions);
	if (c->bt_keyboard)
		esh_bt_start();
	esh_buttons_follow(c->buttons);
	if (c->console != ESH_CONSOLE_NONE)
		return esh_console_shell();
	return 0;
}
