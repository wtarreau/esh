/*
 * esh firmware - the "lcd" command for an ILI9341 320x240 display on the
 * SPI bus shared with the SD card (the ODROID-GO's):
 *
 *   lcd                          prints the width and the height
 *   lcd clear [color]            the whole screen (black by default)
 *   lcd fill x y w h [color]     a rectangle (in the text color)
 *   lcd text x y text...         at x,y, in the text colors and size
 *   lcd color fg [bg]            text and fill colors
 *   lcd size n                   text size: 8x16 pixels times n (1-8)
 *   lcd on | off                 the backlight
 *
 * There is no framebuffer: the commands draw on the display directly.
 * Colors are names or 0xRRGGBB. The text is UTF-8 or Latin-1, shown
 * with the CP437 glyphs of ebasic's font (accents, degrees, boxes...).
 */
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#include "esh.h"
#include "board.h"

#if CONFIG_ESH_LCD_ILI9341

#define LCD_W    320
#define LCD_H    240
#define BUF_PX   2048                   /* pixels per transfer */

extern const uint8_t lcd_font8x16[256 * 16];

static spi_device_handle_t lcd;
static SemaphoreHandle_t lcd_lock;
static uint16_t *buf;                   /* BUF_PX pixels, DMA capable */
static uint16_t fg = 0xffff, bg;        /* RGB565, as sent */
static int scale = 1;
static int light = -1;                  /* backlight: -1 until first use */

/* sends a command byte (DC low) then its parameters (DC high) */
static void lcd_cmd(int cmd, const void *data, int len)
{
	spi_transaction_t t = { .length = 8, .flags = SPI_TRANS_USE_TXDATA };

	t.tx_data[0] = cmd;
	gpio_set_level(CONFIG_ESH_LCD_DC, 0);
	spi_device_polling_transmit(lcd, &t);
	if (len) {
		memset(&t, 0, sizeof(t));
		t.length = len * 8;
		t.tx_buffer = data;
		gpio_set_level(CONFIG_ESH_LCD_DC, 1);
		spi_device_polling_transmit(lcd, &t);
	}
}

/* initialization: power, gamma and timing values of most ILI9341 panels;
 * a length of 0x80 waits 120 ms after the command (from ebasic)
 */
static const uint8_t init_seq[] = {
	0x01, 0x80,                                  /* software reset */
	0xef, 3, 0x03, 0x80, 0x02,
	0xcf, 3, 0x00, 0xc1, 0x30,                   /* power control B */
	0xed, 4, 0x64, 0x03, 0x12, 0x81,             /* power on sequence */
	0xe8, 3, 0x85, 0x00, 0x78,                   /* driver timing A */
	0xcb, 5, 0x39, 0x2c, 0x00, 0x34, 0x02,       /* power control A */
	0xf7, 1, 0x20,                               /* pump ratio */
	0xea, 2, 0x00, 0x00,                         /* driver timing B */
	0xc0, 1, 0x23,                               /* power control 1 */
	0xc1, 1, 0x10,                               /* power control 2 */
	0xc5, 2, 0x3e, 0x28,                         /* VCOM control 1 */
	0xc7, 1, 0x86,                               /* VCOM control 2 */
	0x36, 1, CONFIG_ESH_LCD_MADCTL,              /* orientation */
	0x3a, 1, 0x55,                               /* 16 bits per pixel */
	0xb1, 2, 0x00, 0x18,                         /* frame rate */
	0xb6, 3, 0x08, 0x82, 0x27,                   /* display function */
	0xf2, 1, 0x00,                               /* 3 gamma off */
	0x26, 1, 0x01,                               /* gamma curve */
	0xe0, 15, 0x0f, 0x31, 0x2b, 0x0c, 0x0e, 0x08, 0x4e, 0xf1,
	          0x37, 0x07, 0x10, 0x03, 0x0e, 0x09, 0x00,
	0xe1, 15, 0x00, 0x0e, 0x14, 0x03, 0x11, 0x07, 0x31, 0xc1,
	          0x48, 0x08, 0x0f, 0x0c, 0x31, 0x36, 0x0f,
	0x11, 0x80,                                  /* sleep out */
	0x29, 0,                                     /* display on */
};

static void backlight(int on)
{
#if CONFIG_ESH_LCD_BL >= 0
	/* "pwm" may have taken the pin to dim it */
	gpio_reset_pin(CONFIG_ESH_LCD_BL);
	gpio_set_direction(CONFIG_ESH_LCD_BL, GPIO_MODE_OUTPUT);
	gpio_set_level(CONFIG_ESH_LCD_BL, on);
#endif
	light = on;
}

/* the rectangle where the next pixels go */
static void window(int x, int y, int w, int h)
{
	uint8_t a[4];

	a[0] = x >> 8, a[1] = x, a[2] = (x + w - 1) >> 8, a[3] = x + w - 1;
	lcd_cmd(0x2a, a, 4);                         /* columns */
	a[0] = y >> 8, a[1] = y, a[2] = (y + h - 1) >> 8, a[3] = y + h - 1;
	lcd_cmd(0x2b, a, 4);                         /* rows */
	lcd_cmd(0x2c, NULL, 0);                      /* memory write */
	gpio_set_level(CONFIG_ESH_LCD_DC, 1);
}

