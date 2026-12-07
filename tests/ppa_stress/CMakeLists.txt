# PPA SRM stress test for esp-idf#19462 on the Tab5 (see main/ppa_stress.c).
# Uses the firmware's esp_driver_ppa override; its DIG-734 mode comes from
# one of the sdkconfig.mode_* files, one build directory per mode:
#   idf.py -B build_le -D SDKCONFIG=build_le/sdkconfig
#          -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.mode_le" build
# then tools/ppa_stress_run.py runs it on the device.
cmake_minimum_required(VERSION 3.22)
set(EXTRA_COMPONENT_DIRS ${CMAKE_CURRENT_LIST_DIR}/../../firmware/components/esp_driver_ppa)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(ppa_stress)
