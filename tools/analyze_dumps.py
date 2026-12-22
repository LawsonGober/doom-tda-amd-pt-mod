#!/usr/bin/env python3
"""
SPIR-V & RT Pipeline Bottleneck Analyzer for DOOM: The Dark Ages.

Joins dumps/shaders_index.csv, dumps/rt_pipelines.csv, and a benchmark run's passes.csv,
and inspects dumped .spv binaries in pure Python to identify AMD RDNA 4 optimization targets:
  - Expensive AnyHit / OpIgnoreIntersectionKHR shaders (foliage/alpha-test without OMM)
  - Heavy TraceRay / RayQueryProceed loops & SER (OpReorderThread*) usage
  - Subgroup / Wave size sensitivity (OpGroupNonUniform* / Ballot)
  - High-cost compute passes (SHaRC / NRD / RayQuery GI)
"""

import argparse
import csv
import struct
import sys
from collections import Counter
from pathlib import Path
from typing import Dict, List, Optional

SPIRV_MAGIC = 0x07230203

# Key SPIR-V opcodes relevant to AMD RDNA 4 ray tracing analysis
INTERESTING_OPCODES = {
    15: "OpEntryPoint",
    16: "OpExecutionMode",
    17: "OpCapability",
    87: "OpImageSampleImplicitLod",
    88: "OpImageSampleExplicitLod",
    95: "OpImageFetch",
    247: "OpLoopMerge",
    4445: "OpTraceRayKHR",
    4448: "OpIgnoreIntersectionKHR",
    4449: "OpTerminateRayKHR",
    4472: "OpRayQueryInitializeKHR",
    4477: "OpRayQueryProceedKHR",
    4473: "OpRayQueryTerminateKHR",
    4474: "OpRayQueryGenerateIntersectionKHR",
    4475: "OpRayQueryConfirmIntersectionKHR",
    5279: "OpReorderThreadWithHitObjectNV",
    5280: "OpReorderThreadWithHintNV",
    5287: "OpReorderThreadWithHitObjectEXT",
}


