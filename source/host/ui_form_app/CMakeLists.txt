cmake_minimum_required(VERSION 3.16)

# Keep direct UI builds on the same MinGW runtime as Qt 6.9.1.  This is also
# enforced by build_ui.bat, but the fallback is needed when CMake is invoked
# directly from an IDE or a clean build directory.
if(WIN32 AND NOT DEFINED CMAKE_CXX_COMPILER)
  set(_ui_qt_mingw "D:/Qt/Tools/mingw1310_64")
  if(EXISTS "${_ui_qt_mingw}/bin/g++.exe")
    set(CMAKE_CXX_COMPILER "${_ui_qt_mingw}/bin/g++.exe" CACHE FILEPATH "Qt-compatible C++ compiler" FORCE)
    if(EXISTS "${_ui_qt_mingw}/bin/mingw32-make.exe")
      set(CMAKE_MAKE_PROGRAM "${_ui_qt_mingw}/bin/mingw32-make.exe" CACHE FILEPATH "Qt-compatible make program" FORCE)
    endif()
  endif()
endif()

project(ui_form_app LANGUAGES CXX)

include(CTest)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Qt
set(QT_COMPONENTS Widgets Network PrintSupport Concurrent)
find_package(Qt6 QUIET COMPONENTS ${QT_COMPONENTS})
if(Qt6_FOUND)
  set(QT_MAJOR 6)
else()
  find_package(Qt5 REQUIRED COMPONENTS ${QT_COMPONENTS})
  set(QT_MAJOR 5)
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

