param(
    [string]$GameDir = "L:\DOOM - The Dark Ages"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$bakDir = Join-Path $root "backups\ffx_vk_orig"
$srcDir = Join-Path $GameDir "OptiScaler"

$loaderSrc = Join-Path $srcDir "amd_fidelityfx_loader_vk.dll"
$fgSrc     = Join-Path $srcDir "amd_fidelityfx_framegeneration_vk.dll"
$upSrc     = Join-Path $srcDir "amd_fidelityfx_upscaler_vk.dll"

foreach ($f in @($loaderSrc, $fgSrc, $upSrc)) {
    if (-not (Test-Path $f)) { throw "Required FSR 4 Vulkan binary not found: $f" }
}

New-Item -ItemType Directory -Force -Path $bakDir | Out-Null

# 1. Back up original files ONCE (never overwrite pristine backup)
$origRoot = Join-Path $GameDir "amd_fidelityfx_vk.dll"
$origSub  = Join-Path $GameDir "amd-ffx\amd_fidelityfx_vk.dll"
$bakRoot  = Join-Path $bakDir "root_amd_fidelityfx_vk.dll"
$bakSub   = Join-Path $bakDir "amd-ffx_amd_fidelityfx_vk.dll"

if ((Test-Path $origRoot) -and -not (Test-Path $bakRoot)) {
    Copy-Item $origRoot $bakRoot -Force
    Write-Host "Backed up original root amd_fidelityfx_vk.dll -> $bakRoot" -ForegroundColor Cyan
}
if ((Test-Path $origSub) -and -not (Test-Path $bakSub)) {
    Copy-Item $origSub $bakSub -Force
    Write-Host "Backed up original amd-ffx\amd_fidelityfx_vk.dll -> $bakSub" -ForegroundColor Cyan
}

# 2. Install modular Vulkan FSR 4.0.2 FG + 4.1.2 Upscaler loader in root and amd-ffx\
foreach ($targetDir in @($GameDir, (Join-Path $GameDir "amd-ffx"))) {
    if (Test-Path $targetDir) {
        Copy-Item $loaderSrc (Join-Path $targetDir "amd_fidelityfx_vk.dll") -Force
        Copy-Item $fgSrc     (Join-Path $targetDir "amd_fidelityfx_framegeneration_vk.dll") -Force
        Copy-Item $upSrc     (Join-Path $targetDir "amd_fidelityfx_upscaler_vk.dll") -Force
        Write-Host "Installed modular Vulkan FFX 1.0.2 + FSR FG 4.0.2 + Upscaler 4.1.2 in: $targetDir" -ForegroundColor Green
    }
}

Write-Host ""
Write-Host "Installed! Launch DOOMTheDarkAges.exe and enable FSR Frame Generation in-game." -ForegroundColor Green
Write-Host "To roll back 100% to the original DLLs at any time, run: .\restore_ffx_vk.ps1" -ForegroundColor Yellow
