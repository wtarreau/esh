/*
 * esh - ESP-IDF and ESP8266_RTOS_SDK entry point: a shell on the console
 * (UART0 or the USB Serial/JTAG port) and one per telnet client. A
 * script named "autorun" in the flash runs on the console at startup.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "sh.h"
#include "port_esp.h"

/* stack left to libc, lwIP and the file system below the deepest nesting
 * accepted by the shell
 */
#define STACK_RESERVE 4096

/* ---- console ---- */

#if CONFIG_ESH_CONSOLE_USB
#include "driver/usb_serial_jtag.h"

static int con_getch(struct sh_stream *s, int to)
{
	uint8_t ch;

	return usb_serial_jtag_read_bytes(&ch, 1, to < 0 ? portMAX_DELAY : pdMS_TO_TICKS(to)) == 1 ? ch : SH_TIMEOUT;
}

/* without a host reading, the output is dropped after a short wait */
static int con_write(struct sh_stream *s, const void *buf, int len)
{
	return usb_serial_jtag_write_bytes(buf, len, pdMS_TO_TICKS(100));
}

static void con_init(void)
{
	usb_serial_jtag_driver_config_t cfg = {
		.rx_buffer_size = 1024,
		.tx_buffer_size = 1024,
	};

	usb_serial_jtag_driver_install(&cfg);
}

#define con_ctl NULL

#else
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

static void con_init(void)
{
	uart_config_t cfg = {
		.baud_rate = CONFIG_ESH_UART_BAUD,
		.data_bits = UART_DATA_8_BITS,
		.parity = UART_PARITY_DISABLE,
		.stop_bits = UART_STOP_BITS_1,
		.flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
#if !CONFIG_IDF_TARGET_ESP8266
		.source_clk = UART_SCLK_DEFAULT,
#endif
	};

	/* a large input buffer for pasted scripts */
	uart_driver_install(CON_UART, 2048, 1024, 0, NULL, 0);
	uart_param_config(CON_UART, &cfg);
}
#endif

static struct sh_stream con = {
	con_getch, con_write, NULL, SH_STREAM_TTY | SH_STREAM_CRLF, NULL, con_ctl
};

/* messages at startup, before the shell */
static void msg(const char *s)
{
	con_write(&con, s, strlen(s));
}

static void console_task(void *arg)
{
	struct sh_ctx *c = sh_new(&con);
	void *f;

	if (!c) {
		msg("esh: out of memory\r\n");
		vTaskDelete(NULL);
	}
	sh_set_stack(c, CONFIG_ESH_STACK - STACK_RESERVE);
	f = port_fs_open("autorun", "r");
	if (f) {
		port_fs_close(f);
		sh_source(c, "autorun", 0, NULL);
	}
	sh_puts(c, "esh ready. Type 'help' for commands.\n");
	for (;;)
		sh_repl(c);	/* "exit" starts a new prompt */
}

/* ---- telnet sessions ---- */

#if CONFIG_ESH_TELNET_PORT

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
		sh_set_stack(c, CONFIG_ESH_STACK - STACK_RESERVE);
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

	sessions = xSemaphoreCreateCounting(CONFIG_ESH_SESSIONS, CONFIG_ESH_SESSIONS);
	while ((l = port_tcp_listen(CONFIG_ESH_TELNET_PORT)) < 0)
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
		if (xTaskCreate(session_task, "esh-telnet", CONFIG_ESH_STACK, t, 1, NULL) != pdPASS) {
			xSemaphoreGive(sessions);
			port_sock_close(sock);
			free(t);
		}
	}
}
#endif

void app_main(void)
{
	const char *err;

	con_init();
	switch (esp_fs_init()) {
	case -1:
		msg("esh: no \"storage\" partition, so no files: flash the whole firmware\r\n"
		    "     with \"idf.py flash\" (not \"app-flash\") to get the partition table\r\n");
		break;
	case -2:
		msg("esh: the file system cannot be mounted\r\n");
		break;
	}
#if CONFIG_ESH_SD_SDMMC || CONFIG_ESH_SD_SPI
	if (esp_sd_mount())
		msg("esh: no SD card (\"sd mount\" after inserting one)\r\n");
#endif
	esp_cmds_register();
	err = esp_net_init();
	if (err) {
		msg("esh: no network: ");
		msg(err);
		msg("\r\n");
	}
#if CONFIG_ESH_TELNET_PORT
	xTaskCreate(telnet_task, "esh-telnetd", 3072, NULL, 1, NULL);
#endif
	xTaskCreate(console_task, "esh", CONFIG_ESH_STACK, NULL, 1, NULL);
}