static void send(int px)
{
	spi_transaction_t t = { .length = px * 16, .tx_buffer = buf };

	spi_device_polling_transmit(lcd, &t);
}

/* a rectangle of one color, clipped to the screen */
static void fill(int x, int y, int w, int h, uint16_t color)
{
	int n, i;

	if (x < 0)
		w += x, x = 0;
	if (y < 0)
		h += y, y = 0;
	if (x + w > LCD_W)
		w = LCD_W - x;
	if (y + h > LCD_H)
		h = LCD_H - y;
	if (w <= 0 || h <= 0)
		return;
	window(x, y, w, h);
	for (i = 0; i < BUF_PX; i++)
		buf[i] = color;
	for (n = w * h; n > 0; n -= BUF_PX)
		send(n < BUF_PX ? n : BUF_PX);
}

/* glyph c at x,y, scaled; only if it fits entirely */
static void glyph(int x, int y, int c)
{
	const uint8_t *g = lcd_font8x16 + c * 16;
	int w = 8 * scale, rows = BUF_PX / w, r, n, i, row;

	if (x < 0 || y < 0 || x + w > LCD_W || y + 16 * scale > LCD_H)
		return;
	window(x, y, w, 16 * scale);
	/* as many pixel rows per transfer as the buffer holds */
	for (r = 0; r < 16 * scale; r += n) {
		n = 16 * scale - r < rows ? 16 * scale - r : rows;
		for (row = 0; row < n; row++)
			for (i = 0; i < w; i++)
				buf[row * w + i] = g[(r + row) / scale] & 0x80 >> (i / scale) ? fg : bg;
		send(n * w);
	}
}

/* Unicode of CP437 0x80-0xff, as ebasic's charset.c */
static const uint16_t cp_hi[128] = {
	0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7,
	0x00ea, 0x00eb, 0x00e8, 0x00ef, 0x00ee, 0x00ec, 0x00c4, 0x00c5,
	0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9,
	0x00ff, 0x00d6, 0x00dc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192,
	0x00e1, 0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa, 0x00ba,
	0x00bf, 0x2310, 0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb,
	0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
	0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510,
	0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f,
	0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567,
	0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b,
	0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580,
	0x03b1, 0x00df, 0x0393, 0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4,
	0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6, 0x03b5, 0x2229,
	0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248,
	0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0,
};

/* the CP437 code of the character at *p, which moves past it: UTF-8, or
 * else one byte of ISO-8859-1 (Latin-1 terminals); a blank when the font
 * has none
 */
static int next_char(const unsigned char **p)
{
	const unsigned char *s = *p;
	unsigned u = *s++;
	int n = 0, i, c;

	if (u >= 0xf0 && u < 0xf5)
		u &= 0x07, n = 3;
	else if (u >= 0xe0 && u < 0xf0)
		u &= 0x0f, n = 2;
	else if (u >= 0xc2 && u < 0xe0)
		u &= 0x1f, n = 1;
	for (i = 0; i < n && (s[i] & 0xc0) == 0x80; i++)
		u = u << 6 | (s[i] & 0x3f);
	if (i < n)
		u = **p;                        /* not UTF-8: Latin-1 */
	else
		s += n;
	*p = s;
	if (u >= 0x20 && u < 0x7f)
		return u;
	for (c = 0; c < 128; c++)
		if (cp_hi[c] == u)
			return 0x80 + c;
	return 0xff;                            /* the blank of CP437 */
}

/* a color name or 0xRRGGBB, as RGB565 ready to send */
static int color(struct sh_ctx *c, const char *s, uint16_t *out)
{
	static const struct { const char *name; unsigned rgb; } names[] = {
		{ "black", 0x000000 }, { "white", 0xffffff }, { "red", 0xff0000 },
		{ "green", 0x00ff00 }, { "blue", 0x0000ff }, { "yellow", 0xffff00 },
		{ "cyan", 0x00ffff }, { "magenta", 0xff00ff }, { "gray", 0x808080 },
		{ "grey", 0x808080 }, { "orange", 0xffa500 }, { "darkgray", 0x404040 },
	};
	unsigned i, rgb;
	sh_int v;
	uint16_t px;

	for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(s, names[i].name); i++)
		;
	if (i < sizeof(names) / sizeof(names[0]))
		rgb = names[i].rgb;
	else if (!sh_parse_int(s, &v) && v >= 0 && v <= 0xffffff)
		rgb = v;
	else {
		sh_eprintf(c, "lcd: color: a name (red...) or 0xRRGGBB: %s\n", s);
		return -1;
	}
	px = (rgb >> 8 & 0xf800) | (rgb >> 5 & 0x07e0) | (rgb >> 3 & 0x001f);
	*out = px >> 8 | px << 8;               /* most significant byte first */
	return 0;
}

