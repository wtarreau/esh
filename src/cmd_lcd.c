/*
 * esh - the "lcd" command: drawing in a framebuffer with espux's graphics
 * (the same as ebasic's), shown on the display that the port registers
 * (sh_lcd_display()) after each command, or saved as a PNG file:
 *
 *   lcd                          width and height
 *   lcd clear [color]            all (the background color by default)
 *   lcd color fg [bg]            the drawing and text colors
 *   lcd size n | font 8|16       text: 8x16 (or 8x8) pixels times n (1-8)
 *   lcd pset x y [color]
 *   lcd line x1 y1 x2 y2 [color]
 *   lcd box x1 y1 x2 y2 [color]
 *   lcd boxf x1 y1 x2 y2 [color [border]]
 *   lcd circle x y r [color]
 *   lcd fill x y [color [border]]   paints up to the border color
 *   lcd text x y text...         in fg on bg (bg "none": transparent)
 *   lcd on | off                 the backlight
 *   lcd fill x y w h [color]     (older form: a filled rectangle)
 *   lcd output file.png [w [h]]  draws in a picture instead (320x240),
 *   lcd close                    written to the file then
 *   lcd save file.png            the current drawing as a picture
 *   lcd point x y                the color of a pixel, as 0xRRGGBB
 *
 * Colors are names or 0xRRGGBB; with 256 colors (8 bits per pixel, when
 * there is memory enough) they get exact entries of the palette, else
 * the nearest of 16. The text is UTF-8 or Latin-1, shown with the CP437
 * glyphs of espux's fonts (accents, degrees, boxes...).
 */
#include "sh_priv.h"

#if SH_LCD
#include "espux_gfx.h"
#include "espux_png.h"

#define PAINT_SEEDS 2048

struct pic {
	struct ux_fb fb;
	uint8_t *px;
	uint32_t pal[256];
	int npal;                       /* entries used (8 bpp) */
	int fg, bg;                     /* indexes; bg -1: none */
};

static const struct sh_display *disp;
static struct pic dpic, opic;           /* the display's, the output's */
static struct pic *cur;                 /* NULL until the first drawing */
static char oname[SH_PATH_MAX];
static int scale = 1, fh = 16, light = -1;

void sh_lcd_display(const struct sh_display *d)
{
	disp = d;
}

static void lock(int on)
{
	if (disp && disp->lock)
		disp->lock(on);
}

static void to_display(void *arg, int x, int y, int w, int h)
{
	struct pic *p = arg;

	disp->draw(x, y, w, h, p->px, p->fb.w, p->fb.bpp, p->pal);
}

/* a picture of w x h, of 256 colors if possible, cleared */
static int pic_new(struct pic *p, int w, int h, int show)
{
	int bpp;

	for (bpp = 8; bpp >= 4; bpp -= 4) {
		p->px = sh_malloc(ux_fb_size(w, h, bpp));
		if (p->px)
			break;
	}
	if (!p->px)
		return -1;
	ux_fb_init(&p->fb, p->px, w, h, bpp, p->pal, show ? to_display : NULL, p);
	ux_fb_palette_default(&p->fb);
	p->npal = 80;
	p->fg = 15;
	p->bg = 0;
	ux_gfx_boxf(&p->fb, 0, 0, w - 1, h - 1, 0);
	return 0;
}

static void pic_free(struct pic *p)
{
	sh_free(p->px);
	p->px = NULL;
}

/* the picture drawn in, made on first use for the display */
static struct pic *pic(struct sh_ctx *c)
{
	if (cur)
		return cur;
	if (!disp) {
		sh_eprintf(c, "lcd: no display: \"lcd output file.png\" first\n");
		return NULL;
	}
	if (pic_new(&dpic, disp->w, disp->h, 1)) {
		sh_eprintf(c, "lcd: out of memory\n");
		return NULL;
	}
	cur = &dpic;
	return cur;
}

/* a color name or 0xRRGGBB as an index; -2 if invalid (printed), -1 for
 * "none" when allowed
 */
static int color(struct sh_ctx *c, struct pic *p, const char *s, int none)
{
	static const struct { const char *name; uint32_t rgb; } names[] = {
		{ "black", 0x000000 }, { "white", 0xffffff }, { "red", 0xff0000 },
		{ "green", 0x00ff00 }, { "blue", 0x0000ff }, { "yellow", 0xffff00 },
		{ "cyan", 0x00ffff }, { "magenta", 0xff00ff }, { "gray", 0x808080 },
		{ "grey", 0x808080 }, { "orange", 0xffa500 }, { "darkgray", 0x404040 },
	};
	unsigned i;
	uint32_t rgb;
	sh_int v;
	int k;

	if (none && !strcmp(s, "none"))
		return -1;
	for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(s, names[i].name); i++)
		;
	if (i < sizeof(names) / sizeof(names[0]))
		rgb = names[i].rgb;
	else if (!sh_parse_int(s, &v) && v >= 0 && v <= 0xffffff)
		rgb = v;
	else {
		sh_eprintf(c, "lcd: color: a name (red...) or 0xRRGGBB: %s\n", s);
		return -2;
	}
	k = p->fb.bpp == 8 ? p->npal : 16;
	for (i = 0; i < (unsigned)k; i++)
		if (p->pal[i] == rgb)
			return i;
	if (p->fb.bpp == 8 && p->npal < 256) {
		p->pal[p->npal] = rgb;
		return p->npal++;
	}
	return ux_fb_rgb(&p->fb, rgb);
}

