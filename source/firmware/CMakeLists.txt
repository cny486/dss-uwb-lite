# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)
set(PROJECT_VER "V1.1-UWB.1-F11")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(DSS)

option(STATION_LWIP_SEND_DIAG "Log lwIP send pressure and timeouts" OFF)
if(STATION_LWIP_SEND_DIAG)
    include(cmake/lwip_send_diag.cmake)
endif()

