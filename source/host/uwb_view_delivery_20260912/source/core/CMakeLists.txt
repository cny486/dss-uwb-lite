cmake_minimum_required(VERSION 3.16)
project(uwb_solver_core LANGUAGES CXX)

# 交付物 1：纯 C++ 解算核心，无 Qt / 无网络依赖。
# 本地和云端服务共用此库。

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---- 第三方：Eigen（仅头文件） ----
# 允许上层工程用 -DUWB_EIGEN_INCLUDE_DIR 覆盖，缺省用随库内置的 3.4.0。
set(UWB_EIGEN_INCLUDE_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/eigen-3.4.0"
    CACHE PATH "Eigen include directory")

# ---- 静态库 ----
add_library(uwb_solver_core STATIC
    src/UwbAutoCalibration.cpp
    src/UwbStaticNetworkManager.cpp
    src/StaticNetworkOptimizer.cpp   # 当前解算链路未使用，纯 Eigen，保留备用
    src/UwbSolver.cpp
    src/IncrementalSolver.cpp
    src/DistanceCalibration.cpp
)

target_include_directories(uwb_solver_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    SYSTEM PUBLIC
        "${UWB_EIGEN_INCLUDE_DIR}"
)

if(MSVC)
    target_compile_options(uwb_solver_core PRIVATE /W3 /EHsc /utf-8)
else()
    target_compile_options(uwb_solver_core PRIVATE -Wall -Wextra)
endif()

# ---- 验证用可执行（独立编译自检，不链接 Qt） ----
option(UWB_CORE_BUILD_TEST "Build the standalone sanity test for uwb_solver_core" ON)
if(UWB_CORE_BUILD_TEST)
    add_executable(uwb_core_smoke test/smoke_main.cpp)
    target_link_libraries(uwb_core_smoke PRIVATE uwb_solver_core)
    if(MSVC)
        target_compile_options(uwb_core_smoke PRIVATE /EHsc /utf-8)
    endif()

    add_executable(uwb_inc_smoke test/incremental_main.cpp)
    target_link_libraries(uwb_inc_smoke PRIVATE uwb_solver_core)
    if(MSVC)
        target_compile_options(uwb_inc_smoke PRIVATE /EHsc /utf-8)
    endif()
endif()