# The current UWB implementation is the 2026-09-12 delivery package at the
# repository root.  The package contains source/view + source/core and the
# same-toolchain prebuilt libraries under lib/.  Keep the paths configurable
# for rollback/testing, but do not default back to the historical embed tree.
set(UWB_VIEW_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../uwb_view_delivery_20260912/source/view" CACHE PATH "Embedded uwb_view source directory")
set(UWB_VIEW_DELIVERY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../uwb_view_delivery_20260912" CACHE PATH "Prebuilt uwb_view delivery directory")
set(UWB_LOCAL_DATAVIS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../embed/QtDataVisualization" CACHE PATH "Local Qt DataVisualization development files")
set(UWB_LOCAL_DATAVIS_DLL "${CMAKE_CURRENT_SOURCE_DIR}/../embed/dlls/Qt${QT_MAJOR}DataVisualization.dll" CACHE FILEPATH "Local Qt DataVisualization runtime DLL")
set(UWB_VIEW_USE_PREBUILT OFF CACHE BOOL "Use the delivery package libraries instead of compiling its source")
set(UWB_VIEW_BUILD_HOST OFF CACHE BOOL "Build embedded uwb_view standalone host" FORCE)
if (NOT UWB_VIEW_USE_PREBUILT AND NOT EXISTS "${UWB_VIEW_SOURCE_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "UwbView delivery source not found: ${UWB_VIEW_SOURCE_DIR}")
endif()
find_package(Qt${QT_MAJOR} QUIET COMPONENTS DataVisualization)
if (NOT TARGET Qt${QT_MAJOR}::OpenGL)
  find_package(Qt${QT_MAJOR} QUIET COMPONENTS OpenGL)
endif()
if (NOT TARGET Qt${QT_MAJOR}::DataVisualization
    AND EXISTS "${UWB_LOCAL_DATAVIS_DIR}/libQt${QT_MAJOR}DataVisualization.a"
    AND EXISTS "${UWB_LOCAL_DATAVIS_DIR}/Q3DScatter")
  if (NOT TARGET Qt${QT_MAJOR}::OpenGL)
    message(FATAL_ERROR "Local Qt DataVisualization requires Qt${QT_MAJOR}::OpenGL development files.")
  endif()
  add_library(Qt${QT_MAJOR}::DataVisualization STATIC IMPORTED GLOBAL)
  set_target_properties(Qt${QT_MAJOR}::DataVisualization PROPERTIES
    IMPORTED_LOCATION "${UWB_LOCAL_DATAVIS_DIR}/libQt${QT_MAJOR}DataVisualization.a"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/../embed;${UWB_LOCAL_DATAVIS_DIR}"
    INTERFACE_LINK_LIBRARIES "Qt${QT_MAJOR}::Core;Qt${QT_MAJOR}::Gui;Qt${QT_MAJOR}::OpenGL")
  set(UWB_VIEW_LOCAL_DATAVIS_DLL "${UWB_LOCAL_DATAVIS_DLL}")
  message(STATUS "Using local Qt DataVisualization from ${UWB_LOCAL_DATAVIS_DIR}")
endif()
if (NOT UWB_VIEW_USE_PREBUILT)
  if (NOT TARGET Qt${QT_MAJOR}::DataVisualization)
    message(FATAL_ERROR
      "UWB source build requires Qt${QT_MAJOR} DataVisualization development files. "
      "Qt${QT_MAJOR}DataVisualization.dll alone is not enough. "
      "Install the Qt Data Visualization module for the same Qt/MinGW kit, or configure "
      "with -DUWB_VIEW_USE_PREBUILT=ON to use the prebuilt libraries in ${UWB_VIEW_DELIVERY_DIR}.")
  endif()
  set(UWB_VIEW_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../uwb_view_delivery_20260912/source/fusion_view")
  add_subdirectory("${UWB_VIEW_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/fusion_view_build")
  target_compile_definitions(uwb_view PUBLIC DSS_UWB_ONLY=1)
else()
  set(UWB_VIEW_PREBUILT_LIB "${UWB_VIEW_DELIVERY_DIR}/lib/libuwb_view.a")
  set(UWB_CORE_PREBUILT_LIB "${UWB_VIEW_DELIVERY_DIR}/lib/libuwb_solver_core.a")
  set(UWB_VIEW_PREBUILT_INCLUDE "${UWB_VIEW_DELIVERY_DIR}/include")
  if (NOT EXISTS "${UWB_VIEW_PREBUILT_INCLUDE}/UwbView.h")
    set(UWB_VIEW_PREBUILT_INCLUDE "${UWB_VIEW_DELIVERY_DIR}/source/view/include")
  endif()
  set(UWB_CORE_PREBUILT_INCLUDE "${UWB_VIEW_DELIVERY_DIR}/source/core/include")
  get_filename_component(QT_RUNTIME_PREFIX "${Qt${QT_MAJOR}_DIR}/../../.." ABSOLUTE)
  set(QT_DATAVIS_RUNTIME_DLL "${QT_RUNTIME_PREFIX}/bin/Qt${QT_MAJOR}DataVisualization.dll")

  if (NOT EXISTS "${UWB_VIEW_PREBUILT_LIB}" OR NOT EXISTS "${UWB_CORE_PREBUILT_LIB}"
      OR NOT EXISTS "${UWB_VIEW_PREBUILT_INCLUDE}/UwbView.h"
      OR NOT EXISTS "${UWB_CORE_PREBUILT_INCLUDE}/uwb/UwbSolveTypes.h")
    message(FATAL_ERROR "Qt DataVisualization development files were not found, and prebuilt uwb_view delivery is incomplete: ${UWB_VIEW_DELIVERY_DIR}")
  endif()
  if (NOT EXISTS "${QT_DATAVIS_RUNTIME_DLL}" AND EXISTS "${UWB_LOCAL_DATAVIS_DLL}")
    set(QT_DATAVIS_RUNTIME_DLL "${UWB_LOCAL_DATAVIS_DLL}")
  endif()
  if (NOT EXISTS "${QT_DATAVIS_RUNTIME_DLL}")
    message(FATAL_ERROR "Qt DataVisualization development files were not found. Prebuilt uwb_view mode also needs ${QT_DATAVIS_RUNTIME_DLL}")
  endif()

  add_library(uwb_solver_core STATIC IMPORTED GLOBAL)
  set_target_properties(uwb_solver_core PROPERTIES
    IMPORTED_LOCATION "${UWB_CORE_PREBUILT_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${UWB_CORE_PREBUILT_INCLUDE}")

  add_library(uwb_view STATIC IMPORTED GLOBAL)
  set_target_properties(uwb_view PROPERTIES
    IMPORTED_LOCATION "${UWB_VIEW_PREBUILT_LIB}"
    INTERFACE_INCLUDE_DIRECTORIES "${UWB_VIEW_PREBUILT_INCLUDE};${UWB_CORE_PREBUILT_INCLUDE}"
    INTERFACE_LINK_LIBRARIES "uwb_solver_core;Qt${QT_MAJOR}::Widgets;${QT_DATAVIS_RUNTIME_DLL}")

  set(UWB_VIEW_PREBUILT_DATAVIS_DLL "${QT_DATAVIS_RUNTIME_DLL}")
  message(STATUS "Qt DataVisualization development files not found; using prebuilt uwb_view delivery with ${QT_DATAVIS_RUNTIME_DLL}")
endif()
set(HAS_EMBEDDED_UWB_VIEW 1)

# Includes for generated UI header and qcustomplot
# This project lives in 1220/ui_form_app, so the optional wave/QXlsx directory is external.
#set(WAVE_DIR "${CMAKE_SOURCE_DIR}/../../wave_seismic_cpp_1220")
#include_directories(${CMAKE_SOURCE_DIR}/../include)
#include_directories(${WAVE_DIR}/include)

add_executable(ui_form_app
  src/main.cpp
  ../common/session_logging/SessionArchive.cpp
  src/AppWindow.cpp
  recovery/client/barcodescanwidget.cpp
  recovery/client/uploadrecoveryclient.cpp
  recovery/client/uploadrecoverypage.cpp
  recovery/shared/deviceqrparser.cpp
  src/TunnelPages.cpp
  src/RobotNavigation.cpp
  src/NavigationDialog.cpp
  src/TunnelNetwork.cpp
  src/RangeJoint.cpp
  src/TunnelSurvey.cpp
  src/TunnelRoute.cpp
  src/TunnelRouteFit.cpp
  src/DeviceSettingsPanel.cpp
  src/UwbParallelScheduler.cpp
  src/UwbPageOps.cpp
  agent/src/AgentClient.cpp
  agent/src/AgentTrainingMemory.cpp
  agent/src/AgentDockWidget.cpp
  agent/src/AgentToolExecutor.cpp
  agent/src/TelemetryApiClient.cpp
  src/PositionXyPage.cpp
  src/low_power_mode.cpp
  src/SystemFilePlotHostPage.cpp
  src/SdUploadDialog.cpp
  src/OtaDialog.cpp
  src/cmd_templates.cpp
  src/SetCsvDialog.cpp
  src/waveform_plot_helper_light.cpp
  src/qcustomplot.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/qcustomplot.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/AppWindow.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/DeviceSettingsPanel.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/SystemFilePlotHostPage.h
  ${CMAKE_CURRENT_SOURCE_DIR}/agent/include/AgentClient.h
  ${CMAKE_CURRENT_SOURCE_DIR}/agent/include/AgentTrainingMemory.h
  ${CMAKE_CURRENT_SOURCE_DIR}/agent/include/AgentDockWidget.h
  ${CMAKE_CURRENT_SOURCE_DIR}/agent/include/AgentToolHost.h
  ${CMAKE_CURRENT_SOURCE_DIR}/agent/include/AgentToolExecutor.h
  ${CMAKE_CURRENT_SOURCE_DIR}/agent/include/TelemetryApiClient.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/PositionXyPage.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/low_power_mode.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/SdUploadDialog.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/OtaDialog.h
  ${CMAKE_CURRENT_SOURCE_DIR}/include/SetCsvDialog.h
)

target_include_directories(ui_form_app PRIVATE
  ${UWB_VIEW_DELIVERY_DIR}/source/core/third_party/eigen-3.4.0
  recovery/client recovery/shared
  ${CMAKE_CURRENT_SOURCE_DIR}/../board_build_package/include
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/agent/include
  ${CMAKE_CURRENT_SOURCE_DIR}/../common/session_logging)

if(QT_MAJOR EQUAL 6)
  target_link_libraries(ui_form_app PRIVATE Qt6::Widgets Qt6::Network Qt6::PrintSupport Qt6::Concurrent)
else()
  target_link_libraries(ui_form_app PRIVATE Qt5::Widgets Qt5::Network Qt5::PrintSupport Qt5::Concurrent)
endif()
if(HAS_EMBEDDED_UWB_VIEW)
  target_link_libraries(ui_form_app PRIVATE uwb_view)
  target_compile_definitions(ui_form_app PRIVATE HAS_EMBEDDED_UWB_VIEW=1)
  if(UWB_VIEW_LOCAL_DATAVIS_DLL AND EXISTS "${UWB_VIEW_LOCAL_DATAVIS_DLL}")
    add_custom_command(TARGET ui_form_app POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${UWB_VIEW_LOCAL_DATAVIS_DLL}"
        "$<TARGET_FILE_DIR:ui_form_app>")
  endif()
  if(UWB_VIEW_PREBUILT_DATAVIS_DLL)
    add_custom_command(TARGET ui_form_app POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${UWB_VIEW_PREBUILT_DATAVIS_DLL}"
        "$<TARGET_FILE_DIR:ui_form_app>")
  endif()
else()
  target_compile_definitions(ui_form_app PRIVATE HAS_EMBEDDED_UWB_VIEW=0)
endif()

# 可选集成 QXlsx（用于 xlsx 预览/导出），若存在则编译并链接
set(QXLSX_DIR "${WAVE_DIR}/QXlsx/QXlsx")
if (EXISTS "${QXLSX_DIR}/CMakeLists.txt")
  add_subdirectory(${QXLSX_DIR} ${CMAKE_BINARY_DIR}/QXlsx_build)
  target_link_libraries(ui_form_app PRIVATE QXlsx)
  target_include_directories(ui_form_app PRIVATE ${QXLSX_DIR}/header)
  target_compile_definitions(ui_form_app PRIVATE HAS_QXLSX=1)
else()
  target_compile_definitions(ui_form_app PRIVATE HAS_QXLSX=0)
endif()

# Windows 下输出到父工程 split_backend_0107 的 build-mingw/bin，
# 这样 backend/ui/launcher 三个程序在同一个 bin 目录；
# 其他平台继续使用各自 build 目录下的 bin。
if (WIN32)
  # CMAKE_SOURCE_DIR 此时是 ui_form_app 目录，上一层就是 1220 工程根目录
  get_filename_component(PARENT_PROJECT_ROOT "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
  if (NOT DEFINED UI_OUTPUT_BIN_ROOT OR UI_OUTPUT_BIN_ROOT STREQUAL "")
    get_filename_component(PARENT_PROJECT_ROOT "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
    set(UI_OUTPUT_BIN_ROOT "${PARENT_PROJECT_ROOT}/build-mingw/bin")
  endif()
else()
  if (NOT DEFINED UI_OUTPUT_BIN_ROOT OR UI_OUTPUT_BIN_ROOT STREQUAL "")
    set(UI_OUTPUT_BIN_ROOT "${CMAKE_BINARY_DIR}/bin")
  endif()
endif()

set(UI_OUTPUT_BIN_DIR "${UI_OUTPUT_BIN_ROOT}/ui")
file(MAKE_DIRECTORY "${UI_OUTPUT_BIN_ROOT}" "${UI_OUTPUT_BIN_DIR}")
set_target_properties(ui_form_app PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${UI_OUTPUT_BIN_DIR}")

if(BUILD_TESTING)
  add_executable(tunnel_planar_test test/tunnel_planar_test.cpp)
  add_executable(tunnel_selection_test test/tunnel_selection_test.cpp)
  add_executable(tunnel_route_test test/tunnel_route_test.cpp src/TunnelRoute.cpp)
  add_executable(tunnel_link_test test/tunnel_link_test.cpp)
  add_executable(tunnel_transition_test test/tunnel_transition_test.cpp)
  target_link_libraries(tunnel_transition_test PRIVATE Qt${QT_MAJOR}::Widgets)
  add_executable(tunnel_route_settings_test test/tunnel_route_settings_test.cpp)
  target_link_libraries(tunnel_route_settings_test PRIVATE Qt${QT_MAJOR}::Widgets)
  add_library(tunnel_test_solver STATIC src/TunnelNetwork.cpp src/TunnelSurvey.cpp src/RangeJoint.cpp
    src/TunnelRoute.cpp src/TunnelRouteFit.cpp)
  target_link_libraries(tunnel_test_solver PUBLIC Qt${QT_MAJOR}::Core)
  target_include_directories(tunnel_test_solver PUBLIC src PRIVATE
    ${UWB_VIEW_DELIVERY_DIR}/source/core/third_party/eigen-3.4.0)
  add_executable(tunnel_network_test test/tunnel_network_test.cpp)
  target_link_libraries(tunnel_network_test PRIVATE tunnel_test_solver)
  add_executable(tunnel_forced_test test/tunnel_forced_test.cpp)
  target_link_libraries(tunnel_forced_test PRIVATE tunnel_test_solver)
  add_test(NAME tunnel_forced_test COMMAND tunnel_forced_test)
  add_executable(tunnel_editor_test test/tunnel_editor_test.cpp)
  target_link_libraries(tunnel_editor_test PRIVATE tunnel_test_solver Qt${QT_MAJOR}::Widgets)
  add_test(NAME tunnel_editor_test COMMAND tunnel_editor_test)
  set_tests_properties(tunnel_editor_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  add_executable(tunnel_collection_test test/tunnel_collection_test.cpp)
  target_link_libraries(tunnel_collection_test PRIVATE tunnel_test_solver Qt${QT_MAJOR}::Widgets Qt${QT_MAJOR}::Network)
  foreach(t IN ITEMS tunnel_planar_test tunnel_selection_test tunnel_network_test
                     tunnel_route_test tunnel_route_settings_test tunnel_transition_test tunnel_link_test tunnel_collection_test)
    target_link_libraries(${t} PRIVATE Qt${QT_MAJOR}::Core)
    add_test(NAME ${t} COMMAND ${t} WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/test")
  endforeach()
  set_tests_properties(tunnel_route_settings_test tunnel_transition_test tunnel_collection_test PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

if(BUILD_TESTING)
  add_executable(robot_navigation_test test/robot_navigation_test.cpp src/RobotNavigation.cpp)
  target_include_directories(robot_navigation_test PRIVATE include)
  target_link_libraries(robot_navigation_test PRIVATE Qt${QT_MAJOR}::Core Qt${QT_MAJOR}::Gui)
  add_test(NAME robot_navigation_test COMMAND robot_navigation_test)
endif()
