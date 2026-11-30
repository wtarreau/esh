/*
 * esh firmware - the display: espux's ILI9341 320x240 driver (the
 * ODROID-GO's, the Wio Terminal's) given to the shell's "disp"
 * (src/cmd_disp.c), which draws in a framebuffer and sends the changed
 * rectangles here, and to the console of "ctty lcd". The "lcd" command only drives the device:
 *
 *   lcd                 size and backlight
 *   lcd on | off        the backlight
 *   lcd bright pct      its brightness, 0-100
 */
#include <string.h>
#include "espux_rtos.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#include "espux_lcd.h"
#include "esh.h"
#include "board.h"

#if CONFIG_UX_LCD_ILI9341

static SemaphoreHandle_t lcd_lock;      /* the shell's drawing state */
static int bright = -1;                 /* -1 until the first drawing or "lcd" */

static void draw(int x, int y, int w, int h, const uint8_t *fb, int fb_w, int bpp,
                 const uint32_t *pal)
{
	ux_lcd_draw_indexed(x, y, w, h, fb, fb_w, bpp, pal);
}

/* at the first drawing: on, unless "lcd" set it before */
static void light(int pct)
{
	if (bright < 0) {
		bright = pct;
		ux_lcd_backlight(pct);
	}
}

static void lock(int on)
{
	if (on)
		xSemaphoreTakeRecursive(lcd_lock, portMAX_DELAY);
	else
		xSemaphoreGiveRecursive(lcd_lock);
}

static const struct esh_display lcd = { UX_LCD_W, UX_LCD_H, draw, light, lock, 0 };

static int c_lcd(struct esh_ctx *c, int argc, char **argv)
{
	esh_int v;

	if (argc == 1) {
		esh_printf(c, "%dx%d, backlight %d%%\n", UX_LCD_W, UX_LCD_H, bright < 0 ? 0 : bright);
		return 0;
	}
	if (argc == 2 && (!strcmp(argv[1], "on") || !strcmp(argv[1], "off")))
		v = argv[1][1] == 'n' ? 100 : 0;
	else if (argc == 3 && !strcmp(argv[1], "bright")) {
		if (esh_arg_int(c, argv[2], &v))
			return 1;
		if (v < 0 || v > 100) {
			esh_eprintf(c, "lcd: bright 0 to 100\n");
			return 1;
		}
	} else
		return esh_usage(c, argv[0]);
	bright = v;
	return ux_lcd_backlight(v) == UX_OK ? 0 : 1;
}

ESH_CMD_TABLE(esh_lcd_cmds,
	{ "lcd", c_lcd, "lcd [on|off|bright pct] - the display's backlight (\"disp\" draws)" },
);

/* sets the display up and clears it, the backlight off until the first
 * drawing; before the SD card, so that the display does not answer it
 */
int esh_lcd_init(void)
{
	lcd_lock = xSemaphoreCreateRecursiveMutex();
	if (!lcd_lock || ux_lcd_open(NULL) != UX_OK)
		return -1;
	esh_disp_device(&lcd);
	esh_register(&esh_lcd_cmds);
	return 0;
}

#endif
