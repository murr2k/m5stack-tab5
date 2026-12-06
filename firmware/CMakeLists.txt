cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tab5_tailnet)

# MicroLink truncates hostnames on purpose (strncpy with an explicit NUL or a
# zeroed struct). GCC flags that as stringop-truncation only with optimisation
# (-O2), and IDF turns the warning into an error.
idf_component_get_property(ml_lib camm2325__microlink COMPONENT_LIB)
target_compile_options(${ml_lib} PRIVATE -Wno-error=stringop-truncation)
