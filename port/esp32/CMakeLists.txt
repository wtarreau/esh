# esh for ESP-IDF (ESP32, ESP32-S2/S3, ESP32-C3/C6...):
#   . $IDF_PATH/export.sh; idf.py set-target esp32; idf.py build flash monitor
cmake_minimum_required(VERSION 3.16)
# espux, the hardware and system layer shared with ebasic, from the
# repository next to this one unless ESPUX_PATH says otherwise
set(ESPUX_PATH ${CMAKE_CURRENT_LIST_DIR}/../../../espux CACHE PATH "espux repository")
list(APPEND EXTRA_COMPONENT_DIRS ${ESPUX_PATH}/idf)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esh)
