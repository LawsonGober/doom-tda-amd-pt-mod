#!/usr/bin/env python3
"""
Objective A/B Benchmark Comparator & Visual Diff Evaluator
for DOOM: The Dark Ages AMD Path Tracing Mod.

Compares two (or more) controlled benchmark runs produced by VK_LAYER_DOOMTDA_AMD_PT:
  - Frametime & FPS distributions (Avg, p50, p95, p99 / 1% low, p99.9 / 0.1% low, jitter)
  - Welch's two-sample t-test + 95% confidence interval + Cohen's d on frametime & GPU RT ms
  - Per-pass GPU RT ms diff table (identifies exact pipelines sped up or regressed)
  - Reference screenshot visual quality check (PSNR, SSIM, MAE, amplified 8x diff heatmap)
  - Environment/config parity checks (GPU, driver, resolution, frame count)
"""

import argparse
import csv
import json
import math
import os
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

import numpy as np
from PIL import Image


def load_run(run_dir: Path) -> dict:
    summary_path = run_dir / "summary.json"
    frames_path = run_dir / "frames.csv"
    passes_path = run_dir / "passes.csv"
    bmp_path = run_dir / "reference.bmp"

    if not summary_path.exists() or not frames_path.exists():
        raise FileNotFoundError(f"Missing summary.json or frames.csv in {run_dir}")

    with open(summary_path, "r", encoding="utf-8") as f:
        summary = json.load(f)

    frames = []
    with open(frames_path, "r", encoding="utf-8", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            frames.append({k: float(v) for k, v in row.items()})

    passes: Dict[Tuple[str, str], dict] = {}
    if passes_path.exists():
        with open(passes_path, "r", encoding="utf-8", newline="") as f:
            reader = csv.DictReader(f)
            for row in reader:
                key = (row["pass_type"], row["pipeline_hash"])
                passes[key] = {
                    "pass_type": row["pass_type"],
                    "pipeline_hash": row["pipeline_hash"],
                    "shader_hashes": row["shader_hashes"],
                    "calls": int(float(row["calls"])),
                    "total_gpu_ms": float(row["total_gpu_ms"]),
                    "avg_ms_per_frame": float(row["avg_ms_per_frame"]),
                    "avg_ms_per_call": float(row["avg_ms_per_call"]),
                    "max_call_ms": float(row["max_call_ms"]),
                    "avg_dim": f"{int(round(float(row['avg_dim_x'])))}x{int(round(float(row['avg_dim_y'])))}x{int(round(float(row['avg_dim_z'])))}",
                }

    return {
        "dir": run_dir,
        "summary": summary,
        "frames": frames,
        "passes": passes,
        "bmp_path": bmp_path if bmp_path.exists() else None,
    }


def welch_test(a: np.ndarray, b: np.ndarray) -> dict:
    """Welch's two-sample t-test (a = baseline, b = candidate).
    Returns delta (b - a), 95% CI, t-stat, approximate two-sided p-value, and Cohen's d.
    """
    n1, n2 = len(a), len(b)
    m1, m2 = float(np.mean(a)), float(np.mean(b))
    v1 = float(np.var(a, ddof=1)) if n1 > 1 else 0.0
    v2 = float(np.var(b, ddof=1)) if n2 > 1 else 0.0
    delta = m2 - m1
    se = math.sqrt(v1 / max(n1, 1) + v2 / max(n2, 1))
    if se <= 1e-12:
        return {"delta": delta, "ci95": 0.0, "t": 0.0, "p_approx": 1.0, "cohen_d": 0.0}

    t_stat = delta / se
    # Normal approximation for p-value (accurate for n >= 30, our default is 300 frames)
    p_approx = math.erfc(abs(t_stat) / math.sqrt(2.0))
    pooled_sd = math.sqrt(((n1 - 1) * v1 + (n2 - 1) * v2) / max(n1 + n2 - 2, 1))
    cohen_d = delta / pooled_sd if pooled_sd > 1e-12 else 0.0
    ci95 = 1.96 * se
    return {
        "delta": delta,
        "ci95": ci95,
        "t": t_stat,
        "p_approx": p_approx,
        "cohen_d": cohen_d,
    }


def compute_visual_diff(base_bmp: Path, cand_bmp: Path, out_diff_png: Optional[Path] = None) -> dict:
    img_a = Image.open(base_bmp).convert("RGB")
    img_b = Image.open(cand_bmp).convert("RGB")

    if img_a.size != img_b.size:
        return {
            "compatible": False,
            "reason": f"Resolution mismatch: baseline {img_a.size} vs candidate {img_b.size}",
        }

    a = np.asarray(img_a, dtype=np.float64)
    b = np.asarray(img_b, dtype=np.float64)
    diff = np.abs(a - b)

    mse = float(np.mean((a - b) ** 2))
    mae = float(np.mean(diff))
    max_err = float(np.max(diff))
    pct_gt2 = float(np.mean(np.max(diff, axis=2) > 2.0) * 100.0)
    psnr = float("inf") if mse < 1e-12 else 10.0 * math.log10((255.0 ** 2) / mse)

    # Windowed SSIM on Rec.709 luminance (fast block-averaged 8x8 tiles in pure NumPy)
    ya = 0.2126 * a[:, :, 0] + 0.7152 * a[:, :, 1] + 0.0722 * a[:, :, 2]
    yb = 0.2126 * b[:, :, 0] + 0.7152 * b[:, :, 1] + 0.0722 * b[:, :, 2]
    h, w = ya.shape
    bh, bw = (h // 8) * 8, (w // 8) * 8
    ya_blk = ya[:bh, :bw].reshape(bh // 8, 8, bw // 8, 8)
    yb_blk = yb[:bh, :bw].reshape(bh // 8, 8, bw // 8, 8)

    mu_a = ya_blk.mean(axis=(1, 3))
    mu_b = yb_blk.mean(axis=(1, 3))
    var_a = ya_blk.var(axis=(1, 3))
    var_b = yb_blk.var(axis=(1, 3))
    cov_ab = ((ya_blk - mu_a[:, None, :, None]) * (yb_blk - mu_b[:, None, :, None])).mean(axis=(1, 3))

    c1 = (0.01 * 255.0) ** 2
    c2 = (0.03 * 255.0) ** 2
    ssim_map = ((2 * mu_a * mu_b + c1) * (2 * cov_ab + c2)) / (
        (mu_a ** 2 + mu_b ** 2 + c1) * (var_a + var_b + c2)
    )
    ssim = float(np.mean(ssim_map))

    diff_saved = None
    if out_diff_png is not None:
        amp = np.clip(diff * 8.0, 0, 255).astype(np.uint8)
        # Side-by-side: [Baseline | Candidate | 8x Amplified Diff] (downscaled if >1920 wide)
        w0, h0 = img_a.size
        scale = 0.5 if w0 > 1280 else 1.0
        tw, th = max(1, int(w0 * scale)), max(1, int(h0 * scale))
        p_a = img_a.resize((tw, th), Image.Resampling.BILINEAR)
        p_b = img_b.resize((tw, th), Image.Resampling.BILINEAR)
        p_d = Image.fromarray(amp, mode="RGB").resize((tw, th), Image.Resampling.BILINEAR)
        canvas = Image.new("RGB", (tw * 3, th))
        canvas.paste(p_a, (0, 0))
        canvas.paste(p_b, (tw, 0))
        canvas.paste(p_d, (tw * 2, 0))
        out_diff_png.parent.mkdir(parents=True, exist_ok=True)
        canvas.save(out_diff_png)
        diff_saved = str(out_diff_png)

    return {
        "compatible": True,
        "resolution": f"{img_a.size[0]}x{img_a.size[1]}",
        "psnr_db": psnr,
        "ssim": ssim,
        "mae": mae,
        "max_channel_err": max_err,
        "pct_pixels_gt2": pct_gt2,
        "diff_image": diff_saved,
    }


def summarize_array(arr: np.ndarray) -> dict:
    return {
        "mean": float(np.mean(arr)),
        "std": float(np.std(arr, ddof=1)) if len(arr) > 1 else 0.0,
        "p50": float(np.percentile(arr, 50)),
        "p95": float(np.percentile(arr, 95)),
        "p99": float(np.percentile(arr, 99)),
        "p99_9": float(np.percentile(arr, 99.9)),
    }


def format_pct(old_val: float, new_val: float, lower_is_better: bool = True) -> str:
    if abs(old_val) < 1e-9:
        return "n/a"
    pct = ((new_val - old_val) / old_val) * 100.0
    sign = "+" if pct >= 0 else ""
    if lower_is_better:
        tag = "FASTER" if pct < -0.5 else ("SLOWER" if pct > 0.5 else "SAME")
    else:
        tag = "FASTER" if pct > 0.5 else ("SLOWER" if pct < -0.5 else "SAME")
    return f"{sign}{pct:.2f}% ({tag})"


def main() -> int:
    parser = argparse.ArgumentParser(description="Objective A/B benchmark comparator for DOOM TDA AMD PT Mod")
    parser.add_argument("baseline", type=Path, help="Baseline benchmark run directory")
    parser.add_argument("candidate", type=Path, help="Candidate benchmark run directory")
    parser.add_argument("--report-out", type=Path, default=None, help="Optional directory to write report.md and visual_diff.png")
    parser.add_argument("--top-passes", type=int, default=15, help="Max RT/compute passes to show in diff table")
    args = parser.parse_args()

    base = load_run(args.baseline)
    cand = load_run(args.candidate)

    bs, cs = base["summary"], cand["summary"]
    warnings: List[str] = []
    if bs.get("gpu_name") != cs.get("gpu_name"):
        warnings.append(f"GPU mismatch: '{bs.get('gpu_name')}' vs '{cs.get('gpu_name')}'")
    if bs.get("driver_version") != cs.get("driver_version"):
        warnings.append(f"Driver mismatch: {bs.get('driver_version')} vs {cs.get('driver_version')}")
    if bs.get("measure_frames") != cs.get("measure_frames"):
        warnings.append(f"Frame count mismatch: {bs.get('measure_frames')} vs {cs.get('measure_frames')}")

    # Arrays
    b_pres = np.array([f["present_ms"] for f in base["frames"]], dtype=np.float64)
    c_pres = np.array([f["present_ms"] for f in cand["frames"]], dtype=np.float64)
    b_rt = np.array([f["gpu_rt_total_ms"] for f in base["frames"]], dtype=np.float64)
    c_rt = np.array([f["gpu_rt_total_ms"] for f in cand["frames"]], dtype=np.float64)
    b_tr = np.array([f["trace_rays_ms"] for f in base["frames"]], dtype=np.float64)
    c_tr = np.array([f["trace_rays_ms"] for f in cand["frames"]], dtype=np.float64)
    b_rq = np.array([f["rayquery_compute_ms"] for f in base["frames"]], dtype=np.float64)
    c_rq = np.array([f["rayquery_compute_ms"] for f in cand["frames"]], dtype=np.float64)
    b_ab = np.array([f["accel_build_ms"] for f in base["frames"]], dtype=np.float64)
    c_ab = np.array([f["accel_build_ms"] for f in cand["frames"]], dtype=np.float64)

    bp_s, cp_s = summarize_array(b_pres), summarize_array(c_pres)
    br_s, cr_s = summarize_array(b_rt), summarize_array(c_rt)

    w_pres = welch_test(b_pres, c_pres)
    w_rt = welch_test(b_rt, c_rt)

    b_fps = 1000.0 / bp_s["mean"] if bp_s["mean"] > 0 else 0.0
    c_fps = 1000.0 / cp_s["mean"] if cp_s["mean"] > 0 else 0.0
    b_1pct = 1000.0 / bp_s["p99"] if bp_s["p99"] > 0 else 0.0
    c_1pct = 1000.0 / cp_s["p99"] if cp_s["p99"] > 0 else 0.0
    b_01pct = 1000.0 / bp_s["p99_9"] if bp_s["p99_9"] > 0 else 0.0
    c_01pct = 1000.0 / cp_s["p99_9"] if cp_s["p99_9"] > 0 else 0.0

    # Visual diff
    vis = None
    if base["bmp_path"] and cand["bmp_path"]:
        diff_png = (args.report_out / "visual_diff.png") if args.report_out else None
        vis = compute_visual_diff(base["bmp_path"], cand["bmp_path"], diff_png)
        if not vis.get("compatible", False):
            warnings.append(vis.get("reason", "Screenshot mismatch"))

    # Per-pass diff
    all_keys = set(base["passes"].keys()) | set(cand["passes"].keys())
    pass_rows = []
    for k in all_keys:
        bp = base["passes"].get(k)
        cp = cand["passes"].get(k)
        b_ms = bp["avg_ms_per_frame"] if bp else 0.0
        c_ms = cp["avg_ms_per_frame"] if cp else 0.0
        sh = (cp or bp)["shader_hashes"]
        dim = (cp or bp)["avg_dim"]
        pass_rows.append({
            "pass_type": k[0],
            "pipeline_hash": k[1],
            "shader_hashes": sh,
            "avg_dim": dim,
            "base_ms": b_ms,
            "cand_ms": c_ms,
            "delta_ms": c_ms - b_ms,
            "max_ms": max(b_ms, c_ms),
        })
    pass_rows.sort(key=lambda r: r["max_ms"], reverse=True)

    # Render report
    lines: List[str] = []
    lines.append("# Objective A/B Benchmark Comparison")
    lines.append("")
    lines.append(f"- **Baseline:** `{bs['run_id']}` (label=`{bs['label']}`, config=`{bs['config_hash']}`, n={len(b_pres)})")
    lines.append(f"- **Candidate:** `{cs['run_id']}` (label=`{cs['label']}`, config=`{cs['config_hash']}`, n={len(c_pres)})")
    lines.append(f"- **GPU:** `{bs.get('gpu_name', 'unknown')}` (driver `{bs.get('driver_version', 0)}`)")
    if warnings:
        lines.append("")
        lines.append("## Warnings")
        for w in warnings:
            lines.append(f"- WARNING: {w}")

    lines.append("")
    lines.append("## Frame & GPU RT Summary")
    lines.append("| Metric | Baseline | Candidate | Delta |")
    lines.append("| :--- | ---: | ---: | :--- |")
    lines.append(f"| **Avg FPS** | {b_fps:.2f} | {c_fps:.2f} | {format_pct(b_fps, c_fps, lower_is_better=False)} |")
    lines.append(f"| **1% Low FPS (p99)** | {b_1pct:.2f} | {c_1pct:.2f} | {format_pct(b_1pct, c_1pct, lower_is_better=False)} |")
    lines.append(f"| **0.1% Low FPS (p99.9)** | {b_01pct:.2f} | {c_01pct:.2f} | {format_pct(b_01pct, c_01pct, lower_is_better=False)} |")
    lines.append(f"| **Avg Present Frametime (ms)** | {bp_s['mean']:.3f} ± {bp_s['std']:.3f} | {cp_s['mean']:.3f} ± {cp_s['std']:.3f} | {w_pres['delta']:+.3f} ± {w_pres['ci95']:.3f} ms ({format_pct(bp_s['mean'], cp_s['mean'])}) |")
    lines.append(f"| **p50 / p95 / p99 (ms)** | {bp_s['p50']:.2f} / {bp_s['p95']:.2f} / {bp_s['p99']:.2f} | {cp_s['p50']:.2f} / {cp_s['p95']:.2f} / {cp_s['p99']:.2f} | p99 {cp_s['p99']-bp_s['p99']:+.3f} ms |")
    lines.append(f"| **GPU RT Total (ms/frame)** | {br_s['mean']:.3f} ± {br_s['std']:.3f} | {cr_s['mean']:.3f} ± {cr_s['std']:.3f} | {w_rt['delta']:+.3f} ± {w_rt['ci95']:.3f} ms ({format_pct(br_s['mean'], cr_s['mean'])}) |")
    lines.append(f"| **- TraceRays (ms/frame)** | {b_tr.mean():.3f} | {c_tr.mean():.3f} | {c_tr.mean()-b_tr.mean():+.3f} ms ({format_pct(b_tr.mean(), c_tr.mean())}) |")
    lines.append(f"| **- RayQuery Compute (ms/frame)** | {b_rq.mean():.3f} | {c_rq.mean():.3f} | {c_rq.mean()-b_rq.mean():+.3f} ms ({format_pct(b_rq.mean(), c_rq.mean())}) |")
    lines.append(f"| **- Accel Build (ms/frame)** | {b_ab.mean():.3f} | {c_ab.mean():.3f} | {c_ab.mean()-b_ab.mean():+.3f} ms ({format_pct(b_ab.mean(), c_ab.mean())}) |")
    lines.append("")
    sig_p = "STATISTICALLY SIGNIFICANT (p < 0.01)" if w_pres["p_approx"] < 0.01 else "NOT significant (p >= 0.01)"
    lines.append(f"**Statistical Significance (Present Frametime):** t = {w_pres['t']:.2f}, p ≈ {w_pres['p_approx']:.3e}, Cohen's d = {w_pres['cohen_d']:.2f} → **{sig_p}**")
    if br_s["mean"] > 0 or cr_s["mean"] > 0:
        sig_rt = "STATISTICALLY SIGNIFICANT (p < 0.01)" if w_rt["p_approx"] < 0.01 else "NOT significant (p >= 0.01)"
        lines.append(f"**Statistical Significance (GPU RT Total):** t = {w_rt['t']:.2f}, p ≈ {w_rt['p_approx']:.3e}, Cohen's d = {w_rt['cohen_d']:.2f} → **{sig_rt}**")

    if vis is not None and vis.get("compatible"):
        lines.append("")
        lines.append("## Visual Fidelity Diff (Static Reference Frame)")
        psnr_str = "INF (bit-exact)" if math.isinf(vis["psnr_db"]) else f"{vis['psnr_db']:.2f} dB"
        lines.append(f"- **Resolution:** {vis['resolution']}")
        lines.append(f"- **PSNR:** {psnr_str}")
        lines.append(f"- **SSIM (luma 8x8):** {vis['ssim']:.5f} *(1.00000 = identical; >0.99 = near-identical)*")
        lines.append(f"- **Mean Abs Error:** {vis['mae']:.3f} / 255 | **Max Error:** {vis['max_channel_err']:.1f} / 255 | **Pixels > 2/255:** {vis['pct_pixels_gt2']:.2f}%")
        if vis.get("diff_image"):
            lines.append(f"- **Visual Diff Heatmap (8x amplified):** `{vis['diff_image']}`")

    if pass_rows:
        lines.append("")
        lines.append(f"## Top {min(args.top_passes, len(pass_rows))} GPU Pass Deltas (ms/frame)")
        lines.append("| Pass Type | Pipeline Hash | Avg Dim | Base ms | Cand ms | Delta ms | Change |")
        lines.append("| :--- | :--- | :--- | ---: | ---: | ---: | :--- |")
        for r in pass_rows[: args.top_passes]:
            lines.append(
                f"| {r['pass_type']} | `{r['pipeline_hash']}` | {r['avg_dim']} | "
                f"{r['base_ms']:.3f} | {r['cand_ms']:.3f} | {r['delta_ms']:+.3f} | "
                f"{format_pct(r['base_ms'], r['cand_ms'])} |"
            )

    report = "\n".join(lines) + "\n"
    print(report)

    if args.report_out is not None:
        args.report_out.mkdir(parents=True, exist_ok=True)
        out_md = args.report_out / "report.md"
        out_md.write_text(report, encoding="utf-8")
        print(f"Saved report to: {out_md}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
