/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK component: a shell on the console
 * (UART0 or the USB Serial/JTAG port) and one per telnet client. A script
 * named "autorun" runs on the console first.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "esp_system.h"
#if CONFIG_IDF_TARGET_ESP8266
#include "tcpip_adapter.h"
#else
#include "esp_netif.h"
#endif
#include "esh.h"
#include "esh_priv.h"

static struct esh_config cfg;

/* stack left to libc, lwIP and the file system below the deepest nesting
 * accepted by the shell
 */
#define STACK_RESERVE 4096

/* ---- console ---- */

#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include "driver/usb_serial_jtag.h"

static int usb_getch(struct sh_stream *s, int to)
{
	uint8_t ch;

	return usb_serial_jtag_read_bytes(&ch, 1, to < 0 ? portMAX_DELAY : pdMS_TO_TICKS(to)) == 1 ? ch : SH_TIMEOUT;
}

/* without a host reading, the output is dropped after a short wait */
static int usb_write(struct sh_stream *s, const void *buf, int len)
{
	return usb_serial_jtag_write_bytes(buf, len, pdMS_TO_TICKS(100));
}

static void usb_init(void)
{
	usb_serial_jtag_driver_config_t uc = {
		.rx_buffer_size = 1024,
		.tx_buffer_size = 1024,
	};

	if (!usb_serial_jtag_is_driver_installed())
		usb_serial_jtag_driver_install(&uc);
}
#endif

#include "driver/uart.h"

#define CON_UART UART_NUM_0

static int con_getch(struct sh_stream *s, int to)
{
	uint8_t ch;

	return uart_read_bytes(CON_UART, &ch, 1, to < 0 ? portMAX_DELAY : pdMS_TO_TICKS(to)) == 1 ? ch : SH_TIMEOUT;
}

static int con_write(struct sh_stream *s, const void *buf, int len)
{
	return uart_write_bytes(CON_UART, buf, len);
}

/* stty speed */
static int con_ctl(struct sh_stream *s, int op, long *val)
{
	uint32_t baud;

	if (op == SH_CTL_GET_SPEED) {
		if (uart_get_baudrate(CON_UART, &baud) != ESP_OK)
			return -1;
		/* the driver reports the speed it obtained, e.g. 115201 */
		*val = (baud + 5) / 10 * 10;
		return 0;
	}
	if (op != SH_CTL_SET_SPEED || *val < 300 || *val > 5000000)
		return -1;
	uart_wait_tx_done(CON_UART, portMAX_DELAY);
	return uart_set_baudrate(CON_UART, *val) == ESP_OK ? 0 : -1;
}

static void uart_init(void)
{
	uart_config_t uc = {
		.baud_rate = cfg.uart_baud,
		.data_bits = UART_DATA_8_BITS,
		.parity = UART_PARITY_DISABLE,
		.stop_bits = UART_STOP_BITS_1,
		.flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
#if !CONFIG_IDF_TARGET_ESP8266
		.source_clk = UART_SCLK_DEFAULT,
#endif
	};

	/* the application's settings stay if it installed the driver; a large
	 * input buffer for pasted scripts otherwise
	 */
	if (uart_is_driver_installed(CON_UART))
		return;
	uart_driver_install(CON_UART, 2048, 1024, 0, NULL, 0);
	uart_param_config(CON_UART, &uc);
}

