param(
    [string]$GameDir = "L:\DOOM - The Dark Ages",
    [string]$Config = "",
    [string]$Label = "",
    [switch]$Passthrough,
    [switch]$NoDump
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$dist = Join-Path $root "dist"
$dll  = Join-Path $dist "VkLayer_doom_tda_amd_pt.dll"
$json = Join-Path $dist "VkLayer_doom_tda_amd_pt.json"
$exe  = Join-Path $GameDir "DOOMTheDarkAges.exe"

if (-not (Test-Path $dll) -or -not (Test-Path $json)) {
    throw "Layer binaries not found in $dist. Run .\build.ps1 first."
}
if (-not (Test-Path $exe)) {
    throw "Game executable not found: $exe"
}

$cfgPath = if ($Config -ne "") {
    if (Test-Path $Config) { (Resolve-Path $Config).Path } else { Join-Path $root $Config }
} else {
    Join-Path $root "amd_pt_mod.ini"
}
if (-not (Test-Path $cfgPath)) {
    throw "Config file not found: $cfgPath"
}

# Set Vulkan layer loader env vars ONLY for this launched child process (zero system or game folder changes)
$env:VK_ADD_LAYER_PATH = $dist
$env:VK_INSTANCE_LAYERS = "VK_LAYER_DOOMTDA_AMD_PT"
$env:AMD_PT_MOD_CONFIG = $cfgPath
$env:AMD_PT_MOD_OUT    = $root

if ($Label -ne "") {
    $env:AMD_PT_MOD_LABEL = $Label
} else {
    Remove-Item Env:AMD_PT_MOD_LABEL -ErrorAction SilentlyContinue
}
if ($Passthrough) {
    $env:AMD_PT_MOD_PASSTHROUGH = "1"
} else {
    Remove-Item Env:AMD_PT_MOD_PASSTHROUGH -ErrorAction SilentlyContinue
}
if ($NoDump) {
    $env:AMD_PT_MOD_NODUMP = "1"
} else {
    Remove-Item Env:AMD_PT_MOD_NODUMP -ErrorAction SilentlyContinue
}

Write-Host "=====================================================" -ForegroundColor Cyan
Write-Host " Launching DOOM: The Dark Ages with AMD PT Mod Layer " -ForegroundColor Cyan
Write-Host "=====================================================" -ForegroundColor Cyan
Write-Host " Game EXE      : $exe"
Write-Host " Layer Path    : $dist"
Write-Host " Config        : $env:AMD_PT_MOD_CONFIG"
Write-Host " Output Dir    : $env:AMD_PT_MOD_OUT"
if ($Label -ne "") { Write-Host " Label Override: $Label" }
if ($Passthrough)  { Write-Host " Mode          : PASSTHROUGH (zero instrumentation)" -ForegroundColor Yellow }
Write-Host ""
Write-Host " Hotkeys in-game:" -ForegroundColor Green
Write-Host "   F10 = Start controlled benchmark run (60 warmup + 300 measured frames + screenshot)"
Write-Host "   F9  = Flush shader & RT pipeline dump tables immediately"
Write-Host ""
Write-Host " Zero files in '$GameDir' were modified." -ForegroundColor DarkGray

Start-Process -FilePath $exe -WorkingDirectory $GameDir
