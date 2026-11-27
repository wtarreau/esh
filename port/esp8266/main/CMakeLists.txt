set(E ../../esp32/main)
set(S ../../../src)
idf_component_register(
	SRCS "${E}/main.c" "${E}/port_esp.c" "${E}/cmds_esp.c"
	     "${S}/util.c" "${S}/format.c" "${S}/io.c" "${S}/vars.c" "${S}/expr.c"
	     "${S}/lex.c" "${S}/expand.c" "${S}/exec.c" "${S}/shell.c"
	     "${S}/lineedit.c" "${S}/cmd_core.c" "${S}/cmd_file.c"
	     "${S}/cmd_edit.c" "${S}/cmd_net.c"
	INCLUDE_DIRS "${E}" "../../../include"
	REQUIRES spiffs esp8266 nvs_flash lwip tcpip_adapter pthread)

# the sizes suggested for the ESP8266 in PORTING.txt
target_compile_definitions(${COMPONENT_LIB} PRIVATE
	SH_LINE_MAX=128 SH_HIST_SIZE=512 SH_MAX_DEPTH=6 SH_MAX_NEST=16
	SH_CAPTURE_MAX=2048 SH_SCRIPT_MAX=4096 SH_MAX_FD=6)
