set(S ../../../src)
idf_component_register(
	SRCS "main.c" "port_esp.c" "cmds_esp.c"
	     "${S}/util.c" "${S}/format.c" "${S}/io.c" "${S}/vars.c" "${S}/expr.c"
	     "${S}/lex.c" "${S}/expand.c" "${S}/exec.c" "${S}/shell.c"
	     "${S}/lineedit.c" "${S}/cmd_core.c" "${S}/cmd_file.c"
	     "${S}/cmd_edit.c" "${S}/cmd_net.c"
	INCLUDE_DIRS "." "../../../include"
	REQUIRES esp_driver_uart esp_driver_gpio esp_driver_usb_serial_jtag
	         esp_timer esp_wifi esp_netif esp_eth nvs_flash lwip littlefs
	         fatfs sdmmc esp_driver_sdmmc esp_driver_sdspi esp_driver_spi)
