# esh as a component: the shell for an ESP-IDF (or ESP8266_RTOS_SDK)
# application, see include/esh.h. The core is in ../../../../src.
set(S ../../../../src)
set(srcs "esh_main.c" "port_esp.c" "cmds_esp.c" "cmds_hw.c" "cmds_bt.c" "jobs.c" "buttons.c"
	"${S}/util.c" "${S}/format.c" "${S}/io.c" "${S}/vars.c" "${S}/expr.c"
	"${S}/lex.c" "${S}/expand.c" "${S}/exec.c" "${S}/shell.c"
	"${S}/lineedit.c" "${S}/cmd_core.c" "${S}/cmd_file.c"
	"${S}/cmd_edit.c" "${S}/cmd_net.c" "${S}/cmd_http.c" "${S}/cmd_time.c" "${S}/cmd_xmodem.c" "${S}/cmd_disp.c"
	"${S}/cmd_json.c" "${S}/cmd_kv.c")

if(IDF_TARGET STREQUAL "esp8266")
	# "disp" only for an OLED: the RAM is short
	if(CONFIG_UX_OLED_SSD1306)
		set(disp 1)
	else()
		set(disp 0)
	endif()
	idf_component_register(SRCS ${srcs}
		INCLUDE_DIRS "include" "../../../../include"
		REQUIRES esp8266 nvs_flash lwip tcpip_adapter pthread espux)
	# the sizes suggested for the ESP8266 in doc/PORTING.txt
	target_compile_definitions(${COMPONENT_LIB} PUBLIC
		ESH_LINE_MAX=128 ESH_HIST_SIZE=512 ESH_MAX_DEPTH=8 ESH_MAX_NEST=16
		ESH_CAPTURE_MAX=2048 ESH_SCRIPT_MAX=8192 ESH_MAX_FD=6 ESH_MAX_BG=2 ESH_DISP=${disp} ESH_OTA=1
		ESH_COMPACT=1)
else()
	idf_component_register(SRCS ${srcs}
		INCLUDE_DIRS "include" "../../../../include"
		REQUIRES esp_timer esp_event esp_wifi esp_netif nvs_flash lwip espux)
	# 16 kB transfers, in internal memory: from PSRAM, the SD card driver
	# would write them sector by sector through a bounce buffer
	target_compile_definitions(${COMPONENT_LIB} PRIVATE
		ESH_XFER_BUF=16384 ESH_XFER_MALLOC=esh_xfer_malloc ESH_OTA=1)
endif()
