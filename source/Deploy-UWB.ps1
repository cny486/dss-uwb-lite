$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$build = Join-Path $root 'build\ucrt64'
$stage = Join-Path $build ('stage-' + [guid]::NewGuid())
$out = Join-Path $root 'output'
foreach ($name in 'backend','ui') {
    New-Item -Type Directory -Force "$stage\$name" | Out-Null
}
Copy-Item "$build\backend\bin\backend\backend.exe" "$stage\backend"
Copy-Item "$build\bin\ui\ui_form_app.exe" "$stage\ui"
& "$env:UWB_TOOL_ROOT\bin\windeployqt6.exe" --release --compiler-runtime --no-translations --no-opengl-sw "$stage\ui\ui_form_app.exe"
if ($LASTEXITCODE) { throw 'Qt deployment failed' }
foreach ($file in Get-ChildItem $stage -File -Recurse) {
    $dest = Join-Path "$out\bin" $file.FullName.Substring($stage.Length+1)
    New-Item -Type Directory -Force (Split-Path $dest) | Out-Null
    Copy-Item -LiteralPath $file.FullName -Destination $dest -Force
    if ((Get-FileHash $dest).Hash -ne (Get-FileHash $file.FullName).Hash) { throw "Mismatch: $dest" }
}
& "$out\Start-UWB.ps1" -Check
