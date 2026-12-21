cmake_minimum_required(VERSION 3.16)
# the version shows the commit it was built from (config page, log, Home Assistant device info)
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
                OUTPUT_VARIABLE GIT_SHORT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(GIT_SHORT)
    set(PROJECT_VER "1.0.0-${GIT_SHORT}")
else()
    set(PROJECT_VER "1.0.0")
endif()
# The firmware is in src/, the default of PlatformIO, instead of main/
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/src")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(sureflap_hub)
