cmake_minimum_required(VERSION 3.16)
project(board_build_package LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BUILD_HEADLESS_APP "Build the experimental headless Qt runtime" OFF)

include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../common/telemetry)

add_executable(backend
  src/main.cpp
  src/backend.cpp
  src/sd_upload_protocol.cpp
  src/transport.cpp
  src/logger.cpp
  src/uwb_range_logger.cpp
  src/uuid_proto.cpp
  src/sensor_info.cpp
  src/parsers.cpp
  src/dat18_parser.cpp
  src/dat24_parser.cpp
  src/ota.cpp
  src/uwb_channel.cpp
  src/cmd_error.cpp
  src/uwb_host_config_sender.cpp
  ../common/telemetry/TelemetryReporter.cpp
)

if(MSVC)
  target_compile_options(backend PRIVATE /utf-8)
  target_compile_definitions(backend PRIVATE NOMINMAX)
endif()

if(WIN32)
  target_link_libraries(backend PRIVATE ws2_32 iphlpapi)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(backend PRIVATE Threads::Threads)
endif()

# The Windows delivery directory also contains Qt's MinGW runtime DLLs.  A
# backend built by a different GCC release must not bind to those DLLs at
# startup because libstdc++ ABI changes can produce an entry-point failure on
# another computer.  Keep the non-Qt backend self-contained instead.
if(MINGW)
  target_link_options(backend PRIVATE -static -static-libgcc -static-libstdc++)
endif()

set(BACKEND_OUTPUT_DIR "${CMAKE_BINARY_DIR}/bin/backend" CACHE PATH "Backend executable output directory")
set_target_properties(backend PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${BACKEND_OUTPUT_DIR}")

if(BUILD_HEADLESS_APP)
  add_subdirectory(headless_app)
endif()
