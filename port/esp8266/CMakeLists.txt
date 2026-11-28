# esh for ESP8266_RTOS_SDK v3.4 (ESP8266, e.g. Wemos D1 mini), using the
# sources of ../esp32 (the esh component and its main):
#   . $IDF_PATH/export.sh; idf.py build flash monitor
cmake_minimum_required(VERSION 3.5)
set(EXTRA_COMPONENT_DIRS ../esp32/components)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esh)
