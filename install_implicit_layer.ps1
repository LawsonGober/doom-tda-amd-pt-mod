$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$json = Join-Path $root "dist\VkLayer_doom_tda_amd_pt.json"
$dll  = Join-Path $root "dist\VkLayer_doom_tda_amd_pt.dll"

if (-not (Test-Path $json) -or -not (Test-Path $dll)) {
    throw "Layer binaries not found in dist\. Run .\build.ps1 first."
}

$regPath = "HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers"
if (-not (Test-Path $regPath)) {
    New-Item -Path $regPath -Force | Out-Null
}

# DWORD 0 = enabled in Khronos Vulkan Loader ImplicitLayers spec
New-ItemProperty -Path $regPath -Name $json -Value 0 -PropertyType DWord -Force | Out-Null

Write-Host "=================================================================" -ForegroundColor Green
Write-Host " Installed DOOM TDA AMD PT Mod as User-Scope Implicit Vulkan Layer" -ForegroundColor Green
Write-Host "=================================================================" -ForegroundColor Green
Write-Host " Registry Key  : $regPath"
Write-Host " Manifest      : $json"
Write-Host " Active Config : $(Join-Path $root 'amd_pt_mod.ini') (FINAL Quality)"
Write-Host " Target Process: DOOMTheDarkAges.exe ONLY (all other Vulkan apps bypass with 0% overhead)"
Write-Host " Game Folder   : ZERO files modified in L:\DOOM - The Dark Ages"
Write-Host ""
Write-Host " You can now launch DOOMTheDarkAges.exe directly and the mod will run automatically." -ForegroundColor Cyan
Write-Host " To roll back completely at any time, run: .\uninstall_implicit_layer.ps1" -ForegroundColor Yellow
