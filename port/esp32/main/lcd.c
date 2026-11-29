/*
 * esh firmware - the display of the "lcd" command (the shell's cmd_lcd.c,
 * drawing in a framebuffer with espux's graphics): espux's ILI9341
 * 320x240 driver (espux_lcd.h, the ODROID-GO's), which receives the
 * changed rectangles after each command.
 */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"
#include "espux_lcd.h"
#include "esh.h"
#include "board.h"

#if CONFIG_UX_LCD_ILI9341

static SemaphoreHandle_t lcd_lock;      /* the shell's drawing state */

static void draw(int x, int y, int w, int h, const uint8_t *fb, int fb_w, int bpp,
                 const uint32_t *pal)
{
	ux_lcd_draw_indexed(x, y, w, h, fb, fb_w, bpp, pal);
}

static void light(int pct)
{
	ux_lcd_backlight(pct);
}

static void lock(int on)
{
	if (on)
		xSemaphoreTake(lcd_lock, portMAX_DELAY);
	else
		xSemaphoreGive(lcd_lock);
}

static const struct sh_display lcd = { UX_LCD_W, UX_LCD_H, draw, light, lock };

/* sets the display up and clears it, the backlight off until the first
 * drawing; before the SD card, so that the display does not answer it
 */
int lcd_init(void)
{
	lcd_lock = xSemaphoreCreateMutex();
	if (!lcd_lock || ux_lcd_open(NULL) != UX_OK)
		return -1;
	sh_lcd_display(&lcd);
	return 0;
}

#endif
