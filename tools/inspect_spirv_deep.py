#!/usr/bin/env python3
"""Deep SPIR-V inspector for dumped DOOM TDA path tracing shaders."""

import struct
from collections import Counter
from pathlib import Path

dumps = Path("dumps/shaders")


def decode_str(words):
    b = b"".join(struct.pack("<I", w) for w in words)
    return b.split(b"\x00", 1)[0].decode("utf-8", errors="replace")


def analyze_spv(p: Path):
    data = p.read_bytes()
    words = struct.unpack(f"<{len(data)//4}I", data)
    pos = 5
    n = len(words)
    names = {}
    constants = {}
    spec_consts = {}
    extensions = []
    trace_rays = []
    rq_inits = []
    exec_modes = []
    ops = Counter()
    while pos < n:
        hdr = words[pos]
        op = hdr & 0xFFFF
        cnt = hdr >> 16
        if cnt == 0 or pos + cnt > n:
            break
        ops[op] += 1
        if op == 10 and cnt >= 2:  # OpExtension
            extensions.append(decode_str(words[pos + 1 : pos + cnt]))
        elif op == 5 and cnt >= 3:  # OpName
            names[words[pos + 1]] = decode_str(words[pos + 2 : pos + cnt])
        elif op == 16 and cnt >= 3:  # OpExecutionMode
            exec_modes.append((words[pos + 2], words[pos + 3 : pos + cnt]))
        elif op == 43 and cnt == 4:  # OpConstant (32-bit)
            constants[words[pos + 2]] = words[pos + 3]
        elif op == 50 and cnt == 4:  # OpSpecConstant
            spec_consts[words[pos + 2]] = words[pos + 3]
        elif op == 4445 and cnt >= 12:  # OpTraceRayKHR
            rf_id = words[pos + 2]
            cm_id = words[pos + 3]
            sbt_off = words[pos + 4]
            sbt_str = words[pos + 5]
            miss_id = words[pos + 6]
            tmax_id = words[pos + 10]
            trace_rays.append({
                "ray_flags": constants.get(rf_id, f"dyn%{rf_id}"),
                "cull_mask": constants.get(cm_id, f"dyn%{cm_id}"),
                "sbt_off": constants.get(sbt_off, f"dyn%{sbt_off}"),
                "sbt_stride": constants.get(sbt_str, f"dyn%{sbt_str}"),
                "miss_idx": constants.get(miss_id, f"dyn%{miss_id}"),
                "tmax": constants.get(tmax_id, f"dyn%{tmax_id}"),
            })
        elif op == 4472 and cnt >= 9:  # OpRayQueryInitializeKHR
            rf_id = words[pos + 3]
            cm_id = words[pos + 4]
            tmax_id = words[pos + 8]
            rq_inits.append({
                "ray_flags": constants.get(rf_id, f"dyn%{rf_id}"),
                "cull_mask": constants.get(cm_id, f"dyn%{cm_id}"),
                "tmax": constants.get(tmax_id, f"dyn%{tmax_id}"),
            })
        pos += cnt
    return {
        "name": p.name,
        "size": len(data),
        "names_count": len(names),
        "sample_names": list(names.values())[:6],
        "extensions": extensions,
        "exec_modes": exec_modes,
        "trace_rays": trace_rays,
        "rq_inits": rq_inits,
        "spec_consts": len(spec_consts),
        "ignore_hit": ops[4448],
        "terminate_ray": ops[4449],
        "rq_proceed": ops[4477],
        "rq_confirm": ops[4475],
    }


print("=== RGEN SHADERS ===")
for p in sorted(dumps.glob("rgen_*.spv"), key=lambda x: x.stat().st_size, reverse=True):
    r = analyze_spv(p)
    print(f"{r['name']} ({r['size']//1024}KB) names={r['names_count']} spec={r['spec_consts']} ext={r['extensions']}")
    for i, tr in enumerate(r["trace_rays"]):
        rf = f"0x{tr['ray_flags']:x}" if isinstance(tr["ray_flags"], int) else tr["ray_flags"]
        cm = f"0x{tr['cull_mask']:x}" if isinstance(tr["cull_mask"], int) else tr["cull_mask"]
        print(f"   TraceRay[{i}]: flags={rf} mask={cm} sbtOff={tr['sbt_off']} stride={tr['sbt_stride']} miss={tr['miss_idx']} tmax={tr['tmax']}")

print("\n=== RAHIT (AnyHit) SHADERS (top 10 by size) ===")
rahits = sorted(dumps.glob("rahit_*.spv"), key=lambda x: x.stat().st_size, reverse=True)
print(f"Total rahit count: {len(rahits)}")
for p in rahits[:10]:
    r = analyze_spv(p)
    print(f"{r['name']} ({r['size']//1024}KB) ignoreHit={r['ignore_hit']} termRay={r['terminate_ray']} names={r['sample_names']}")

print("\n=== TOP COMP_RQ SHADERS ===")
for target in ["comp_rq_14d994e810445978.spv", "comp_rq_ccc8ca7dcd4c2965.spv", "comp_rq_2362ff8da93531f5.spv"]:
    p = dumps / target
    if p.exists():
        r = analyze_spv(p)
        print(f"{r['name']} ({r['size']//1024}KB) modes={r['exec_modes']} rq_proceed={r['rq_proceed']} rq_confirm={r['rq_confirm']}")
        for i, rq in enumerate(r["rq_inits"]):
            rf = f"0x{rq['ray_flags']:x}" if isinstance(rq["ray_flags"], int) else rq["ray_flags"]
            cm = f"0x{rq['cull_mask']:x}" if isinstance(rq["cull_mask"], int) else rq["cull_mask"]
            print(f"   RQInit[{i}]: flags={rf} mask={cm} tmax={rq['tmax']}")

print("\n=== TOP 5 RCHIT SHADERS ===")
for p in sorted(dumps.glob("rchit_*.spv"), key=lambda x: x.stat().st_size, reverse=True)[:5]:
    r = analyze_spv(p)
    print(f"{r['name']} ({r['size']//1024}KB) rq_proceed={r['rq_proceed']} rq_confirm={r['rq_confirm']} rq_inits={len(r['rq_inits'])}")
    for i, rq in enumerate(r["rq_inits"]):
        rf = f"0x{rq['ray_flags']:x}" if isinstance(rq["ray_flags"], int) else rq["ray_flags"]
        cm = f"0x{rq['cull_mask']:x}" if isinstance(rq["cull_mask"], int) else rq["cull_mask"]
        print(f"   RQInit[{i}]: flags={rf} mask={cm} tmax={rq['tmax']}")
