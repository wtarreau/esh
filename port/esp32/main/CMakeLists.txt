# the esh firmware: an application of the esh component (../components)
idf_component_register(
	SRCS "main.c" "lcd.c" "font8x16.c"
	REQUIRES esh esp_event esp_wifi esp_netif esp_eth nvs_flash littlefs
	         fatfs sdmmc esp_driver_sdmmc esp_driver_sdspi esp_driver_spi
	         esp_driver_gpio esp_partition)