def inspect_spv_file(spv_path: Path) -> dict:
    data = spv_path.read_bytes()
    if len(data) < 20 or len(data) % 4 != 0:
        return {"valid": False}
    words = struct.unpack(f"<{len(data)//4}I", data)
    if words[0] != SPIRV_MAGIC:
        return {"valid": False}

    counts = Counter()
    local_size = None
    pos = 5
    n = len(words)
    while pos < n:
        hdr = words[pos]
        op = hdr & 0xFFFF
        cnt = hdr >> 16
        if cnt == 0 or pos + cnt > n:
            break
        if op in INTERESTING_OPCODES:
            counts[INTERESTING_OPCODES[op]] += 1
        if op == 16 and cnt >= 6 and words[pos + 2] == 17:  # ExecutionMode LocalSize=17
            local_size = (words[pos + 3], words[pos + 4], words[pos + 5])
        pos += cnt

    return {
        "valid": True,
        "words": n,
        "local_size": local_size,
        "counts": dict(counts),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Analyze dumped DOOM TDA shaders and benchmark RT passes")
    parser.add_argument("--root", type=Path, default=Path("."), help="Mod workspace root directory")
    parser.add_argument("--bench", type=Path, default=None, help="Benchmark run directory (uses latest if omitted)")
    parser.add_argument("--top", type=int, default=20, help="Top N passes to analyze")
    args = parser.parse_args()

    dumps_dir = args.root / "dumps"
    shaders_csv = dumps_dir / "shaders_index.csv"
    bench_dir = args.bench

    if bench_dir is None:
        benches = sorted((args.root / "benchmarks").glob("*")) if (args.root / "benchmarks").exists() else []
        benches = [b for b in benches if b.is_dir() and (b / "passes.csv").exists()]
        if benches:
            bench_dir = benches[-1]

    shaders_by_hash: Dict[str, dict] = {}
    if shaders_csv.exists():
        with open(shaders_csv, "r", encoding="utf-8", newline="") as f:
            for row in csv.DictReader(f):
                shaders_by_hash[row["hash"]] = row

    print("=== Shader Inventory Summary ===")
    stage_counts = Counter(r["stage"] for r in shaders_by_hash.values())
    rt_count = sum(1 for r in shaders_by_hash.values() if r.get("is_rt") == "1")
    ser_count = sum(1 for r in shaders_by_hash.values() if r.get("cap_ser") == "1" or int(r.get("op_reorder", 0)) > 0)
    anyhit_count = sum(1 for r in shaders_by_hash.values() if r.get("stage") == "rahit" or int(r.get("op_ignore_hit", 0)) > 0)
    print(f"Total unique shaders seen : {len(shaders_by_hash)}")
    print(f"RT / RayQuery shaders     : {rt_count}")
    print(f"AnyHit / IgnoreHit shaders: {anyhit_count}")
    print(f"SER (Reorder) shaders     : {ser_count}")
    print(f"Stage breakdown           : {dict(stage_counts)}")
    print()

    if bench_dir is None or not (bench_dir / "passes.csv").exists():
        print("No benchmark passes.csv found yet. Run a benchmark (F10 in-game) first.")
        return 0

    print(f"=== Top GPU Passes from {bench_dir.name} ===")
    passes: List[dict] = []
    with open(bench_dir / "passes.csv", "r", encoding="utf-8", newline="") as f:
        for row in csv.DictReader(f):
            row["avg_ms_per_frame"] = float(row["avg_ms_per_frame"])
            row["avg_ms_per_call"] = float(row["avg_ms_per_call"])
            row["calls"] = int(float(row["calls"]))
            passes.append(row)

    passes.sort(key=lambda r: r["avg_ms_per_frame"], reverse=True)
    total_ms = sum(r["avg_ms_per_frame"] for r in passes)
    print(f"Total timed pass GPU ms/frame: {total_ms:.3f} ms\n")

    print(f"{'#':>2}  {'PassType':<17} {'ms/frm':>7} {'Share':>6} {'Calls':>6} {'Dim':<17} {'PipelineHash':<18} {'AMD Signals'}")
    print("-" * 110)

    for idx, r in enumerate(passes[: args.top], start=1):
        share = (r["avg_ms_per_frame"] / total_ms * 100.0) if total_ms > 0 else 0.0
        dim = f"{int(round(float(r['avg_dim_x'])))}x{int(round(float(r['avg_dim_y'])))}x{int(round(float(r['avg_dim_z'])))}"
        signals = []

        for tok in r["shader_hashes"].split(";"):
            if ":" not in tok:
                continue
            stage, shash = tok.split(":", 1)
            srow = shaders_by_hash.get(shash)
            if not srow:
                continue
            spv_rel = srow.get("dumped_file", "")
            if spv_rel and (dumps_dir / spv_rel).exists():
                spv_info = inspect_spv_file(dumps_dir / spv_rel)
                c = spv_info.get("counts", {})
                ls = spv_info.get("local_size")
                if ls:
                    threads = ls[0] * ls[1] * ls[2]
                    signals.append(f"WG={ls[0]}x{ls[1]}x{ls[2]}({threads})")
                if c.get("OpTraceRayKHR", 0):
                    signals.append(f"TraceRay={c['OpTraceRayKHR']}")
                if c.get("OpRayQueryProceedKHR", 0):
                    signals.append(f"RQProceed={c['OpRayQueryProceedKHR']}")
                if c.get("OpIgnoreIntersectionKHR", 0):
                    signals.append(f"IgnoreHit={c['OpIgnoreIntersectionKHR']}(OMM-less!)")
                if c.get("OpReorderThreadWithHitObjectNV", 0) or c.get("OpReorderThreadWithHintNV", 0) or c.get("OpReorderThreadWithHitObjectEXT", 0):
                    signals.append("SER-present")
                tex_ops = c.get("OpImageSampleExplicitLod", 0) + c.get("OpImageSampleImplicitLod", 0) + c.get("OpImageFetch", 0)
                if tex_ops >= 8:
                    signals.append(f"TexOps={tex_ops}")

        sig_str = ", ".join(dict.fromkeys(signals)) if signals else "-"
        print(f"{idx:>2}  {r['pass_type']:<17} {r['avg_ms_per_frame']:>7.3f} {share:>5.1f}% {r['calls']:>6} {dim:<17} {r['pipeline_hash']:<18} {sig_str}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
