param(
    [string]$GameDir = "L:\DOOM - The Dark Ages"
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$bakDir = Join-Path $root "backups\ffx_vk_orig"
$bakRoot = Join-Path $bakDir "root_amd_fidelityfx_vk.dll"
$bakSub  = Join-Path $bakDir "amd-ffx_amd_fidelityfx_vk.dll"

if (Test-Path $bakRoot) {
    Copy-Item $bakRoot (Join-Path $GameDir "amd_fidelityfx_vk.dll") -Force
    Write-Host "Restored original root amd_fidelityfx_vk.dll" -ForegroundColor Green
}
if (Test-Path $bakSub) {
    Copy-Item $bakSub (Join-Path $GameDir "amd-ffx\amd_fidelityfx_vk.dll") -Force
    Write-Host "Restored original amd-ffx\amd_fidelityfx_vk.dll" -ForegroundColor Green
}

foreach ($targetDir in @($GameDir, (Join-Path $GameDir "amd-ffx"))) {
    foreach ($added in @("amd_fidelityfx_framegeneration_vk.dll", "amd_fidelityfx_upscaler_vk.dll")) {
        $p = Join-Path $targetDir $added
        if (Test-Path $p) {
            Remove-Item $p -Force
            Write-Host "Removed added file: $p" -ForegroundColor Cyan
        }
    }
}

Write-Host "Rollback complete: original Vulkan FFX 1.0.1 DLLs restored." -ForegroundColor Green