/* n integer arguments */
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

/* optional colors after the numbers: col[0] (default fg), col[1]
 * (default def1)
 */
static int colors(struct sh_ctx *c, struct pic *p, char **argv, int n, int *col, int def1)
{
	col[0] = p->fg;
	col[1] = def1;
	if (n > 0 && (col[0] = color(c, p, argv[0], 0)) < 0)
		return -1;
	if (n > 1 && (col[1] = color(c, p, argv[1], 0)) < 0)
		return -1;
	if (n <= 1 && def1 == -3)
		col[1] = col[0];
	return 0;
}

/* a plain decimal number (not a color: names, 0xRRGGBB) */
static int decimal(const char *s)
{
	if (!*s)
		return 0;
	for (; *s; s++)
		if (*s < '0' || *s > '9')
			return 0;
	return 1;
}

/* writes picture p to file name */
static int png_out(void *f, const void *buf, int n)
{
	return port_fs_write(f, buf, n) == n ? 0 : -1;
}

static int save(struct sh_ctx *c, struct pic *p, const char *name)
{
	char path[SH_PATH_MAX];
	void *f;
	ux_err_t e;

	if (!sh_path(c, name, path, sizeof(path)) || !(f = port_fs_open(path, "w"))) {
		sh_eprintf(c, "lcd: cannot write %s\n", name);
		return 1;
	}
	e = ux_png_write(png_out, f, p->px, p->fb.w, p->fb.h, p->fb.w, p->fb.bpp, p->pal);
	port_fs_close(f);
	if (e != UX_OK) {
		sh_eprintf(c, "lcd: cannot write %s\n", name);
		return 1;
	}
	return 0;
}

/* the commands which draw, on picture p */
static int draw(struct sh_ctx *c, struct pic *p, const char *sub, int argc, char **argv)
{
	int v[4], col[2], i, n = argc - 2;
	int16_t *seeds;
	struct ux_fb *f = &p->fb;

	if (!strcmp(sub, "clear") && n <= 1) {
		col[0] = p->bg < 0 ? 0 : p->bg;
		if (n && (col[0] = color(c, p, argv[2], 0)) < 0)
			return 1;
		ux_gfx_boxf(f, 0, 0, f->w - 1, f->h - 1, col[0]);
	} else if (!strcmp(sub, "pset") && (n == 2 || n == 3)) {
		if (ints(c, argv + 2, 2, v) || colors(c, p, argv + 4, n - 2, col, 0))
			return 1;
		ux_gfx_pset(f, v[0], v[1], col[0]);
	} else if ((!strcmp(sub, "line") || !strcmp(sub, "box")) && (n == 4 || n == 5)) {
		if (ints(c, argv + 2, 4, v) || colors(c, p, argv + 6, n - 4, col, 0))
			return 1;
		if (sub[0] == 'l')
			ux_gfx_line(f, v[0], v[1], v[2], v[3], col[0]);
		else
			ux_gfx_box(f, v[0], v[1], v[2], v[3], col[0]);
	} else if (!strcmp(sub, "boxf") && n >= 4 && n <= 6) {
		if (ints(c, argv + 2, 4, v) || colors(c, p, argv + 6, n - 4, col, -3))
			return 1;
		ux_gfx_boxf(f, v[0], v[1], v[2], v[3], col[0]);
		if (col[1] != col[0])
			ux_gfx_box(f, v[0], v[1], v[2], v[3], col[1]);
	} else if (!strcmp(sub, "circle") && (n == 3 || n == 4)) {
		if (ints(c, argv + 2, 3, v) || colors(c, p, argv + 5, n - 3, col, 0))
			return 1;
		ux_gfx_circle(f, v[0], v[1], v[2], col[0]);
	} else if (!strcmp(sub, "fill") && (n == 4 || n == 5) && decimal(argv[4]) && decimal(argv[5])) {
		/* the older "fill x y w h [color]": a filled rectangle */
		if (ints(c, argv + 2, 4, v) || colors(c, p, argv + 6, n - 4, col, 0))
			return 1;
		if (v[2] > 0 && v[3] > 0)
			ux_gfx_boxf(f, v[0], v[1], v[0] + v[2] - 1, v[1] + v[3] - 1, col[0]);
	} else if (!strcmp(sub, "fill") && n >= 2 && n <= 4) {
		if (ints(c, argv + 2, 2, v) || colors(c, p, argv + 4, n - 2, col, -3))
			return 1;
		seeds = sh_malloc(PAINT_SEEDS * sizeof(*seeds));
		if (!seeds) {
			sh_eprintf(c, "lcd: out of memory\n");
			return 1;
		}
		i = ux_gfx_paint(f, v[0], v[1], col[0], col[1], seeds, PAINT_SEEDS);
		sh_free(seeds);
		if (i != UX_OK) {
			sh_eprintf(c, "lcd: fill: shape too complex, partly filled\n");
			return 1;
		}
	} else if (!strcmp(sub, "text") && n >= 3) {
		if (ints(c, argv + 2, 2, v))
			return 1;
		/* the words joined by spaces */
		for (i = 4; i < argc; i++) {
			if (i > 4)
				v[0] = ux_gfx_text(f, v[0], v[1], " ", 1, 1, fh, scale, p->fg, p->bg);
			v[0] = ux_gfx_text(f, v[0], v[1], argv[i], strlen(argv[i]), 1, fh, scale, p->fg, p->bg);
		}
	} else
		return sh_usage(c, argv[0]);
	return 0;
}

