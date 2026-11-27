# esh for ESP-IDF (ESP32, ESP32-S2/S3, ESP32-C3/C6...):
#   . $IDF_PATH/export.sh; idf.py set-target esp32; idf.py build flash monitor
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esh)
