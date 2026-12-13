#requires -Version 5.1
<#
.SYNOPSIS
Generate a UUID NVS partition without rebuilding the firmware.
.DESCRIPTION
Accepts DSS-UWB-D-000001 or DSS-UWB-B-000100, as well as the full station UUID or a legacy
six-character hexadecimal UUID (000223). With no UUID argument, prompts
for input. Outputs NVS.bin and nvs.csv under output/nvs/<UUID> by default.
Uses the ESP-IDF Python environment; does not flash a device.
.EXAMPLE
& .\tools\generate_uuid_nvs.ps1
.EXAMPLE
& .\tools\generate_uuid_nvs.ps1 -Uuid 'dss-2606-1220-p-000223'
.EXAMPLE
& .\tools\generate_uuid_nvs.ps1 -Uuid '000223' -OutputDirectory 'E:\nvs\station001'
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [string]$Uuid,
    [string]$OutputDirectory,
    [string]$PythonExe
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot

if ([string]::IsNullOrWhiteSpace($Uuid)) {
    $Uuid = Read-Host 'Enter UUID (DSS-UWB-D-000001 or DSS-UWB-B-000100)'
}
$Uuid = $Uuid.Trim()
[byte[]]$uuidBytes = New-Object byte[] 32

if ($Uuid -cmatch '^[0-9A-Fa-f]{6}$') {
    $Uuid = $Uuid.ToUpperInvariant()
    $suffix = $Uuid
} elseif ($Uuid -match '^DSS-UWB-([DB])-([0-9]{6})$') {
    $role = $Matches[1].ToUpperInvariant()
    $suffix = $Matches[2]
    $minimum = if ($role -eq 'D') { 1 } else { 100 }
    if ([int]$suffix -lt $minimum) {
        throw "DSS-UWB-$role serials start at $($minimum.ToString('000000'))."
    }
    $Uuid = "DSS-UWB-$role-$suffix"
} elseif ($Uuid -cmatch '^dss-([0-9]{4,6})-([A-Za-z0-9_-]{1,16})-([pPeEbB])-([0-9]{6})$') {
    $Uuid = 'dss-{0}-{1}-{2}-{3}' -f $Matches[1], $Matches[2], $Matches[3].ToLowerInvariant(), $Matches[4]
    if ($Uuid.Length -gt 32) {
        throw 'The encoded UUID must fit in 32 bytes. Shorten the batch or sensor version.'
    }
    $suffix = $Uuid.Substring($Uuid.Length - 6)
} else {
    throw 'Invalid UUID. Use DSS-UWB-D-000001, DSS-UWB-B-000100, a full station UUID or exactly 6 hex characters.'
}

if ($Uuid.Length -gt 6) {
    # Match board_build_package/src/backend.cpp:build_set_uuid_packet:
    # digits become values 0..9, other characters retain their ASCII code.
    # The encoded text is right-aligned; the last three bytes are replaced below.
    $start = 32 - $Uuid.Length
    for ($i = 0; $i -lt $Uuid.Length; $i++) {
        $code = [int][char]$Uuid[$i]
        if ($code -ge 48 -and $code -le 57) { $code -= 48 }
        $uuidBytes[$start + $i] = [byte]$code
    }
}

# Parse the suffix as hex, matching the host's packed three-byte suffix.
# For example, 000300 -> 00 03 00, rather than decimal integer 300.
$suffixValue = [Convert]::ToUInt32($suffix, 16)
$uuidBytes[29] = [byte](($suffixValue -shr 16) -band 255)
$uuidBytes[30] = [byte](($suffixValue -shr 8) -band 255)
$uuidBytes[31] = [byte]($suffixValue -band 255)
$uuidHex = [BitConverter]::ToString($uuidBytes).Replace('-', '')

# Use the current build's NVS layout when available. Defaults are the
# project's partitions_two_ota_large layout with the table at 0x8000.
$partitionSize = 0x6000
$flashOffset = 0x9000
$partitionPath = Join-Path $projectRoot '..\..\artifacts\firmware\partition_table\partition-table.bin'
if (Test-Path -LiteralPath $partitionPath -PathType Leaf) {
    $table = [IO.File]::ReadAllBytes($partitionPath)
    $nvsFound = $false
    for ($offset = 0; $offset + 32 -le $table.Length; $offset += 32) {
        if ([BitConverter]::ToUInt16($table, $offset) -ne 0x50AA) { break }
        $label = [Text.Encoding]::ASCII.GetString($table, $offset + 12, 16).Trim([char]0)
        if ($label -eq 'nvs' -and $table[$offset + 2] -eq 1 -and $table[$offset + 3] -eq 2) {
            $flashOffset = [BitConverter]::ToUInt32($table, $offset + 4)
            $partitionSize = [BitConverter]::ToUInt32($table, $offset + 8)
            $nvsFound = $true
            break
        }
    }
    if (-not $nvsFound) { throw 'No data/nvs partition named nvs in the build partition table.' }
}
if ($partitionSize -lt 0x3000 -or $partitionSize % 4096 -ne 0) {
    throw 'NVS partition size must be at least 0x3000 and a multiple of 4096.'
}

