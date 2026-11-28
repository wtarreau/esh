# an application embedding esh: a (simulated) thermostat which can be
# inspected and set from the console or over telnet
#   . $IDF_PATH/export.sh; idf.py set-target esp32; idf.py build flash monitor
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS ../../components)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(thermostat)
