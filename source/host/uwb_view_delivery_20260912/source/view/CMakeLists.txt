cmake_minimum_required(VERSION 3.16)
project(uwb_view LANGUAGES CXX)

# 交付物 2：Qt 静态库，把画图能力打包成一个 QWidget（UwbView）。
# = uwb_solver_core + 画图三件套 + HistoryDialog + 两数据入口。去掉 UwbTcpClient。

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# ---- 复用核心库（交付物 1） ----
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../core uwb_core_build)

# ---- Qt（去 TCP 后不需要 Network；DataVisualization 供 3D 散点 / 拱形示意） ----
find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Widgets DataVisualization)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Widgets DataVisualization)

# ---- uwb_view 静态库 ----
add_library(uwb_view STATIC
    include/UwbView.h       # 显式列出，确保 AUTOMOC 为 UwbView 生成 moc（头在 include/ 与 .cpp 不同目录）
    src/UwbView.cpp
    src/UwbScatterGraph.cpp
    src/UwbPlanarGraph.cpp
    src/ArchDemoDialog.cpp
    src/HistoryDialog.cpp   # P3b：已解绑 MainWindow，改依赖 IHistoryProvider
    src/ConstraintPanel.h   # P6：含 Q_OBJECT，显式列出确保 AUTOMOC 生成 moc
    src/ConstraintPanel.cpp # P6：库内自带约束配置面板（运行时切约束模式）
    resources/resources.qrc
)

target_include_directories(uwb_view
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"   # 对外唯一头 UwbView.h
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"       # 内部画图/对话框头
)

target_link_libraries(uwb_view
    PUBLIC
        uwb_solver_core
        Qt${QT_VERSION_MAJOR}::Widgets
        Qt${QT_VERSION_MAJOR}::DataVisualization
)

# MinGW 大翻译单元编译选项（照抄 UWB2 顶层，防 COFF section 上限 / 编码问题）。
if(MINGW)
    target_compile_options(uwb_view PRIVATE -Wa,-mbig-obj -finput-charset=UTF-8 -fexec-charset=UTF-8)
endif()
if(MSVC)
    target_compile_options(uwb_view PRIVATE /bigobj /utf-8 /EHsc)
endif()

# ---- 独立调试壳：QMainWindow 塞 UwbView，喂模拟数据 ----
option(UWB_VIEW_BUILD_HOST "Build the standalone debug host for uwb_view" ON)
if(UWB_VIEW_BUILD_HOST)
    add_executable(uwb_view_host test/view_host_main.cpp)
    target_link_libraries(uwb_view_host PRIVATE uwb_view Qt${QT_VERSION_MAJOR}::Widgets)
    if(MINGW)
        target_compile_options(uwb_view_host PRIVATE -Wa,-mbig-obj -finput-charset=UTF-8 -fexec-charset=UTF-8)
    endif()
    if(MSVC)
        target_compile_options(uwb_view_host PRIVATE /bigobj /utf-8 /EHsc)
    endif()
endif()
