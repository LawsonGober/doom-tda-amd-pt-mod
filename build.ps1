param(
    [switch]$Clean
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$tc = Join-Path $root ".toolchain"

$cmake   = Join-Path $tc "cmake\cmake-4.5.2-windows-x86_64\bin\cmake.exe"
$ninja   = Join-Path $tc "ninja\ninja.exe"
$llvmBin = Join-Path $tc "llvm-mingw\llvm-mingw-20261215-ucrt-x86_64\bin"
$clangpp = Join-Path $llvmBin "clang++.exe"
$objdump = Join-Path $llvmBin "llvm-objdump.exe"
$buildDir = Join-Path $root "build"

if ($Clean -and (Test-Path $buildDir)) {
    Remove-Item -Recurse -Force $buildDir
}

$env:PATH = "$llvmBin;$(Split-Path $ninja);$env:PATH"

Write-Host "=== Configuring CMake (Ninja + Clang UCRT) ===" -ForegroundColor Cyan
& $cmake -S $root -B $buildDir -G Ninja `
    "-DCMAKE_CXX_COMPILER=$clangpp" `
    "-DCMAKE_MAKE_PROGRAM=$ninja" `
    "-DCMAKE_BUILD_TYPE=Release"
if ($LASTEXITCODE -ne 0) { throw "CMake configure failed" }

Write-Host "=== Building VkLayer_doom_tda_amd_pt.dll ===" -ForegroundColor Cyan
& $cmake --build $buildDir --parallel
if ($LASTEXITCODE -ne 0) { throw "Build failed" }

$dll = Join-Path $root "dist\VkLayer_doom_tda_amd_pt.dll"
if (-not (Test-Path $dll)) { throw "Expected DLL not found: $dll" }

Write-Host "=== Verifying DLL Exports ===" -ForegroundColor Cyan
& $objdump -p $dll | Select-String -Pattern "vkNegotiateLoaderLayerInterfaceVersion|vkGetInstanceProcAddr|vkGetDeviceProcAddr|DLL Name:"

Write-Host "=== Build Complete: $dll ===" -ForegroundColor Green
