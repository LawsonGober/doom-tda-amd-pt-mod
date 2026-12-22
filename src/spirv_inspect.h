#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace amdpt {

struct SpirvInfo {
    bool valid = false;
    uint64_t hash = 0;
    std::string hash_hex;
    size_t code_size_bytes = 0;

    // Execution models
    bool is_compute = false;
    bool is_raygen = false;
    bool is_intersection = false;
    bool is_anyhit = false;
    bool is_closesthit = false;
    bool is_miss = false;
    bool is_callable = false;
    bool is_graphics = false;

    // Capabilities & RT opcodes
    bool cap_ray_query = false;
    bool cap_ray_tracing = false;
    bool cap_ray_cull_mask = false;
    bool cap_ray_traversal_cull = false;
    bool cap_invocation_reorder = false;
    bool cap_opacity_micromap = false;
    bool cap_subgroup_ballot = false;
    bool cap_group_non_uniform = false;

    // Instruction counts (quick complexity heuristics)
    uint32_t op_trace_ray_count = 0;
    uint32_t op_ray_query_proceed_count = 0;
    uint32_t op_ignore_intersection_count = 0;
    uint32_t op_terminate_ray_count = 0;
    uint32_t op_reorder_thread_count = 0;
    uint32_t op_subgroup_count = 0;
    uint32_t local_size_x = 0;
    uint32_t local_size_y = 0;
    uint32_t local_size_z = 0;

    std::string entry_point_name;
    std::string primary_stage_tag; // e.g., "rgen", "rchit", "rahit", "rmiss", "comp_rq", "comp", "gfx"

    bool IsRayTracingRelated() const {
        return is_raygen || is_intersection || is_anyhit || is_closesthit || is_miss ||
               is_callable || cap_ray_query || cap_ray_tracing ||
               op_trace_ray_count > 0 || op_ray_query_proceed_count > 0;
    }
};

SpirvInfo InspectSpirv(const uint32_t* code, size_t code_size_bytes);

} // namespace amdpt
