# the esh firmware of ../esp32/main, on the esh component of ../esp32/components
idf_component_register(
	SRCS "../../esp32/main/main.c" "../../esp32/main/oled.c"
	REQUIRES esh esp8266 nvs_flash spiffs tcpip_adapter espux)

# the version from git, in a header rewritten only when it changes
set(vh ${CMAKE_CURRENT_BINARY_DIR}/esh_version.h)
add_custom_target(esh_version ALL
	COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/version.sh -o ${vh}
	BYPRODUCTS ${vh} VERBATIM)
add_dependencies(${COMPONENT_LIB} esh_version)
target_include_directories(${COMPONENT_LIB} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
