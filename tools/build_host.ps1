<#
.SYNOPSIS
    Build the Windows host runtime (and/or its platform smoke test).

.DESCRIPTION
    Configures build_host/ with the devkitPro msys2 CMake + Ninja and the
    mingw64 (x86_64-w64-mingw32) GCC, then builds.

    The host build is headless: frames go to build_host/data/frames/*.ppm and
    audio to build_host/data/audio.wav.

.PARAMETER Clean
    Delete build_host/ before configuring.

.PARAMETER Smoke
    Build only the platform smoke test (smoke.exe), not the full runtime.

.PARAMETER Debug
    Configure with CMAKE_BUILD_TYPE=Debug (default: Release).

.EXAMPLE
    .\tools\build_host.ps1 -Clean -Smoke
    .\build_host\smoke.exe --frames 3
#>
param(
    [switch]$Clean,
    [switch]$Smoke,
    [switch]$Debug
)

$ErrorActionPreference = 'Stop'

function Fail([string]$Message) {
    Write-Host "error: $Message" -ForegroundColor Red
    exit 1
}

# --- locate the toolchain --------------------------------------------------
$dkp = $null
foreach ($candidate in @($env:IOSRT_DEVKITPRO, 'C:\devkitPro')) {
    if ($candidate -and (Test-Path (Join-Path $candidate 'msys2\usr\bin'))) {
        $dkp = (Resolve-Path $candidate).Path
        break
    }
}
if (-not $dkp) { Fail "devkitPro not found (expected C:\devkitPro); set IOSRT_DEVKITPRO" }

$msysBin = Join-Path $dkp 'msys2\usr\bin'
$mingwBin = Join-Path $dkp 'msys2\mingw64\bin'
$cmake = Join-Path $msysBin 'cmake.exe'
$cygpath = Join-Path $msysBin 'cygpath.exe'
$ninja = Join-Path $msysBin 'ninja.exe'
$gcc = Join-Path $mingwBin 'gcc.exe'
foreach ($tool in @($cmake, $cygpath, $ninja, $gcc)) {
    if (-not (Test-Path $tool)) { Fail "missing tool: $tool" }
}

# mingw64 gcc needs its DLLs (cc1.exe) on PATH; msys2's /usr/bin gcc must not
# shadow it, hence the explicit order.
$env:PATH = "$mingwBin;$msysBin;" + $env:PATH

function ConvertTo-MsysPath([string]$Path) {
    $converted = & $cygpath -u $Path
    if ($LASTEXITCODE -ne 0 -or -not $converted) { Fail "cygpath -u '$Path' failed" }
    return $converted.Trim()
}

$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build_host'
$config = if ($Debug) { 'Debug' } else { 'Release' }

# --- clean -----------------------------------------------------------------
if ($Clean -and (Test-Path $build)) {
    Write-Host "cleaning $build"
    Remove-Item -Recurse -Force $build
}

# --- configure -------------------------------------------------------------
$configureArgs = @(
    '-S', (ConvertTo-MsysPath $root),
    '-B', (ConvertTo-MsysPath $build),
    '-G', 'Ninja',
    "-DCMAKE_C_COMPILER=$(ConvertTo-MsysPath $gcc)",
    "-DCMAKE_BUILD_TYPE=$config",
    '-DIOSRT_TARGET=host',
    '-DIOSRT_BUILD_SMOKE=ON'
)
if ($Smoke) { $configureArgs += '-DIOSRT_BUILD_FULL=OFF' } else { $configureArgs += '-DIOSRT_BUILD_FULL=ON' }

Write-Host "== configure ($config) =="
Write-Host "cmake $($configureArgs -join ' ')"
& $cmake @configureArgs
if ($LASTEXITCODE -ne 0) { Fail "cmake configure failed ($LASTEXITCODE)" }

# --- build -----------------------------------------------------------------
# The platform smoke targets are built first and on their own: they only
# depend on platform_host.c + log.c, so work in progress in the runtime core
# cannot block the platform layer's artifacts.
Write-Host "== build (platform smoke targets) =="
& $cmake --build (ConvertTo-MsysPath $build) --target iosrt_host_smoke iosrt_path_smoke
if ($LASTEXITCODE -ne 0) { Fail "platform smoke build failed ($LASTEXITCODE)" }

Write-Host "== build (all targets) =="
& $cmake --build (ConvertTo-MsysPath $build)
$buildFailed = $LASTEXITCODE -ne 0

# --- report ----------------------------------------------------------------
$artifacts = @()
foreach ($name in @('smoke.exe', 'path_smoke.exe', 'pvrtc_smoke.exe', 'zombieinfection_host.exe')) {
    $path = Join-Path $build $name
    if (Test-Path $path) {
        $size = (Get-Item $path).Length
        $artifacts += $path
        Write-Host ("ARTIFACT: {0} ({1} bytes)" -f $path, $size) -ForegroundColor Green
    }
}

if ($buildFailed) {
    if ($artifacts.Count -gt 0) {
        Write-Host "error: build failed ($LASTEXITCODE); the artifacts above are complete, but the" -ForegroundColor Red
        Write-Host "       full runtime did not compile (see the compiler errors above)." -ForegroundColor Red
        Write-Host "       Use -Smoke while the runtime core is still being written." -ForegroundColor Red
    } else {
        Write-Host "error: build failed ($LASTEXITCODE)" -ForegroundColor Red
    }
    exit 1
}
if ($artifacts.Count -eq 0) { Fail "no artifact was produced in $build" }

if (Test-Path (Join-Path $build 'smoke.exe')) {
    Write-Host ""
    Write-Host "smoke test:"
    Write-Host ("  & '{0}' --frames 3" -f (Join-Path $build 'smoke.exe'))
    Write-Host ("  frames: {0}" -f (Join-Path $build 'data\frames'))
}

if (Test-Path (Join-Path $build 'pvrtc_smoke.exe')) {
    Write-Host ""
    Write-Host "PVRTC decoder test:"
    & (Join-Path $build 'pvrtc_smoke.exe')
    if ($LASTEXITCODE -ne 0) { Fail "pvrtc_smoke failed ($LASTEXITCODE)" }
}
