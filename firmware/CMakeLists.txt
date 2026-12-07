cmake_minimum_required(VERSION 3.22)

# esp_hosted 3.1.0 plus the esp-hosted-mcu#259 fix is generated, not
# committed: make sure overrides/esp_hosted is current before the component
# manager (run from project.cmake) resolves its override_path.
find_program(TAB5_PYTHON NAMES python python3 REQUIRED)
execute_process(
    COMMAND ${TAB5_PYTHON} ${CMAKE_CURRENT_LIST_DIR}/../tools/esp_hosted_259/make_override.py
    RESULT_VARIABLE eh_result)
if(NOT eh_result EQUAL 0)
    message(FATAL_ERROR "tools/esp_hosted_259/make_override.py failed (${eh_result})")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tab5_tailnet)

# MicroLink truncates hostnames on purpose (strncpy with an explicit NUL or a
# zeroed struct). GCC flags that as stringop-truncation only with optimisation
# (-O2), and IDF turns the warning into an error.
idf_component_get_property(ml_lib camm2325__microlink COMPONENT_LIB)
target_compile_options(${ml_lib} PRIVATE -Wno-error=stringop-truncation)
