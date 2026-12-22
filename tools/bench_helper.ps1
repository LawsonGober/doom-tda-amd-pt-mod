param(
    [Parameter(Position = 0)]
    [ValidateSet("list", "compare", "analyze")]
    [string]$Action = "list",

    [Parameter(Position = 1)]
    [string]$Arg1 = "",

    [Parameter(Position = 2)]
    [string]$Arg2 = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$py   = Join-Path $root ".venv\Scripts\python.exe"
$benchRoot = Join-Path $root "benchmarks"

switch ($Action) {
    "list" {
        if (-not (Test-Path $benchRoot)) {
            Write-Host "No benchmarks recorded yet. Launch with .\launch_with_mod.ps1 and press F10 in-game." -ForegroundColor Yellow
            exit 0
        }
        $runs = Get-ChildItem -Directory $benchRoot | Sort-Object Name
        if ($runs.Count -eq 0) {
            Write-Host "No benchmarks recorded yet." -ForegroundColor Yellow
            exit 0
        }
        $rows = foreach ($r in $runs) {
            $sj = Join-Path $r.FullName "summary.json"
            if (Test-Path $sj) {
                $d = Get-Content $sj -Raw | ConvertFrom-Json
                [PSCustomObject]@{
                    RunId      = $r.Name
                    Label      = $d.label
                    AvgFPS     = [math]::Round($d.avg_fps, 2)
                    Low1PctFPS = [math]::Round($d.fps_1pct_low, 2)
                    AvgMs      = [math]::Round($d.avg_present_ms, 2)
                    GpuRtMs    = [math]::Round($d.avg_gpu_rt_total_ms, 2)
                    TraceMs    = [math]::Round($d.avg_trace_rays_ms, 2)
                    RQMs       = [math]::Round($d.avg_rayquery_compute_ms, 2)
                    TLASInst   = [math]::Round($d.avg_tlas_instances, 0)
                    CfgHash    = $d.config_hash
                }
            }
        }
        $rows | Format-Table -AutoSize
    }

    "compare" {
        if ($Arg1 -eq "" -or $Arg2 -eq "") {
            throw "Usage: .\tools\bench_helper.ps1 compare <baseline_run_id_or_path> <candidate_run_id_or_path>"
        }
        $p1 = if (Test-Path $Arg1) { $Arg1 } else { Join-Path $benchRoot $Arg1 }
        $p2 = if (Test-Path $Arg2) { $Arg2 } else { Join-Path $benchRoot $Arg2 }
        $repDir = Join-Path $root ("benchmarks\_reports\" + (Split-Path -Leaf $p1) + "_vs_" + (Split-Path -Leaf $p2))
        & $py (Join-Path $root "tools\compare_bench.py") $p1 $p2 --report-out $repDir
    }

    "analyze" {
        $cmdArgs = @((Join-Path $root "tools\analyze_dumps.py"), "--root", $root)
        if ($Arg1 -ne "") {
            $p1 = if (Test-Path $Arg1) { $Arg1 } else { Join-Path $benchRoot $Arg1 }
            $cmdArgs += @("--bench", $p1)
        }
        & $py @cmdArgs
    }
}
