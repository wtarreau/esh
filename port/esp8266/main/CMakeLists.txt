# the esh firmware of ../esp32/main, on the esh component of ../esp32/components
idf_component_register(
	SRCS "../../esp32/main/main.c"
	REQUIRES esh esp8266 nvs_flash spiffs tcpip_adapter)
