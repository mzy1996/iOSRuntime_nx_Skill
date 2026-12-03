# Direct host build (no CMake): compiles the runtime + game glue with the
# Windows mingw-w64 gcc from devkitPro. Used for fast bring-up iterations.
param(
    [switch]$Clean,
    [string]$OutDir = "build_host_dev",
    [string[]]$Exclude = @()
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $root) { $root = (Get-Location).Path }
Set-Location $root
$gcc = "C:\devkitPro\msys2\usr\bin\gcc.exe"
if (-not (Test-Path $gcc)) { throw "msys gcc not found at $gcc" }
$env:PATH = "C:\devkitPro\msys2\usr\bin;" + $env:PATH
if ($Clean -and (Test-Path $OutDir)) { Remove-Item -Recurse -Force $OutDir }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$srcs = @()
$srcs += Get-ChildItem "iosruntime\src\*.c" | Where-Object { $_.Name -notlike "platform_nx.c" -and $_.Name -notlike "platform_host.c" -and ($Exclude -notcontains $_.Name) } | ForEach-Object { $_.FullName }
$srcs += Get-ChildItem "game\zombieinfection\*.c" | Where-Object { $_.Name -like "main_host.c" -or $_.Name -notlike "main_*.c" } | ForEach-Object { $_.FullName }

$args = @(
    "-std=gnu11", "-O2", "-g", "-no-pie", "-fno-pie", "-Wall", "-Wextra", "-Wno-unused-parameter",
    "-I", "iosruntime/include", "-I", "iosruntime/src",
    "-o", "$OutDir\zombie.exe"
) + $srcs + @("-lm")
Write-Host "[dev] compiling $($srcs.Count) sources -> $OutDir\zombie.exe"
& $gcc @args
if ($LASTEXITCODE -ne 0) { throw "compile failed ($LASTEXITCODE)" }
Write-Host "[dev] OK: $root\$OutDir\zombie.exe"
