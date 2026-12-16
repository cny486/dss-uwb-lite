@echo off
pushd "%~dp0" || exit /b 1
node build.cjs
if errorlevel 1 (
  echo Check Node.js 18+ and the project documents.
  pause
) else (
  start "" "%~dp0progress.html"
)
popd
