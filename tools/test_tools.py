#!/usr/bin/env python3
"""Self-test for compare_bench.py and analyze_dumps.py using synthetic controlled runs."""

import csv
import json
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
from PIL import Image


def make_synthetic_spv(path: Path) -> None:
    # Minimal valid SPIR-V header + OpCapability RayQueryKHR (4471) + OpRayQueryProceedKHR (4477) + OpIgnoreIntersectionKHR (4448)
    words = [
        0x07230203, 0x00010500, 0, 10, 0,
        (2 << 16) | 17, 4471,              # OpCapability RayQueryKHR
        (6 << 16) | 16, 1, 17, 8, 8, 1,    # OpExecutionMode %1 LocalSize 8 8 1
        (3 << 16) | 4477, 2, 3,            # OpRayQueryProceedKHR
        (1 << 16) | 4448,                  # OpIgnoreIntersectionKHR
    ]
    path.write_bytes(struct.pack(f"<{len(words)}I", *words))


def make_run(run_dir: Path, label: str, base_ms: float, rt_ms: float, img_delta: int) -> None:
    run_dir.mkdir(parents=True, exist_ok=True)
    rng = np.random.default_rng(42)
    n = 300
    pres = base_ms + rng.normal(0.0, 0.35, size=n)
    rt = rt_ms + rng.normal(0.0, 0.15, size=n)

    with open(run_dir / "frames.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow([
            "frame_idx", "present_ms", "gpu_rt_total_ms", "trace_rays_ms",
            "rayquery_compute_ms", "other_compute_ms", "accel_build_ms",
            "trace_rays_calls", "rayquery_calls", "other_compute_calls",
            "accel_builds", "tlas_instances",
        ])
        for i in range(n):
            w.writerow([i, f"{pres[i]:.4f}", f"{rt[i]:.4f}", f"{rt[i]*0.7:.4f}",
                        f"{rt[i]*0.2:.4f}", "1.2000", f"{rt[i]*0.1:.4f}", 2, 4, 10, 1, 4200])

    with open(run_dir / "passes.csv", "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow([
            "pass_type", "pipeline_hash", "shader_hashes", "calls", "total_gpu_ms",
            "avg_ms_per_frame", "avg_ms_per_call", "max_call_ms", "avg_dim_x", "avg_dim_y", "avg_dim_z",
        ])
        w.writerow(["TRACE_RAYS", "aaaa000000000001", "rgen:1111;rahit:2222", n, f"{rt.mean()*0.7*n:.4f}",
                    f"{rt.mean()*0.7:.4f}", f"{rt.mean()*0.7:.4f}", f"{rt.max()*0.7:.4f}", 2560, 1440, 1])
        w.writerow(["RAYQUERY_COMPUTE", "bbbb000000000002", "comp_rq:2222", n, f"{rt.mean()*0.2*n:.4f}",
                    f"{rt.mean()*0.2:.4f}", f"{rt.mean()*0.2:.4f}", f"{rt.max()*0.2:.4f}", 160, 90, 1])

    summary = {
        "run_id": run_dir.name,
        "label": label,
        "gpu_name": "AMD Radeon RX 9070 XT",
        "driver_version": 8389032,
        "api_version": 4211055,
        "timestamp_period_ns": 10.0,
        "config_hash": "0000000000000001" if label == "baseline" else "0000000000000002",
        "passthrough_mode": False,
        "warmup_frames": 60,
        "measure_frames": n,
        "avg_fps": 1000.0 / float(pres.mean()),
        "avg_present_ms": float(pres.mean()),
        "p50_ms": float(np.percentile(pres, 50)),
        "p95_ms": float(np.percentile(pres, 95)),
        "p99_ms": float(np.percentile(pres, 99)),
        "fps_1pct_low": 1000.0 / float(np.percentile(pres, 99)),
        "fps_0_1pct_low": 1000.0 / float(np.percentile(pres, 99.9)),
        "avg_gpu_rt_total_ms": float(rt.mean()),
        "avg_trace_rays_ms": float(rt.mean() * 0.7),
        "avg_rayquery_compute_ms": float(rt.mean() * 0.2),
        "avg_other_compute_ms": 1.2,
        "avg_accel_build_ms": float(rt.mean() * 0.1),
        "avg_tlas_instances": 4200.0,
        "config_ini": "",
    }
    (run_dir / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")

    # Reference BMP
    arr = np.full((128, 128, 3), 100, dtype=np.uint8)
    arr[32:96, 32:96] = np.clip(180 + img_delta, 0, 255)
    Image.fromarray(arr, mode="RGB").save(run_dir / "reference.bmp")


def main() -> int:
    root = Path(__file__).resolve().parent.parent
    py = sys.executable

    with tempfile.TemporaryDirectory() as tmp:
        td = Path(tmp)
        bdir = td / "benchmarks" / "20261221_000001_baseline"
        cdir = td / "benchmarks" / "20261221_000002_wave32"
        rep = td / "report"
        make_run(bdir, "baseline", base_ms=20.0, rt_ms=11.0, img_delta=0)
        make_run(cdir, "wave32", base_ms=16.0, rt_ms=7.5, img_delta=2)

        spv_dir = td / "dumps" / "shaders"
        spv_dir.mkdir(parents=True, exist_ok=True)
        make_synthetic_spv(spv_dir / "comp_rq_2222.spv")
        with open(td / "dumps" / "shaders_index.csv", "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["hash", "stage", "size_bytes", "entry_point", "is_rt", "cap_ray_query",
                        "cap_ray_tracing", "cap_ser", "cap_omm", "op_trace_ray",
                        "op_ray_query_proceed", "op_ignore_hit", "op_terminate_ray",
                        "op_reorder", "dumped_file"])
            w.writerow(["2222", "comp_rq", 64, "main", 1, 1, 0, 0, 0, 0, 1, 1, 0, 0, "shaders/comp_rq_2222.spv"])

        r1 = subprocess.run(
            [py, str(root / "tools" / "compare_bench.py"), str(bdir), str(cdir), "--report-out", str(rep)],
            check=True, capture_output=True, text=True,
        )
        assert "STATISTICALLY SIGNIFICANT" in r1.stdout, r1.stdout
        assert "SSIM" in r1.stdout, r1.stdout
        assert (rep / "report.md").exists()
        assert (rep / "visual_diff.png").exists()

        r2 = subprocess.run(
            [py, str(root / "tools" / "analyze_dumps.py"), "--root", str(td), "--bench", str(bdir)],
            check=True, capture_output=True, text=True,
        )
        assert "OMM-less!" in r2.stdout, r2.stdout
        assert "WG=8x8x1(64)" in r2.stdout, r2.stdout

    print("ALL EVALUATION TOOL SELF-TESTS PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
