param(
    [string]$GameDir = "L:\DOOM - The Dark Ages"
)

$ErrorActionPreference = "Stop"
$exe = Join-Path $GameDir "DOOMTheDarkAges.exe"
if (-not (Test-Path $exe)) {
    throw "Game executable not found: $exe"
}

# Ensure our Vulkan layer env vars are unset AND disable the implicit layer for this launch
Remove-Item Env:VK_ADD_LAYER_PATH -ErrorAction SilentlyContinue
Remove-Item Env:VK_INSTANCE_LAYERS -ErrorAction SilentlyContinue
Remove-Item Env:AMD_PT_MOD_CONFIG -ErrorAction SilentlyContinue
Remove-Item Env:AMD_PT_MOD_OUT -ErrorAction SilentlyContinue
Remove-Item Env:AMD_PT_MOD_LABEL -ErrorAction SilentlyContinue
Remove-Item Env:AMD_PT_MOD_PASSTHROUGH -ErrorAction SilentlyContinue
Remove-Item Env:AMD_PT_MOD_NODUMP -ErrorAction SilentlyContinue
$env:DISABLE_DOOMTDA_AMD_PT_MOD = "1"

Write-Host "Launching DOOM: The Dark Ages VANILLA (AMD PT Mod Layer NOT loaded)..." -ForegroundColor Yellow
Start-Process -FilePath $exe -WorkingDirectory $GameDir
