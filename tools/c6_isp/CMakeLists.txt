# c6_isp: holds the Tab5's ESP32-C6 powered with no Wi-Fi and lets the PC
# reset it over the USB console, for reading or writing the C6 flash over J1.
# Built with the v0.1.0 toolchain (ESP-IDF 5.5.3) and the same BSP version.
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(c6_isp)
