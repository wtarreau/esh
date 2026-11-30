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
 *   oled addr a              looks for the panel at another address
 *
 * The panel shares the I2C bus of the "i2c" command, opened here on the
 * board's pins at 400 kHz. The command is there even without a panel:
 * each use looks for it again, since a module powered up with the board
 * may not answer yet at boot, or may be plugged later.
 */
#include <string.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#include "espux_hw.h"
#include "espux_sys.h"
#include "espux_oled.h"
#include "esh.h"
#include "board.h"

#if CONFIG_UX_OLED_SSD1306 && ESH_DISP

static struct ux_oled oled;
static int found, on, contrast = 50, inverted;
static int addr = CONFIG_UX_OLED_ADDR;

/* the driver reads the pixels of disp's framebuffer */
static void draw(int x, int y, int w, int h, const uint8_t *fb, int fb_w, int bpp,
                 const uint32_t *pal)
{
	(void)pal;
	if (found && bpp == 1 && fb_w == oled.cfg.w)
		ux_oled_draw(&oled, fb, x, y, w, h);
}

/* at the first drawing: on */
static void light(int pct)
{
	if (found && pct && !on && ux_oled_power(&oled, 1) == UX_OK)
		on = 1;
}

static const struct esh_display disp = {
	CONFIG_UX_OLED_W, CONFIG_UX_OLED_H, draw, light, NULL, 1
};

/* looks for the panel and sets it up, tries times 50 ms apart: 0 if
 * found. The bus is opened on the board's pins unless already there,
 * and closed again without a panel if it was opened here, so that the
 * pins stay free.
 */
static int probe(int tries)
{
	struct ux_oled_cfg cfg;
	int sda, scl, opened = 0;
	long hz;

	memset(&cfg, 0, sizeof(cfg));
	cfg.addr = addr;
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
	found = on = 0;
	if (!ux_i2c_info(&sda, &scl, &hz) || sda != CONFIG_UX_OLED_SDA ||
	    scl != CONFIG_UX_OLED_SCL) {
		if (ux_i2c_open(CONFIG_UX_OLED_SDA, CONFIG_UX_OLED_SCL, 400000) != UX_OK)
			return -1;
		opened = 1;
	}
	while (ux_oled_open(&oled, &cfg) != UX_OK) {
		if (--tries <= 0) {
			if (opened)
				ux_i2c_close();
			return -1;
		}
		ux_sleep_ms(50);
	}
	found = 1;
	ux_oled_contrast(&oled, contrast);
	if (inverted)
		ux_oled_invert(&oled, 1);
	/* dark until the next drawing */
	ux_oled_power(&oled, 0);
	return 0;
}

static int onoff(struct esh_ctx *c, const char *s)
{
	if (!strcmp(s, "on"))
		return 1;
	if (!strcmp(s, "off"))
		return 0;
	esh_eprintf(c, "oled: on or off: %s\n", s);
	return -1;
}

static int c_oled(struct esh_ctx *c, int argc, char **argv)
{
	ux_err_t e;
	esh_int v;
	int b;

	if (argc == 3 && !strcmp(argv[1], "addr")) {
		if (esh_arg_int(c, argv[2], &v))
			return 1;
		if (v < 0x08 || v > 0x77) {
			esh_eprintf(c, "oled: address 0x08 to 0x77\n");
			return 1;
		}
		addr = v;
		found = 0;
	}
	if (!found && probe(1)) {
		esh_eprintf(c, "oled: no panel at 0x%02x on I2C (SDA %d, SCL %d)\n", addr,
			   CONFIG_UX_OLED_SDA, CONFIG_UX_OLED_SCL);
		return 1;
	}
	if (argc == 1 || (argc == 3 && !strcmp(argv[1], "addr"))) {
		esh_printf(c, "%dx%d at 0x%02x, %s, contrast %d%%%s\n", oled.cfg.w, oled.cfg.h,
			  oled.cfg.addr, on ? "on" : "off", contrast, inverted ? ", inverted" : "");
		return 0;
	}
	if (argc == 2) {
		if ((b = onoff(c, argv[1])) < 0)
			return esh_usage(c, argv[0]);
		e = ux_oled_power(&oled, b);
		if (e == UX_OK)
			on = b;
	} else if (argc == 3 && !strcmp(argv[1], "contrast")) {
		if (esh_arg_int(c, argv[2], &v))
			return 1;
		if (v < 0 || v > 100) {
			esh_eprintf(c, "oled: contrast 0 to 100\n");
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
		return esh_usage(c, argv[0]);
	if (e != UX_OK) {
		/* gone: looked for again next time */
		found = 0;
		esh_eprintf(c, "oled: no answer on the I2C bus\n");
		return 1;
	}
	return 0;
}

ESH_CMD_TABLE(oled_cmds,
	{ "oled", c_oled, "oled [on|off|contrast pct|invert on|off|addr a] - the OLED "
	                  "panel (\"disp\" draws)" },
);

/* the command and disp's device in any case; <0 without a panel, after
 * half a second: modules powered with the board may start slower
 */
int oled_init(void)
{
	esh_disp_device(&disp);
	esh_register(&oled_cmds);
	return probe(10);
}

#endif
