#!/usr/bin/env python3
"""Inspect RayQuery opcodes (4473), BuiltIns, RayFlags, and Subgroup usage in dumped SPIR-V shaders."""

import struct
from collections import Counter
from pathlib import Path

dumps = Path("dumps/shaders")

BUILTIN_NAMES = {
    28: "WorkgroupSize",
    36: "SubgroupSize",
    40: "SubgroupLocalInvocationId",
    5319: "LaunchIdKHR",
    5320: "LaunchSizeKHR",
    5321: "WorldRayOriginKHR",
    5322: "WorldRayDirectionKHR",
    5323: "ObjectRayOriginKHR",
    5324: "ObjectRayDirectionKHR",
    5325: "RayTminKHR",
    5326: "RayTmaxKHR",
    5327: "InstanceCustomIndexKHR",
    5328: "ObjectToWorldKHR",
    5329: "WorldToObjectKHR",
    5330: "HitTNV",
    5331: "HitKindKHR",
    5332: "CurrentRayTimeNV",
    5351: "IncomingRayFlagsKHR",
    5352: "RayGeometryIndexKHR",
}


def inspect_spv(p: Path):
    data = p.read_bytes()
    words = struct.unpack(f"<{len(data)//4}I", data)
    pos = 5
    n = len(words)
    constants = {}
    builtins = []
    rq_inits = []
    trace_rays = []
    subgroup_ops = 0
    while pos < n:
        hdr = words[pos]
        op = hdr & 0xFFFF
        cnt = hdr >> 16
        if cnt == 0 or pos + cnt > n:
            break
        if op == 43 and cnt == 4:
            constants[words[pos + 2]] = words[pos + 3]
        elif op == 71 and cnt >= 4 and words[pos + 2] == 11:  # OpDecorate BuiltIn=11
            b = words[pos + 3]
            builtins.append(BUILTIN_NAMES.get(b, f"BuiltIn({b})"))
        elif op == 4473 and cnt >= 9:  # OpRayQueryInitializeKHR
            rf = constants.get(words[pos + 3], f"dyn%{words[pos+3]}")
            cm = constants.get(words[pos + 4], f"dyn%{words[pos+4]}")
            tmax = constants.get(words[pos + 8], f"dyn%{words[pos+8]}")
            rq_inits.append((rf, cm, tmax))
        elif op == 4445 and cnt >= 12:  # OpTraceRayKHR
            rf = constants.get(words[pos + 2], f"dyn%{words[pos+2]}")
            cm = constants.get(words[pos + 3], f"dyn%{words[pos+3]}")
            trace_rays.append((rf, cm))
        elif 333 <= op <= 368:  # OpGroupNonUniform*
            subgroup_ops += 1
        pos += cnt
    return {
        "name": p.name,
        "kb": len(data) // 1024,
        "builtins": sorted(set(builtins)),
        "rq_inits": rq_inits,
        "trace_rays": trace_rays,
        "subgroup_ops": subgroup_ops,
    }


print("=== TOP COMP_RQ SHADERS ===")
for name in ["comp_rq_14d994e810445978.spv", "comp_rq_ccc8ca7dcd4c2965.spv", "comp_rq_2362ff8da93531f5.spv", "comp_rq_0db7aa6966a5f394.spv"]:
    p = dumps / name
    if p.exists():
        r = inspect_spv(p)
        print(f"{r['name']} ({r['kb']}KB) subgroupOps={r['subgroup_ops']} builtins={r['builtins']}")
        for i, (rf, cm, tm) in enumerate(r["rq_inits"]):
            rfs = f"0x{rf:x}" if isinstance(rf, int) else rf
            cms = f"0x{cm:x}" if isinstance(cm, int) else cm
            print(f"   RQInit[{i}]: flags={rfs} mask={cms} tmax={tm}")

print("\n=== TOP 6 RCHIT SHADERS ===")
for p in sorted(dumps.glob("rchit_*.spv"), key=lambda x: x.stat().st_size, reverse=True)[:6]:
    r = inspect_spv(p)
    print(f"{r['name']} ({r['kb']}KB) subgroupOps={r['subgroup_ops']} builtins={r['builtins']}")
    for i, (rf, cm, tm) in enumerate(r["rq_inits"]):
        rfs = f"0x{rf:x}" if isinstance(rf, int) else rf
        cms = f"0x{cm:x}" if isinstance(cm, int) else cm
        print(f"   RQInit[{i}]: flags={rfs} mask={cms} tmax={tm}")

print("\n=== TOP 8 RAHIT SHADERS ===")
for p in sorted(dumps.glob("rahit_*.spv"), key=lambda x: x.stat().st_size, reverse=True)[:8]:
    r = inspect_spv(p)
    print(f"{r['name']} ({r['kb']}KB) subgroupOps={r['subgroup_ops']} builtins={r['builtins']}")

print("\n=== ALL RGEN SHADERS (Subgroup & BuiltIns) ===")
for p in sorted(dumps.glob("rgen_*.spv"), key=lambda x: x.stat().st_size, reverse=True):
    r = inspect_spv(p)
    print(f"{r['name']} ({r['kb']}KB) traceRays={len(r['trace_rays'])} subgroupOps={r['subgroup_ops']} builtins={r['builtins']}")