static int c_lcd(struct sh_ctx *c, int argc, char **argv)
{
	const char *sub = argc > 1 ? argv[1] : "";
	struct pic *p;
	int v[2], r = 0, n = argc - 2;

	lock(1);
	if (argc == 1) {
		if (cur)
			sh_printf(c, "%d %d\n", cur->fb.w, cur->fb.h);
		else if (disp)
			sh_printf(c, "%d %d\n", disp->w, disp->h);
		else
			r = !!sh_eprintf(c, "lcd: no display\n");
	} else if (!strcmp(sub, "on") || !strcmp(sub, "off")) {
		if (disp && disp->light) {
			disp->light(sub[1] == 'n' ? 100 : 0);
			light = sub[1] == 'n';
		}
	} else if (!strcmp(sub, "size") && n == 1) {
		if (ints(c, argv + 2, 1, v) || v[0] < 1 || v[0] > 8)
			r = !!sh_eprintf(c, "lcd: size 1 to 8\n");
		else
			scale = v[0];
	} else if (!strcmp(sub, "font") && n == 1) {
		if (strcmp(argv[2], "8") && strcmp(argv[2], "16"))
			r = !!sh_eprintf(c, "lcd: font 8 or 16\n");
		else
			fh = argv[2][0] == '8' ? 8 : 16;
	} else if (!strcmp(sub, "output") && n >= 1 && n <= 3) {
		v[0] = 320, v[1] = 240;
		if (ints(c, argv + 3, n - 1, v) || v[0] < 1 || v[1] < 1 || v[0] > 4096 || v[1] > 4096)
			r = !!sh_eprintf(c, "lcd: output file.png [width [height]]\n");
		else if (strlen(argv[2]) >= sizeof(oname))
			r = !!sh_eprintf(c, "lcd: name too long\n");
		else {
			if (opic.px)
				pic_free(&opic);
			if (pic_new(&opic, v[0], v[1], 0))
				r = !!sh_eprintf(c, "lcd: out of memory\n");
			else {
				strcpy(oname, argv[2]);
				cur = &opic;
			}
		}
	} else if (!strcmp(sub, "close") && n == 0) {
		if (cur != &opic)
			r = !!sh_eprintf(c, "lcd: no output\n");
		else {
			r = save(c, &opic, oname);
			pic_free(&opic);
			cur = dpic.px ? &dpic : NULL;
		}
	} else if (!(p = pic(c))) {
		r = 1;
	} else if (!strcmp(sub, "color") && (n == 1 || n == 2)) {
		v[0] = color(c, p, argv[2], 0);
		v[1] = n == 2 ? color(c, p, argv[3], 1) : p->bg;
		if (v[0] < 0 || v[1] < -1)
			r = 1;
		else
			p->fg = v[0], p->bg = v[1];
	} else if (!strcmp(sub, "point") && n == 2) {
		if (ints(c, argv + 2, 2, v))
			r = 1;
		else if ((v[0] = ux_gfx_get(&p->fb, v[0], v[1])) < 0)
			r = !!sh_eprintf(c, "lcd: point outside\n");
		else
			sh_printf(c, "0x%06lx\n", (unsigned long)p->pal[v[0]]);
	} else if (!strcmp(sub, "save") && n == 1) {
		r = save(c, p, argv[2]);
	} else {
		r = draw(c, p, sub, argc, argv);
		if (p == &dpic) {
			ux_fb_flush(&p->fb);
			/* the backlight comes on at the first drawing */
			if (light < 0 && disp->light) {
				disp->light(100);
				light = 1;
			}
		}
	}
	lock(0);
	return r;
}

SH_CMD_TABLE(sh_lcd_cmds,
	{ "lcd", c_lcd, "lcd [clear|color|size|font|pset|line|box|boxf|circle|fill|text|on|off|"
	                "point|output|close|save] ... - drawing on the display or in a PNG file" },
);

#endif