static struct sh_stream con = {
	con_getch, con_write, NULL, SH_STREAM_TTY | SH_STREAM_CRLF, NULL, con_ctl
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

static void console_task(void *arg)
{
	struct sh_ctx *c = sh_new(&con);
	void *f;

	if (!c) {
		msg("esh: out of memory\n");
		vTaskDelete(NULL);
	}
	sh_set_stack(c, cfg.stack - STACK_RESERVE);
	if (cfg.autorun && (f = port_fs_open(cfg.autorun, "r"))) {
		port_fs_close(f);
		sh_source(c, cfg.autorun, 0, NULL);
	}
	sh_puts(c, "esh ready. Type 'help' for commands.\n");
	for (;;)
		sh_repl(c);	/* "exit" starts a new prompt */
}

/* ---- telnet sessions ---- */

struct tsession {
	struct sh_stream s;
	int sock, tstate, len, pos;
	unsigned char buf[128];
};

static SemaphoreHandle_t sessions;	/* free session slots */

/* bytes from the client, without the telnet commands */
static int tel_getch(struct sh_stream *s, int timeout_ms)
{
	struct tsession *t = s->priv;
	unsigned char ch;
	int n;

	for (;;) {
		while (t->pos < t->len) {
			ch = t->buf[t->pos++];
			switch (t->tstate) {
			case 0:
				if (ch != 255)
					return ch;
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
		n = port_sock_recv(t->sock, t->buf, sizeof(t->buf), timeout_ms);
		if (n == SH_TIMEOUT)
			return SH_TIMEOUT;
		if (n <= 0)
			return SH_EOF;
		t->len = n;
		t->pos = 0;
	}
}

static int tel_write(struct sh_stream *s, const void *buf, int len)
{
	struct tsession *t = s->priv;

	return port_sock_send(t->sock, buf, len);
}

static void session_task(void *arg)
{
	/* IAC WILL ECHO, IAC WILL SUPPRESS-GO-AHEAD: character mode */
	static const unsigned char nego[] = { 255, 251, 1, 255, 251, 3 };
	struct tsession *t = arg;
	struct sh_ctx *c;

	port_sock_send(t->sock, nego, sizeof(nego));
	c = sh_new(&t->s);
	if (c) {
		sh_set_stack(c, cfg.stack - STACK_RESERVE);
		sh_puts(c, "esh ready. Type 'help' for commands.\n");
		sh_repl(c);
		sh_destroy(c);
	}
	port_sock_close(t->sock);
	free(t);
	xSemaphoreGive(sessions);
	vTaskDelete(NULL);
}

static void telnet_task(void *arg)
{
	struct tsession *t;
	char peer[24];
	int l, sock;

	while ((l = port_tcp_listen(cfg.telnet_port)) < 0)
		vTaskDelay(pdMS_TO_TICKS(1000));
	for (;;) {
		sock = port_tcp_accept(l, -1, peer, sizeof(peer));
		if (sock < 0)
			continue;
		t = NULL;
		if (xSemaphoreTake(sessions, 0) == pdTRUE) {
			t = calloc(1, sizeof(*t));
			if (!t)
				xSemaphoreGive(sessions);
		}
		if (!t) {
			port_sock_send(sock, "esh: too many sessions\r\n", 24);
			port_sock_close(sock);
			continue;
		}
		t->sock = sock;
		t->s.getch = tel_getch;
		t->s.write = tel_write;
		t->s.flags = SH_STREAM_TTY | SH_STREAM_CRLF;
		t->s.priv = t;
		if (xTaskCreate(session_task, "esh-telnet", cfg.stack, t, 1, NULL) != pdPASS) {
			xSemaphoreGive(sessions);
			port_sock_close(sock);
			free(t);
		}
	}
}

/* ---- start ---- */

int esh_start(const struct esh_config *conf)
{
	static const struct esh_config def = ESH_CONFIG_DEFAULT();
	static int started;

	if (started)
		return -1;
	started = 1;
	cfg = conf ? *conf : def;
	esh_fs_init();
	esp_cmds_register();
	if (cfg.console == ESH_CONSOLE_UART)
		uart_init();
#if SOC_USB_SERIAL_JTAG_SUPPORTED
	else if (cfg.console == ESH_CONSOLE_USB) {
		usb_init();
		con.getch = usb_getch;
		con.write = usb_write;
		con.ctl = NULL;
	}
#endif
	else if (cfg.console != ESH_CONSOLE_NONE)
		return -1;
	if (cfg.telnet_port) {
		/* the sockets need the IP stack, started once whoever asks */
#if CONFIG_IDF_TARGET_ESP8266
		tcpip_adapter_init();
#else
		esp_netif_init();
#endif
		sessions = xSemaphoreCreateCounting(cfg.sessions, cfg.sessions);
		if (!sessions || xTaskCreate(telnet_task, "esh-telnetd", 3072, NULL, 1, NULL) != pdPASS)
			msg("esh: no telnet server\n");
	}
	if (cfg.console != ESH_CONSOLE_NONE &&
	    xTaskCreate(console_task, "esh", cfg.stack, NULL, 1, NULL) != pdPASS)
		return -1;
	return 0;
}
