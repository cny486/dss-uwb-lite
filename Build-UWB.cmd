@echo off
setlocal
pushd "%~dp0" || exit /b 1
if not defined UWB_TOOL_ROOT set "UWB_TOOL_ROOT=D:\tool\dss-uwb-lite\ucrt64"
set "kit=%UWB_TOOL_ROOT%\bin"
set "PATH=%kit%;%PATH%"
set "QT_PLUGIN_PATH="
set "QT_QPA_PLATFORM_PLUGIN_PATH="
set "CMAKE_PREFIX_PATH=%UWB_TOOL_ROOT%"
set "CC=%kit%\gcc.exe"
set "CXX=%kit%\g++.exe"
for %%i in (gcc g++ cmake ninja qmake6 ctest) do if not exist "%kit%\%%i.exe" (echo Missing %kit%\%%i.exe & goto fail)
if not defined UWB_JOBS set UWB_JOBS=4
set "out=%CD%\build\ucrt64"
if not exist "%out%" mkdir "%out%"
qmake6 -query QT_VERSION || goto fail
gcc -std=c11 -Wall -Wextra source\tests\uwb_v2_test.c -o "%out%\uwb_v2_test.exe" || goto fail
"%out%\uwb_v2_test.exe" || goto fail
if /i "%~1"=="test-c" goto done
if /i "%~1"=="ui" goto ui
cmake -S source/host/board_build_package -B "%out%\backend" -G Ninja -DCMAKE_BUILD_TYPE=Release || goto fail
cmake --build "%out%\backend" --parallel %UWB_JOBS% || goto fail
if /i "%~1"=="backend" goto done
:ui
cmake -S source/host/ui_form_app -B "%out%\ui" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON "-DUI_OUTPUT_BIN_ROOT=%out%\bin" || goto fail
cmake --build "%out%\ui" --parallel %UWB_JOBS% || goto fail
ctest --test-dir "%out%\ui" --no-tests=error --output-on-failure || goto fail
if /i "%~1"=="deploy" (
  powershell.exe -NoProfile -ExecutionPolicy Bypass -File source\Deploy-UWB.ps1 || goto fail
)
:done
echo Build and checks passed: %out%
popd
exit /b 0
:fail
echo Build or checks failed.
popd
exit /b 1
