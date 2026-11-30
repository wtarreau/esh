/*
 * esh - the Bluetooth keyboard (CONFIG_ESH_BT_KEYBOARD, the ESP32 with
 * Classic Bluetooth), over espux's (espux_btkb.h): what is typed on it
 * goes to the console, as if typed on the serial terminal.
 *
 *   bt [status]      the keyboard connected or not, $BT_KEYBOARD (1/0)
 *   bt pair          pairs with the nearest keyboard in pairing mode
 *   bt forget        forgets the keyboard paired
 *   bt layout [us|fr]  shows or changes the keyboard layout
 *   bt unload        stops Bluetooth until the next reboot, freeing its
 *                    memory (for Wi-Fi...)
 *
 * The keyboard paired reconnects by itself at startup or when a key is
 * pressed on it.
 */
#include <string.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#include "espux_btkb.h"
#include "esh.h"
#include "esh_priv.h"

#ifndef CONFIG_ESH_BT_LAYOUT_FR
#define CONFIG_ESH_BT_LAYOUT_FR 0
#endif

#if CONFIG_ESH_BT_KEYBOARD && UX_HAVE_BTKB

/* the break of pairing: ^C in the shell */
static int brk(void *arg)
{
	return esh_break(arg);
}

/* pairing's progress */
static void pair_cb(void *arg, enum ux_btkb_event ev, const char *info)
{
	struct esh_ctx *c = arg;

	if (ev == UX_BTKB_FOUND)
		esh_printf(c, "pairing with %s\n", *info ? info : "a keyboard");
	else
		esh_printf(c, "type %s then Enter on the keyboard\n", info);
}

static int loaded(struct esh_ctx *c)
{
	if (ux_btkb_loaded())
		return 1;
	esh_eprintf(c, "bt: Bluetooth was unloaded, reboot to use it again\n");
	return 0;
}

static int b_status(struct esh_ctx *c, int argc, char **argv)
{
	int on = ux_btkb_connected();

	if (!ux_btkb_loaded())
		esh_puts(c, "unloaded\n");
	else
		esh_printf(c, "%s, layout %s\n", on ? "keyboard connected" : "no keyboard",
		          ux_btkb_get_layout() == UX_KB_FR ? "fr" : "us");
	esh_setvar(c, "BT_KEYBOARD", on ? "1" : "0");
	return !on;
}

static int b_pair(struct esh_ctx *c, int argc, char **argv)
{
	if (!loaded(c))
		return 1;
	esh_puts(c, "looking for keyboards in pairing mode...\n");
	switch (ux_btkb_pair(pair_cb, c, brk, c)) {
	case UX_OK:
		esh_puts(c, "keyboard connected\n");
		return 0;
	case UX_ENOENT:
		esh_eprintf(c, "bt: no keyboard found\n");
		return 1;
	case UX_EIO:
		esh_eprintf(c, "bt: pairing failed\n");
		return 1;
	case UX_ETIMEOUT:
		esh_eprintf(c, "bt: no connection\n");
		return 1;
	case UX_EINTR:
		return 1;
	default:
		esh_eprintf(c, "bt: Bluetooth is not running\n");
		return 1;
	}
}

static int b_forget(struct esh_ctx *c, int argc, char **argv)
{
	if (!loaded(c))
		return 1;
	ux_btkb_forget();
	return 0;
}

static int b_layout(struct esh_ctx *c, int argc, char **argv)
{
	if (argc == 1) {
		esh_printf(c, "%s\n", ux_btkb_get_layout() == UX_KB_FR ? "fr" : "us");
		return 0;
	}
	if (argc != 2 || (strcmp(argv[1], "us") && strcmp(argv[1], "fr")))
		return esh_usage(c, "bt");
	ux_btkb_layout(strcmp(argv[1], "fr") ? UX_KB_US : UX_KB_FR);
	return 0;
}

static int b_unload(struct esh_ctx *c, int argc, char **argv)
{
	long freed;

	if (!loaded(c))
		return 1;
	if (ux_btkb_unload(&freed) != UX_OK) {
		esh_eprintf(c, "bt: cannot unload now\n");
		return 1;
	}
	esh_printf(c, "Bluetooth unloaded until reboot, %ld kB freed\n", freed >> 10);
	return 0;
}

static const struct esh_subcmd bt_sub[] = {
	{ "status", b_status, "status - the keyboard connected or not, $BT_KEYBOARD" },
	{ "pair",   b_pair,   "pair - pairs with the nearest keyboard in pairing mode" },
	{ "forget", b_forget, "forget - forgets the keyboard paired" },
	{ "layout", b_layout, "layout [us|fr] - shows or changes the keyboard layout" },
	{ "unload", b_unload, "unload - stops Bluetooth until reboot, freeing its memory" },
};

static int c_bt(struct esh_ctx *c, int argc, char **argv)
{
	if (argc == 1)
		return b_status(c, argc, argv);
	return esh_subcmd(c, argc, argv);
}

ESH_CMD_TABLE(esh_bt_cmds,
	{ "bt", c_bt, "bt [status|pair|forget|layout|unload] - Bluetooth keyboard", ESH_SUB(bt_sub) },
);

void esh_bt_register(void)
{
	/* in the background: it takes a while. Not in QEMU (the build with
	 * its Ethernet), whose missing controller makes ESP-IDF abort.
	 */
#if CONFIG_ESH_QEMU_ETH
	ux_btkb_layout(CONFIG_ESH_BT_LAYOUT_FR ? UX_KB_FR : UX_KB_US);
#elif CONFIG_ESH_BT_LAYOUT_FR
	ux_btkb_start("esh", UX_KB_FR);
#else
	ux_btkb_start("esh", UX_KB_US);
#endif
	esh_register(&esh_bt_cmds);
}

/* a byte typed on the keyboard, <0 if none */
int esh_bt_key(void)
{
	return ux_btkb_key();
}

#else

void esh_bt_register(void)
{
}

int esh_bt_key(void)
{
	return -1;
}

#endif
