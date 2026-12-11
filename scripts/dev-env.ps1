# Sets up Zwirl's C++20 build environment (WinLibs, CMake, Ninja, vcpkg) for the current PowerShell session.
$ErrorActionPreference = "Stop"

$env:VCPKG_ROOT = "C:\Users\Amaan\vcpkg"
$winlibsBin = "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin"
$ninjaDir = "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Ninja-build.Ninja_Microsoft.Winget.Source_8wekyb3d8bbwe"
$cliDir = Join-Path $PSScriptRoot "..\build\mingw\src\cli"

$env:PATH = "$cliDir;$winlibsBin;$ninjaDir;C:\Program Files\CMake\bin;$env:PATH"

Write-Host "Zwirl dev environment configured:" -ForegroundColor Green
Write-Host "  VCPKG_ROOT = $env:VCPKG_ROOT"
Write-Host "  zwirl      = $cliDir\zwirl.exe"
