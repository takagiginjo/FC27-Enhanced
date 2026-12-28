param(
    [Parameter(Mandatory = $true)]
    [string]$ReshadeSdkInclude,
    [string]$BuildDir = "build"
)

$ErrorActionPreference = "Stop"
if (-not (Test-Path (Join-Path $ReshadeSdkInclude "reshade.hpp"))) {
    throw "Could not find reshade.hpp in: $ReshadeSdkInclude"
}

cmake -S $PSScriptRoot -B (Join-Path $PSScriptRoot $BuildDir) -A x64 "-DRESHADE_SDK_INCLUDE=$ReshadeSdkInclude"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed." }

cmake --build (Join-Path $PSScriptRoot $BuildDir) --config Release
if ($LASTEXITCODE -ne 0) { throw "Probe build failed." }

Write-Host "Built probe in $BuildDir. Copy 00-FC27-Daylight-Probe.addon64 next to FC27.exe for offline capture."
