/* SPDX-License-Identifier: MIT */
/*
 * esh firmware - an SSD1306 OLED (the board's, set in "espux board"),
 * black and white, given to the shell's "disp" (src/cmd_disp.c), which
 * draws in a framebuffer of 1 bit per pixel and sends the changed
 * rectangles to espux's driver here. The "oled" command only drives the
 * device:
 *
 *   oled                     size, state, contrast
 *   oled on | off            the panel (off: asleep, the picture kept)
 *   oled contrast pct        its brightness, 0-100
 *   oled invert on | off     white on black, or black on white
 *
 * The panel shares the I2C bus of the "i2c" command, opened here on the
 * board's pins at 400 kHz.
 */
#include <string.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#include "espux_hw.h"
#include "espux_oled.h"
#include "esh.h"
#include "board.h"

#if CONFIG_UX_OLED_SSD1306 && SH_DISP

static struct ux_oled oled;
static int on, contrast = 50, inverted;

/* the driver reads the pixels of disp's framebuffer */
static void draw(int x, int y, int w, int h, const uint8_t *fb, int fb_w, int bpp,
                 const uint32_t *pal)
{
	(void)pal;
	if (bpp == 1 && fb_w == oled.cfg.w)
		ux_oled_draw(&oled, fb, x, y, w, h);
}

/* at the first drawing: on */
static void light(int pct)
{
	if (pct && !on && ux_oled_power(&oled, 1) == UX_OK)
		on = 1;
}

static const struct sh_display disp = {
	CONFIG_UX_OLED_W, CONFIG_UX_OLED_H, draw, light, NULL, 1
};

static int onoff(struct sh_ctx *c, const char *s)
{
	if (!strcmp(s, "on"))
		return 1;
	if (!strcmp(s, "off"))
		return 0;
	sh_eprintf(c, "oled: on or off: %s\n", s);
	return -1;
}

static int c_oled(struct sh_ctx *c, int argc, char **argv)
{
	ux_err_t e;
	sh_int v;
	int b;

	if (argc == 1) {
		sh_printf(c, "%dx%d at 0x%02x, %s, contrast %d%%%s\n", oled.cfg.w, oled.cfg.h,
			  oled.cfg.addr, on ? "on" : "off", contrast, inverted ? ", inverted" : "");
		return 0;
	}
	if (argc == 2) {
		if ((b = onoff(c, argv[1])) < 0)
			return sh_usage(c, argv[0]);
		e = ux_oled_power(&oled, b);
		if (e == UX_OK)
			on = b;
	} else if (argc == 3 && !strcmp(argv[1], "contrast")) {
		if (sh_arg_int(c, argv[2], &v))
			return 1;
		if (v < 0 || v > 100) {
			sh_eprintf(c, "oled: contrast 0 to 100\n");
			return 1;
		}
		e = ux_oled_contrast(&oled, v);
		if (e == UX_OK)
			contrast = v;
	} else if (argc == 3 && !strcmp(argv[1], "invert")) {
		if ((b = onoff(c, argv[2])) < 0)
			return 1;
		e = ux_oled_invert(&oled, b);
		if (e == UX_OK)
			inverted = b;
	} else
		return sh_usage(c, argv[0]);
	if (e != UX_OK) {
		sh_eprintf(c, "oled: no answer on the I2C bus\n");
		return 1;
	}
	return 0;
}

SH_CMD_TABLE(oled_cmds,
	{ "oled", c_oled, "oled [on|off|contrast pct|invert on|off] - the OLED panel "
	                  "(\"disp\" draws)" },
);

int oled_init(void)
{
	struct ux_oled_cfg cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.addr = CONFIG_UX_OLED_ADDR;
	cfg.w = CONFIG_UX_OLED_W;
	cfg.h = CONFIG_UX_OLED_H;
	/* narrow panels are centred on the controller's 128 columns */
	cfg.col_ofs = (128 - CONFIG_UX_OLED_W) / 2;
#if CONFIG_UX_OLED_FLIP
	cfg.flip = 1;
#endif
#if CONFIG_UX_OLED_IREF
	cfg.iref = 1;
#endif
	if (ux_i2c_open(CONFIG_UX_OLED_SDA, CONFIG_UX_OLED_SCL, 400000) != UX_OK)
		return -1;
	if (ux_oled_open(&oled, &cfg) != UX_OK) {
		/* no panel there: its pins are free for other uses */
		ux_i2c_close();
		return -1;
	}
	ux_oled_contrast(&oled, contrast);
	/* dark until the first drawing */
	ux_oled_power(&oled, 0);
	sh_disp_device(&disp);
	sh_register(&oled_cmds);
	return 0;
}

#endif
