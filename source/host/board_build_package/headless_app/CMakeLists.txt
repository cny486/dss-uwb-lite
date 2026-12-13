cmake_minimum_required(VERSION 3.16)

set(HEADLESS_QT_COMPONENTS Core Network)
find_package(Qt6 QUIET COMPONENTS ${HEADLESS_QT_COMPONENTS})
if(Qt6_FOUND)
  set(HEADLESS_QT_MAJOR 6)
  find_package(Qt6 QUIET COMPONENTS SerialPort)
else()
  find_package(Qt5 REQUIRED COMPONENTS ${HEADLESS_QT_COMPONENTS})
  set(HEADLESS_QT_MAJOR 5)
  find_package(Qt5 QUIET COMPONENTS SerialPort)
endif()

set(CMAKE_AUTOMOC ON)
option(HEADLESS_REQUIRE_SERIALPORT "Fail configure if Qt SerialPort is unavailable" OFF)

add_executable(headless_app
  src/main.cpp
  src/ApplicationManager.cpp
  src/CloudAgentController.cpp
  src/CommandExecutor.cpp
  src/BackendControlClient.cpp
  src/RuntimeConfig.cpp
  src/SerialCliController.cpp
  src/ShellCommand.cpp
  src/ShellController.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/ApplicationManager.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/CloudAgentController.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/CommandExecutor.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/ShellCommand.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/ShellController.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/RuntimeConfig.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/SerialCliController.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../include/BackendControlClient.h
)

if(MSVC)
  target_compile_options(headless_app PRIVATE /utf-8)
  target_compile_definitions(headless_app PRIVATE NOMINMAX)
endif()

target_include_directories(headless_app PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/../include
)

if(HEADLESS_QT_MAJOR EQUAL 6)
  target_link_libraries(headless_app PRIVATE Qt6::Core Qt6::Network)
  if(Qt6SerialPort_FOUND)
    target_link_libraries(headless_app PRIVATE Qt6::SerialPort)
    target_compile_definitions(headless_app PRIVATE HAS_QT_SERIALPORT=1)
  else()
    if(HEADLESS_REQUIRE_SERIALPORT)
      message(FATAL_ERROR "Qt SerialPort is required. Install qtserialport dev package or disable HEADLESS_REQUIRE_SERIALPORT.")
    endif()
    target_compile_definitions(headless_app PRIVATE HAS_QT_SERIALPORT=0)
  endif()
else()
  target_link_libraries(headless_app PRIVATE Qt5::Core Qt5::Network)
  if(Qt5SerialPort_FOUND)
    target_link_libraries(headless_app PRIVATE Qt5::SerialPort)
    target_compile_definitions(headless_app PRIVATE HAS_QT_SERIALPORT=1)
  else()
    if(HEADLESS_REQUIRE_SERIALPORT)
      message(FATAL_ERROR "Qt SerialPort is required. Install qtserialport dev package or disable HEADLESS_REQUIRE_SERIALPORT.")
    endif()
    target_compile_definitions(headless_app PRIVATE HAS_QT_SERIALPORT=0)
  endif()
endif()

set_target_properties(headless_app PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
