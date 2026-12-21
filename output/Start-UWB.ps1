param([switch]$Check)
$ErrorActionPreference = 'Stop'
$ui = "$PSScriptRoot\bin\ui\ui_form_app.exe"
$backend = "$PSScriptRoot\bin\backend\backend.exe"
foreach ($file in $ui, "$PSScriptRoot\bin\ui\platforms\qwindows.dll", "$PSScriptRoot\bin\ui\Qt6DataVisualization.dll") {
    if (!(Test-Path -LiteralPath $file)) { throw "Not deployed: $file" }
}
$env:QT_PLUGIN_PATH = Split-Path $ui
$env:QT_QPA_PLATFORM_PLUGIN_PATH = "$env:QT_PLUGIN_PATH\platforms"
$cfg = Get-ItemProperty 'HKCU:\Software\dss\uwb_station_fusion\network' -ErrorAction SilentlyContinue
$local = $null
Push-Location $PSScriptRoot
try {
    if (!$cfg.external -or $cfg.external -eq '0') {
        $env:BACKEND_CONTROL_BIND_IP = '127.0.0.1'
        $env:BACKEND_UWB_BIND_IP = '127.0.0.1'
        $env:BACKEND_UWB_PORT = '54322'
        $env:BACKEND_CONTROL_PORT = if ($cfg.control) { $cfg.control } else { '54320' }
        $env:BACKEND_SENSORS_PORT = if ($cfg.device) { $cfg.device } else { '55321' }
        $ip = if ($cfg.bind) { $cfg.bind } else { '192.168.137.201' }
        $addresses = [Net.NetworkInformation.NetworkInterface]::GetAllNetworkInterfaces() | ForEach-Object {
            $_.GetIPProperties().UnicastAddresses | ForEach-Object { $_.Address.ToString() }
        }
        if ($ip -ne '0.0.0.0' -and $ip -notin $addresses) {
            Write-Warning 'Configured device IP unavailable; using loopback only. Check network settings.'
            $ip = '127.0.0.1'
        }
        $env:BACKEND_SENSORS_BIND_IP = $ip
        if ($Check) {
            & $backend --check-config
            if ($LASTEXITCODE) { throw 'Backend check failed' }
        } else {
            $local = Start-Process $backend -ArgumentList '--service' -WindowStyle Hidden -PassThru
            if ($local.WaitForExit(400)) { throw 'Local backend exited during startup' }
        }
    }
    if (!$Check) { Start-Process $ui -Wait }
} finally {
    if ($local -and !$local.HasExited) { $local.Kill() }
    Pop-Location
}
