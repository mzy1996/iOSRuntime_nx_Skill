# tools/build_swgl_test.ps1
# Build (and by default run) the standalone host test for the software GLES1
# renderer. Produces work/swgl_test.exe, work/swgl_cube.ppm, work/swgl_fbo.ppm.
#
#   pwsh -File tools/build_swgl_test.ps1            # build + run
#   pwsh -File tools/build_swgl_test.ps1 -NoRun     # build only
#   pwsh -File tools/build_swgl_test.ps1 -Clean     # remove outputs first

param(
    [switch]$NoRun,
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
$gcc = "C:\devkitPro\msys2\mingw64\bin\gcc.exe"
if (Test-Path $gcc) {
    # cc1.exe needs the mingw64 runtime DLLs on PATH; find them even when the
    # caller is a plain PowerShell without an MSYS2 environment.
    $env:PATH = "C:\devkitPro\msys2\mingw64\bin;" + $env:PATH
} else {
    $gcc = "gcc"
}
$include = Join-Path $root "iosruntime\include"
$work = Join-Path $root "work"
$exe = Join-Path $work "swgl_test.exe"

if ($Clean) {
    Remove-Item -Force -ErrorAction SilentlyContinue $exe
    Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $work "swgl_cube.ppm")
    Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $work "swgl_fbo.ppm")
    Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $work "swgl_test.ppm")
}

New-Item -ItemType Directory -Force -Path $work | Out-Null

$sources = @(
    (Join-Path $root "iosruntime\src\mem.c"),
    (Join-Path $root "iosruntime\src\swgl_state.c"),
    (Join-Path $root "iosruntime\src\swgl_texture.c"),
    (Join-Path $root "iosruntime\src\pvrtc.c"),
    (Join-Path $root "iosruntime\src\swgl_raster.c"),
    (Join-Path $root "iosruntime\src\swgl_present.c"),
    (Join-Path $root "iosruntime\src\swgl_imports.c"),
    (Join-Path $root "tools\swgl_test.c")
)

$gccArgs = @(
    "-std=c11", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
    "-Wno-missing-field-initializers", "-Wno-format",
    "-I", $include,
    "-o", $exe
) + $sources + @("-lm")

Write-Host "gcc $($gccArgs -join ' ')"
& $gcc @gccArgs
if ($LASTEXITCODE -ne 0) {
    Write-Error "build failed (exit $LASTEXITCODE)"
    exit $LASTEXITCODE
}
Write-Host "built $exe"

if (-not $NoRun) {
    Push-Location $root
    try {
        & $exe
        $code = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    if ($code -ne 0) {
        Write-Error "test failed (exit $code)"
        exit $code
    }
}