# Prefer the supplied interpreter, then ESP-IDF's active/build interpreter,
# then Python on PATH. Only select an interpreter with the NVS generator.
$pythonCandidates = @()
if (-not [string]::IsNullOrWhiteSpace($PythonExe)) {
    $pythonCandidates += $PythonExe
} else {
    if ($env:IDF_PYTHON_ENV_PATH) {
        $pythonCandidates += Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
    }
    $cachePath = Join-Path $projectRoot 'build\CMakeCache.txt'
    if (Test-Path -LiteralPath $cachePath -PathType Leaf) {
        foreach ($line in Get-Content -LiteralPath $cachePath) {
            if ($line -match '^PYTHON:[^=]+=(.+)$') { $pythonCandidates += $Matches[1]; break }
        }
    }
    $pathPython = Get-Command python -CommandType Application -ErrorAction SilentlyContinue
    if ($pathPython) { $pythonCandidates += $pathPython[0].Source }
}
$resolvedPython = $null
foreach ($candidate in ($pythonCandidates | Select-Object -Unique)) {
    if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) { continue }
    try {
        & $candidate -B -c 'import esp_idf_nvs_partition_gen.nvs_partition_gen' 2>&1 | Out-Null
        if ($LASTEXITCODE -eq 0) { $resolvedPython = $candidate; break }
    } catch {
        # Try the next configured interpreter.
    }
}
if (-not $resolvedPython) {
    throw 'Cannot find an ESP-IDF Python with esp_idf_nvs_partition_gen. Specify -PythonExe with the ESP-IDF python.exe path.'
}

if ([string]::IsNullOrWhiteSpace($OutputDirectory)) {
    $OutputDirectory = Join-Path $projectRoot ('output\nvs\' + $Uuid)
}
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$finalBin = Join-Path $OutputDirectory 'NVS.bin'
$finalCsv = Join-Path $OutputDirectory 'nvs.csv'
$workName = '.uuid-' + [Guid]::NewGuid().ToString('N')
$workCsv = Join-Path $OutputDirectory ($workName + '.csv')
$workBin = Join-Path $OutputDirectory ($workName + '.bin')

try {
    @('key,type,encoding,value', 'UUID,namespace,,', "uuid,data,hex2bin,$uuidHex") |
        Set-Content -LiteralPath $workCsv -Encoding ASCII
    & $resolvedPython -B -m esp_idf_nvs_partition_gen generate --version 2 `
        --outdir $OutputDirectory $workCsv ($workName + '.bin') ('0x{0:X}' -f $partitionSize)
    if ($LASTEXITCODE -ne 0) { throw 'ESP-IDF NVS generation failed.' }
    if (-not (Test-Path -LiteralPath $workBin -PathType Leaf)) { throw 'The generator did not produce a binary.' }
    if ((Get-Item -LiteralPath $workBin).Length -ne $partitionSize) { throw 'Generated NVS size does not match the partition size.' }
    # Keep the previous result until generation succeeds.
    Move-Item -LiteralPath $workBin -Destination $finalBin -Force
    Move-Item -LiteralPath $workCsv -Destination $finalCsv -Force
} finally {
    foreach ($workFile in @($workCsv, $workBin)) {
        if (Test-Path -LiteralPath $workFile -PathType Leaf) { Remove-Item -LiteralPath $workFile -Force }
    }
}

Write-Host "UUID:       $Uuid"
Write-Host "Suffix:     $suffix"
Write-Host "Raw HEX:    $uuidHex"
Write-Host ('UWB addr:   0x{0:X4}' -f (([int]$uuidBytes[30] -shl 8) -bor [int]$uuidBytes[31]))
Write-Host "NVS binary: $finalBin"
Write-Host ('Size:       {0} bytes (0x{0:X})' -f $partitionSize)
Write-Host ('Flash at:   0x{0:X}' -f $flashOffset)
Write-Host 'Writing this partition replaces existing NVS settings. No device has been flashed.'
