#include "spirv_inspect.h"
#include "config.h"

#include <cstring>

namespace amdpt {

namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;

// Key SPIR-V opcodes
constexpr uint16_t kOpEntryPoint = 15;
constexpr uint16_t kOpExecutionMode = 16;
constexpr uint16_t kOpCapability = 17;
constexpr uint16_t kOpTraceRayKHR = 4445;
constexpr uint16_t kOpTerminateRayKHR = 4449;
constexpr uint16_t kOpIgnoreIntersectionKHR = 4448;
constexpr uint16_t kOpRayQueryProceedKHR = 4477;
constexpr uint16_t kOpReorderThreadWithHintNV = 5280;
constexpr uint16_t kOpReorderThreadWithHitObjectNV = 5279;
constexpr uint16_t kOpReorderThreadWithHitObjectEXT = 5287; // EXT/NV variants

// Key Execution Models
constexpr uint32_t kExecVertex = 0;
constexpr uint32_t kExecTessControl = 1;
constexpr uint32_t kExecTessEval = 2;
constexpr uint32_t kExecGeometry = 3;
constexpr uint32_t kExecFragment = 4;
constexpr uint32_t kExecGLCompute = 5;
constexpr uint32_t kExecRayGenerationKHR = 5313;
constexpr uint32_t kExecIntersectionKHR = 5314;
constexpr uint32_t kExecAnyHitKHR = 5315;
constexpr uint32_t kExecClosestHitKHR = 5316;
constexpr uint32_t kExecMissKHR = 5317;
constexpr uint32_t kExecCallableKHR = 5318;
constexpr uint32_t kExecTaskEXT = 5364;
constexpr uint32_t kExecMeshEXT = 5365;

// Key Capabilities
constexpr uint32_t kCapSubgroupBallotKHR = 4423;
constexpr uint32_t kCapGroupNonUniform = 61;
constexpr uint32_t kCapRayQueryKHR = 4471;
constexpr uint32_t kCapRayTraversalPrimitiveCullingKHR = 4478;
constexpr uint32_t kCapRayTracingKHR = 4479;
constexpr uint32_t kCapRayCullMaskKHR = 4436;
constexpr uint32_t kCapShaderInvocationReorderNV = 5383;
constexpr uint32_t kCapOpacityMicromapEXT = 5385;

std::string ReadSpirvString(const uint32_t* words, size_t max_words) {
    std::string out;
    out.reserve(max_words * 4);
    for (size_t i = 0; i < max_words; ++i) {
        uint32_t w = words[i];
        for (int b = 0; b < 4; ++b) {
            char c = static_cast<char>((w >> (b * 8)) & 0xFFu);
            if (c == '\0') return out;
            out.push_back(c);
        }
    }
    return out;
}

} // namespace

SpirvInfo InspectSpirv(const uint32_t* code, size_t code_size_bytes) {
    SpirvInfo info;
    info.code_size_bytes = code_size_bytes;
    if (!code || code_size_bytes < 20 || (code_size_bytes % 4) != 0) {
        return info;
    }

    info.hash = Fnv1a64(code, code_size_bytes);
    info.hash_hex = Hex64(info.hash);

    if (code[0] != kSpirvMagic) {
        return info;
    }
    info.valid = true;

    const size_t word_count = code_size_bytes / 4;
    size_t pos = 5; // Skip 5-word SPIR-V header

    while (pos < word_count) {
        uint32_t header = code[pos];
        uint16_t opcode = static_cast<uint16_t>(header & 0xFFFFu);
        uint16_t count = static_cast<uint16_t>(header >> 16);
        if (count == 0 || pos + count > word_count) {
            break;
        }

        switch (opcode) {
            case kOpCapability:
                if (count >= 2) {
                    uint32_t cap = code[pos + 1];
                    switch (cap) {
                        case kCapRayQueryKHR: info.cap_ray_query = true; break;
                        case kCapRayTracingKHR: info.cap_ray_tracing = true; break;
                        case kCapRayCullMaskKHR: info.cap_ray_cull_mask = true; break;
                        case kCapRayTraversalPrimitiveCullingKHR: info.cap_ray_traversal_cull = true; break;
                        case kCapShaderInvocationReorderNV: info.cap_invocation_reorder = true; break;
                        case kCapOpacityMicromapEXT: info.cap_opacity_micromap = true; break;
                        case kCapSubgroupBallotKHR: info.cap_subgroup_ballot = true; break;
                        case kCapGroupNonUniform: info.cap_group_non_uniform = true; break;
                        default: break;
                    }
                }
                break;

            case kOpEntryPoint:
                if (count >= 4) {
                    uint32_t model = code[pos + 1];
                    switch (model) {
                        case kExecGLCompute: info.is_compute = true; break;
                        case kExecRayGenerationKHR: info.is_raygen = true; break;
                        case kExecIntersectionKHR: info.is_intersection = true; break;
                        case kExecAnyHitKHR: info.is_anyhit = true; break;
                        case kExecClosestHitKHR: info.is_closesthit = true; break;
                        case kExecMissKHR: info.is_miss = true; break;
                        case kExecCallableKHR: info.is_callable = true; break;
                        case kExecVertex:
                        case kExecTessControl:
                        case kExecTessEval:
                        case kExecGeometry:
                        case kExecFragment:
                        case kExecTaskEXT:
                        case kExecMeshEXT:
                            info.is_graphics = true;
                            break;
                        default: break;
                    }
                    if (info.entry_point_name.empty()) {
                        info.entry_point_name = ReadSpirvString(&code[pos + 3], count - 3);
                    }
                }
                break;

            case kOpExecutionMode:
                if (count >= 6 && code[pos + 2] == 17u) { // LocalSize
                    info.local_size_x = code[pos + 3];
                    info.local_size_y = code[pos + 4];
                    info.local_size_z = code[pos + 5];
                }
                break;

            case kOpTraceRayKHR:
                info.op_trace_ray_count++;
                break;
            case kOpRayQueryProceedKHR:
                info.op_ray_query_proceed_count++;
                break;
            case kOpIgnoreIntersectionKHR:
                info.op_ignore_intersection_count++;
                break;
            case kOpTerminateRayKHR:
                info.op_terminate_ray_count++;
                break;
            case kOpReorderThreadWithHintNV:
            case kOpReorderThreadWithHitObjectNV:
            case kOpReorderThreadWithHitObjectEXT:
                info.op_reorder_thread_count++;
                break;

            default:
                if (opcode >= 333u && opcode <= 368u) {
                    info.op_subgroup_count++;
                }
                break;
        }

        pos += count;
    }

    if (info.is_raygen) info.primary_stage_tag = "rgen";
    else if (info.is_closesthit) info.primary_stage_tag = "rchit";
    else if (info.is_anyhit) info.primary_stage_tag = "rahit";
    else if (info.is_miss) info.primary_stage_tag = "rmiss";
    else if (info.is_intersection) info.primary_stage_tag = "rint";
    else if (info.is_callable) info.primary_stage_tag = "rcall";
    else if (info.is_compute && (info.cap_ray_query || info.op_ray_query_proceed_count > 0)) info.primary_stage_tag = "comp_rq";
    else if (info.is_compute) info.primary_stage_tag = "comp";
    else if (info.is_graphics) info.primary_stage_tag = "gfx";
    else info.primary_stage_tag = "unk";

    return info;
}

} // namespace amdpt