static int ints(struct sh_ctx *c, char **argv, int n, int *v)
{
	sh_int x;
	int i;

	for (i = 0; i < n; i++) {
		if (sh_arg_int(c, argv[i], &x))
			return -1;
		v[i] = x;
	}
	return 0;
}

static int c_lcd(struct sh_ctx *c, int argc, char **argv)
{
	const char *sub = argc > 1 ? argv[1] : "";
	uint16_t col;
	int v[4], r = 0, i;

	if (argc == 1) {
		sh_printf(c, "%d %d\n", LCD_W, LCD_H);
		return 0;
	}
	xSemaphoreTake(lcd_lock, portMAX_DELAY);
	if (!strcmp(sub, "on") || !strcmp(sub, "off")) {
		backlight(sub[1] == 'n');
		goto out;
	}
	if (!strcmp(sub, "color") && (argc == 3 || argc == 4)) {
		uint16_t f, b = bg;

		if (color(c, argv[2], &f) || (argc == 4 && color(c, argv[3], &b)))
			r = 1;
		else
			fg = f, bg = b;
		goto out;
	}
	if (!strcmp(sub, "size") && argc == 3) {
		if (ints(c, argv + 2, 1, v) || v[0] < 1 || v[0] > 8) {
			sh_eprintf(c, "lcd: size 1 to 8\n");
			r = 1;
		} else
			scale = v[0];
		goto out;
	}
	/* drawing: the backlight comes on at the first time */
	if (!strcmp(sub, "clear") && argc <= 3) {
		col = 0;
		if (argc == 3 && color(c, argv[2], &col)) {
			r = 1;
			goto out;
		}
		fill(0, 0, LCD_W, LCD_H, col);
	} else if (!strcmp(sub, "fill") && (argc == 6 || argc == 7)) {
		col = fg;
		if (ints(c, argv + 2, 4, v) || (argc == 7 && color(c, argv[6], &col))) {
			r = 1;
			goto out;
		}
		fill(v[0], v[1], v[2], v[3], col);
	} else if (!strcmp(sub, "text") && argc >= 5) {
		if (ints(c, argv + 2, 2, v)) {
			r = 1;
			goto out;
		}
		/* the words joined by spaces */
		for (i = 4; i < argc; i++) {
			const unsigned char *p = (const unsigned char *)argv[i];

			if (i > 4) {
				glyph(v[0], v[1], ' ');
				v[0] += 8 * scale;
			}
			while (*p) {
				glyph(v[0], v[1], next_char(&p));
				v[0] += 8 * scale;
			}
		}
	} else {
		r = sh_usage(c, argv[0]);
		goto out;
	}
	if (light < 0)
		backlight(1);
out:
	xSemaphoreGive(lcd_lock);
	return r;
}

SH_CMD_TABLE(lcd_cmds,
	{ "lcd", c_lcd, "lcd [clear [color] | fill x y w h [color] | text x y text... | "
	                "color fg [bg] | size n | on | off] - the display" },
);

/* sets the display up and clears it, the backlight off until the first
 * drawing; before the SD card, so that the display does not answer it
 */
int lcd_init(void)
{
	spi_device_interface_config_t dev = {
		.clock_speed_hz = CONFIG_ESH_LCD_MHZ * 1000000,
		.mode = 0,
		.spics_io_num = CONFIG_ESH_LCD_CS,
		.queue_size = 1,
		/* only written: no full duplex limits on the clock */
		.flags = SPI_DEVICE_HALFDUPLEX,
	};
	const uint8_t *p = init_seq;
	int host = spi_bus();

	lcd_lock = xSemaphoreCreateMutex();
	buf = heap_caps_malloc(BUF_PX * 2, MALLOC_CAP_DMA);
	if (host < 0 || !lcd_lock || !buf || spi_bus_add_device(host, &dev, &lcd) != ESP_OK) {
		lcd = NULL;
		return -1;
	}
	/* the pins may start in another function (GPIO14 is JTAG's MTMS) */
	gpio_reset_pin(CONFIG_ESH_LCD_DC);
	gpio_set_direction(CONFIG_ESH_LCD_DC, GPIO_MODE_OUTPUT);
#if CONFIG_ESH_LCD_BL >= 0
	gpio_reset_pin(CONFIG_ESH_LCD_BL);
	gpio_set_direction(CONFIG_ESH_LCD_BL, GPIO_MODE_OUTPUT);
	gpio_set_level(CONFIG_ESH_LCD_BL, 0);
#endif
	while (p < init_seq + sizeof(init_seq)) {
		int n = p[1] & 0x7f;

		lcd_cmd(p[0], p + 2, n);
		if (p[1] & 0x80)
			vTaskDelay(pdMS_TO_TICKS(120));
		p += 2 + n;
	}
	fill(0, 0, LCD_W, LCD_H, 0);
	sh_register(&lcd_cmds);
	return 0;
}

#endif
