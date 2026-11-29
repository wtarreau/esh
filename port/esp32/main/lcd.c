/*
 * esh firmware - the "lcd" command, on espux's ILI9341 320x240 display
 * driver (espux_lcd.h, the ODROID-GO's):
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
 * with the CP437 glyphs of espux's font (accents, degrees, boxes...).
 */
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "espux_lcd.h"
#include "esh.h"
#include "board.h"

#if CONFIG_UX_LCD_ILI9341

static SemaphoreHandle_t lcd_lock;      /* the settings below */
static uint16_t fg = 0xffff, bg;        /* RGB565, as sent */
static int scale = 1;
static int light = -1;                  /* backlight: -1 until first use */

static void backlight(int on)
{
	ux_lcd_backlight(on ? 100 : 0);
	light = on;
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
	*out = ux_lcd_rgb(rgb);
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
		sh_printf(c, "%d %d\n", UX_LCD_W, UX_LCD_H);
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
		ux_lcd_fill(0, 0, UX_LCD_W, UX_LCD_H, col);
	} else if (!strcmp(sub, "fill") && (argc == 6 || argc == 7)) {
		col = fg;
		if (ints(c, argv + 2, 4, v) || (argc == 7 && color(c, argv[6], &col))) {
			r = 1;
			goto out;
		}
		ux_lcd_fill(v[0], v[1], v[2], v[3], col);
	} else if (!strcmp(sub, "text") && argc >= 5) {
		if (ints(c, argv + 2, 2, v)) {
			r = 1;
			goto out;
		}
		/* the words joined by spaces */
		for (i = 4; i < argc; i++) {
			if (i > 4)
				v[0] = ux_lcd_text(v[0], v[1], " ", 16, scale, fg, bg);
			v[0] = ux_lcd_text(v[0], v[1], argv[i], 16, scale, fg, bg);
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
	lcd_lock = xSemaphoreCreateMutex();
	if (!lcd_lock || ux_lcd_open(NULL) != UX_OK)
		return -1;
	sh_register(&lcd_cmds);
	return 0;
}

#endif
