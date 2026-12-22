#pragma once

#include "config.h"
#include "spirv_inspect.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace amdpt {

struct SpirvPatchStats {
    bool modified = false;
    uint32_t trace_rays_opaque_patched = 0;
    uint32_t trace_rays_firsthit_patched = 0;
    uint32_t trace_rays_translucent_skipped = 0;
    uint32_t trace_rays_tmax_clamped = 0;
    uint32_t trace_rays_bounce_skipped = 0;
    uint32_t rayquery_flags_patched = 0;
};

// Patches SPIR-V bytecode in memory according to active [patches] toggles in cfg.
// Returns modified SPIR-V words in out_code (empty if unmodified).
SpirvPatchStats PatchSpirvModule(const uint32_t* code,
                                 size_t code_size_bytes,
                                 const SpirvInfo& info,
                                 const ModConfig& cfg,
                                 std::vector<uint32_t>& out_code);

} // namespace amdpt
