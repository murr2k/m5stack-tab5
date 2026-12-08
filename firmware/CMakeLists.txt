cmake_minimum_required(VERSION 3.22)

# ESP-IDF v6.1.1 is the floor (decided 2026-12-08): the Tab5's bootloader,
# partition table and rollback come from it, and nothing here is tested on
# older releases. Moving to a newer one is a deliberate step (CLAUDE.md).
include($ENV{IDF_PATH}/tools/cmake/version.cmake)
set(TAB5_IDF "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}")
if(TAB5_IDF VERSION_LESS 6.1.1)
    message(FATAL_ERROR "ESP-IDF ${TAB5_IDF} is too old: this project needs v6.1.1 or newer (env6.ps1). "
                        "v0.1.0, the last 5.5.3 build, is a tag in this repository.")
endif()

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

# Re-stamp the app description (version, build date and time) on every build.
# IDF compiles them into esp_app_desc.c, which otherwise is rebuilt only when
# CMake reconfigures (after a commit), so uncommitted builds all showed the
# same version and build time in the firmware picker. A custom target always
# runs; touching the stamp makes that one object stale.
set(app_desc_stamp ${CMAKE_BINARY_DIR}/app_desc.stamp)
add_custom_target(app_desc_stamp
    COMMAND ${CMAKE_COMMAND} -E touch ${app_desc_stamp}
    BYPRODUCTS ${app_desc_stamp}
    VERBATIM)
idf_component_get_property(desc_lib esp_app_format COMPONENT_LIB)
idf_component_get_property(desc_dir esp_app_format COMPONENT_DIR)
set_source_files_properties(${desc_dir}/esp_app_desc.c TARGET_DIRECTORY ${desc_lib}
    PROPERTIES OBJECT_DEPENDS ${app_desc_stamp})
add_dependencies(${desc_lib} app_desc_stamp)

# idf.py -DTAB5_SECRETS=OFF build leaves main/secrets.h out, for images that
# leave the bench (an SD card, a release). Cached: pass ON to put it back.
option(TAB5_SECRETS "Compile main/secrets.h (LAN probe settings) into the image" ON)
if(NOT TAB5_SECRETS)
    idf_component_get_property(main_lib main COMPONENT_LIB)
    target_compile_definitions(${main_lib} PRIVATE TAB5_NO_SECRETS)
endif()

# MicroLink truncates hostnames on purpose (strncpy with an explicit NUL or a
# zeroed struct). GCC flags that as stringop-truncation only with optimisation
# (-O2), and IDF turns the warning into an error.
idf_component_get_property(ml_lib camm2325__microlink COMPONENT_LIB)
target_compile_options(${ml_lib} PRIVATE -Wno-error=stringop-truncation)
