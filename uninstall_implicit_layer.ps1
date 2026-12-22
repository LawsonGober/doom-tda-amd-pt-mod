$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$json = Join-Path $root "dist\VkLayer_doom_tda_amd_pt.json"
$regPath = "HKCU:\SOFTWARE\Khronos\Vulkan\ImplicitLayers"

if (Test-Path $regPath) {
    $existing = Get-ItemProperty -Path $regPath -Name $json -ErrorAction SilentlyContinue
    if ($null -ne $existing) {
        Remove-ItemProperty -Path $regPath -Name $json -Force
        Write-Host "Removed implicit layer registration: $json" -ForegroundColor Green
    } else {
        Write-Host "Implicit layer was not registered." -ForegroundColor Yellow
    }
} else {
    Write-Host "Implicit layer registry key not found (nothing to remove)." -ForegroundColor Yellow
}

Write-Host "Rollback complete. Launching DOOMTheDarkAges.exe directly is now 100% vanilla." -ForegroundColor Cyan
