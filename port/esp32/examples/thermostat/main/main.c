/*
 * A thermostat embedding esh: the application owns its control loop, its
 * settings in NVS and its network; esh adds a shell on the console and
 * over telnet, with two commands of the application, "temp" and
 * "setpoint", next to the shell's own (wifi, gpio, mem, heap...).
 *
 * The room is simulated: it warms up while the heater is on and cools
 * down otherwise. There is no file system: the shell works without one.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "esh.h"

/* ---- the application ---- */

static SemaphoreHandle_t lock;          /* the shell runs in other tasks */
static int temp = 180, setpoint = 200;  /* tenths of a degree */
static int heating;

static void control_task(void *arg)
{
	for (;;) {
		xSemaphoreTake(lock, portMAX_DELAY);
		temp += heating ? 2 : -1;
		if (temp < setpoint - 5)
			heating = 1;
		else if (temp > setpoint + 5)
			heating = 0;
		xSemaphoreGive(lock);
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
}

static void save_setpoint(int v)
{
	nvs_handle_t h;

	if (nvs_open("thermo", NVS_READWRITE, &h) == ESP_OK) {
		nvs_set_i32(h, "setpoint", v);
		nvs_commit(h);
		nvs_close(h);
	}
}

static void load_setpoint(void)
{
	nvs_handle_t h;
	int32_t v;

	if (nvs_open("thermo", NVS_READONLY, &h) == ESP_OK) {
		if (nvs_get_i32(h, "setpoint", &v) == ESP_OK)
			setpoint = v;
		nvs_close(h);
	}
}

/* ---- its commands in the shell ---- */

static int c_temp(struct esh_ctx *c, int argc, char **argv)
{
	int t, s, h;

	xSemaphoreTake(lock, portMAX_DELAY);
	t = temp;
	s = setpoint;
	h = heating;
	xSemaphoreGive(lock);
	esh_printf(c, "%d.%d C, setpoint %d.%d C, heater %s\n",
	          t / 10, t % 10, s / 10, s % 10, h ? "on" : "off");
	return 0;
}

/* setpoint [tenths]: shows or sets the setpoint, kept in NVS */
static int c_setpoint(struct esh_ctx *c, int argc, char **argv)
{
	esh_int v;

	if (argc == 1) {
		esh_printf(c, "%d\n", setpoint);
		return 0;
	}
	if (argc != 2 || esh_arg_int(c, argv[1], &v))
		return esh_usage(c, argv[0]);
	if (v < 50 || v > 300) {
		esh_eprintf(c, "setpoint: 50 to 300 (5.0 to 30.0 C)\n");
		return 1;
	}
	xSemaphoreTake(lock, portMAX_DELAY);
	setpoint = v;
	xSemaphoreGive(lock);
	save_setpoint(v);
	return 0;
}

ESH_CMD_TABLE(thermo_cmds,
	{ "temp",     c_temp,     "temp - temperature, setpoint and heater" },
	{ "setpoint", c_setpoint, "setpoint [tenths] - shows or sets the setpoint (200: 20.0 C)" },
);

/* ---- startup ---- */

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
	if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)
		esp_wifi_connect();
}

static void wifi_init(void)
{
	wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
	wifi_config_t wc = { 0 };

	esp_netif_create_default_wifi_sta();
	esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
	esp_wifi_init(&cfg);
	esp_wifi_set_mode(WIFI_MODE_STA);
	strncpy((char *)wc.sta.ssid, CONFIG_THERMO_WIFI_SSID, sizeof(wc.sta.ssid) - 1);
#ifdef CONFIG_THERMO_WIFI_PASSWORD
	strncpy((char *)wc.sta.password, CONFIG_THERMO_WIFI_PASSWORD, sizeof(wc.sta.password) - 1);
#endif
	esp_wifi_set_config(WIFI_IF_STA, &wc);
	esp_wifi_start();
}

void app_main(void)
{
	struct esh_config cfg = ESH_CONFIG_DEFAULT();

	/* what the application needs anyway */
	if (nvs_flash_init() != ESP_OK) {
		nvs_flash_erase();
		nvs_flash_init();
	}
	esp_netif_init();
	esp_event_loop_create_default();
	if (CONFIG_THERMO_WIFI_SSID[0])
		wifi_init();
	lock = xSemaphoreCreateMutex();
	load_setpoint();
	xTaskCreate(control_task, "control", 2048, NULL, 5, NULL);

	/* the shell, with the application's commands */
	esh_register(&thermo_cmds);
	cfg.profile = NULL;             /* no file system */
	cfg.autorun = NULL;
	esh_start(&cfg);
}
