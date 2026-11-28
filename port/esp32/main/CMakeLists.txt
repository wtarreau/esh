# the esh firmware: an application of the esh component (../components)
idf_component_register(
	SRCS "main.c" "lcd.c" "font8x16.c"
	REQUIRES esh esp_event esp_wifi esp_netif esp_eth nvs_flash littlefs
	         fatfs sdmmc esp_driver_sdmmc esp_driver_sdspi esp_driver_spi
	         esp_driver_gpio esp_partition espux)

# the version from git, in a header rewritten only when it changes
set(vh ${CMAKE_CURRENT_BINARY_DIR}/esh_version.h)
add_custom_target(esh_version ALL
	COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/version.sh -o ${vh}
	BYPRODUCTS ${vh} VERBATIM)
add_dependencies(${COMPONENT_LIB} esh_version)
target_include_directories(${COMPONENT_LIB} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
