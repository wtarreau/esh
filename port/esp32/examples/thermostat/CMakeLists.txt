# an application embedding esh: a (simulated) thermostat which can be
# inspected and set from the console or over telnet
#   . $IDF_PATH/export.sh; idf.py set-target esp32; idf.py build flash monitor
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS ../../components)
# espux, which esh requires, next to esp32shell's repository
set(ESPUX_PATH ${CMAKE_CURRENT_LIST_DIR}/../../../../../espux CACHE PATH "espux repository")
list(APPEND EXTRA_COMPONENT_DIRS ${ESPUX_PATH}/idf)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(thermostat)
