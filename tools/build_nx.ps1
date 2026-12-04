<#
.SYNOPSIS
    Build the Nintendo Switch NRO (and/or its platform smoke test).

.DESCRIPTION
    Configures build_nx/ with the devkitPro Switch toolchain (Switch.cmake),
    devkitA64 GCC and Ninja, then builds zombieinfection.nro (full runtime) or
    smoke.nro (platform smoke test).

    DEVKITPRO / DEVKITA64 are exported in the MSYS form the devkitPro CMake
    modules expect (/opt/devkitpro, /opt/devkitpro/devkitA64).

.PARAMETER Clean
    Delete build_nx/ before configuring.

.PARAMETER Smoke
    Build only the platform smoke test (smoke.nro), not the full runtime.

.PARAMETER Debug
    Configure with CMAKE_BUILD_TYPE=Debug (default: Release).  Debug builds
    also enable the libnx text console (IOSRT_NX_CONSOLE=ON).

.EXAMPLE
    .\tools\build_nx.ps1 -Clean -Smoke
    # copy build_nx\smoke.nro to sdmc:/switch/zombieinfection_nx/ and launch it from hbmenu
#>
param(
    [switch]$Clean,
    [switch]$Smoke,
    [switch]$Debug,
    # Directory holding the per-game layer (main_*.c, platform_hooks.c). Defaults
    # to <repo>/game/zombieinfection; pass another path to build a game whose
    # repository lives outside this tree.
    [string]$GameDir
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
$a64Bin = Join-Path $dkp 'devkitA64\bin'
$toolsBin = Join-Path $dkp 'tools\bin'
$cmake = Join-Path $msysBin 'cmake.exe'
$cygpath = Join-Path $msysBin 'cygpath.exe'
$ninja = Join-Path $msysBin 'ninja.exe'
$toolchain = Join-Path $dkp 'cmake\Switch.cmake'
foreach ($tool in @($cmake, $cygpath, $ninja, $toolchain)) {
    if (-not (Test-Path $tool)) { Fail "missing tool: $tool" }
}
if (-not (Test-Path (Join-Path $a64Bin 'aarch64-none-elf-gcc.exe'))) {
    Fail "devkitA64 not found in $a64Bin"
}

$env:PATH = "$a64Bin;$toolsBin;$msysBin;" + $env:PATH

function ConvertTo-MsysPath([string]$Path) {
    $converted = & $cygpath -u $Path
    if ($LASTEXITCODE -ne 0 -or -not $converted) { Fail "cygpath -u '$Path' failed" }
    return $converted.Trim()
}

# The devkitPro CMake modules resolve DEVKITPRO as an MSYS path.
$env:DEVKITPRO = ConvertTo-MsysPath $dkp
$env:DEVKITA64 = "$env:DEVKITPRO/devkitA64"
Write-Host "DEVKITPRO=$env:DEVKITPRO DEVKITA64=$env:DEVKITA64"

$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build_nx'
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
    "-DCMAKE_TOOLCHAIN_FILE=$(ConvertTo-MsysPath $toolchain)",
    "-DCMAKE_BUILD_TYPE=$config",
    '-DIOSRT_TARGET=nx',
    '-DIOSRT_BUILD_SMOKE=ON'
)
if ($Debug) { $configureArgs += '-DIOSRT_NX_CONSOLE=ON' } else { $configureArgs += '-DIOSRT_NX_CONSOLE=OFF' }
if ($Smoke) { $configureArgs += '-DIOSRT_BUILD_FULL=OFF' } else { $configureArgs += '-DIOSRT_BUILD_FULL=ON' }

if ($GameDir) {
    $configureArgs += "-DIOSRT_GAME_DIR=$(ConvertTo-MsysPath (Resolve-Path $GameDir).Path)"
}
Write-Host "== configure ($config) =="
Write-Host "cmake $($configureArgs -join ' ')"
& $cmake @configureArgs
if ($LASTEXITCODE -ne 0) { Fail "cmake configure failed ($LASTEXITCODE)" }

# --- build -----------------------------------------------------------------
# The platform smoke target is built first and on its own: it only depends on
# platform_nx.c + log.c, so work in progress in the runtime core cannot block
# the platform layer's artifact.
Write-Host "== build (platform smoke target) =="
& $cmake --build (ConvertTo-MsysPath $build) --target zombieinfection_smoke_nro
if ($LASTEXITCODE -ne 0) { Fail "platform smoke build failed ($LASTEXITCODE)" }

Write-Host "== build (all targets) =="
& $cmake --build (ConvertTo-MsysPath $build)
$buildFailed = $LASTEXITCODE -ne 0

# --- report ----------------------------------------------------------------
$artifacts = @()
foreach ($name in @('smoke.nro', 'zombieinfection.nro')) {
    $path = Join-Path $build $name
    if (Test-Path $path) {
        $size = (Get-Item $path).Length
        $artifacts += $path
        Write-Host ("ARTIFACT: {0} ({1} bytes)" -f $path, $size) -ForegroundColor Green
    }
}

if ($buildFailed) {
    if ($artifacts.Count -gt 0) {
        Write-Host "error: build failed ($LASTEXITCODE); the .nro files above are complete, but the" -ForegroundColor Red
        Write-Host "       full runtime did not compile (see the compiler errors above)." -ForegroundColor Red
        Write-Host "       Use -Smoke while the runtime core is still being written." -ForegroundColor Red
    } else {
        Write-Host "error: build failed ($LASTEXITCODE)" -ForegroundColor Red
    }
    exit 1
}
if ($artifacts.Count -eq 0) { Fail "no .nro was produced in $build" }

Write-Host ""
Write-Host "deploy: copy $(($artifacts | Select-Object -Last 1)) to sdmc:/switch/zombieinfection_nx/ and launch it from hbmenu"
