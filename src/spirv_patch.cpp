#include "spirv_patch.h"

#include <cstring>
#include <unordered_map>

namespace amdpt {

namespace {

constexpr uint32_t kSpirvMagic = 0x07230203u;

// SPIR-V Opcodes
constexpr uint16_t kOpTypeBool = 20;
constexpr uint16_t kOpTypeInt = 21;
constexpr uint16_t kOpTypeFloat = 22;
constexpr uint16_t kOpConstant = 43;
constexpr uint16_t kOpFunction = 54;
constexpr uint16_t kOpSelect = 169;
constexpr uint16_t kOpIEqual = 170;
constexpr uint16_t kOpFOrdLessThan = 184;
constexpr uint16_t kOpBitwiseOr = 197;
constexpr uint16_t kOpBitwiseAnd = 199;
constexpr uint16_t kOpTraceRayKHR = 4445;
constexpr uint16_t kOpRayQueryInitializeKHR = 4473;

// Vulkan RayFlags bits
constexpr uint32_t kRayFlagOpaque = 0x01u;
constexpr uint32_t kRayFlagNoOpaque = 0x02u;
constexpr uint32_t kRayFlagTerminateOnFirstHit = 0x04u;
constexpr uint32_t kRayFlagSkipClosestHit = 0x08u;
constexpr uint32_t kRayFlagCullBackFace = 0x10u;
constexpr uint32_t kRayFlagCullFrontFace = 0x20u;
constexpr uint32_t kRayFlagCullOpaque = 0x40u;
constexpr uint32_t kRayFlagCullNoOpaque = 0x80u;
constexpr uint32_t kRayFlagSkipTriangles = 0x100u;
constexpr uint32_t kRayFlagAnyCullOpacity = kRayFlagCullOpaque | kRayFlagCullNoOpaque;
constexpr uint32_t kRayFlagConflictBackFace = kRayFlagCullFrontFace | kRayFlagSkipTriangles;

inline uint32_t MakeWord(uint16_t word_count, uint16_t opcode) {
    return (static_cast<uint32_t>(word_count) << 16) | static_cast<uint32_t>(opcode);
}

inline uint32_t FloatToBits(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

bool HasAnySpirvPatchEnabled(const SpirvInfo& info, const ModConfig& cfg) {
    if (info.is_raygen) {
        return cfg.rgen_force_opaque_bounces ||
               cfg.rgen_terminate_first_hit_translucent ||
               cfg.rgen_skip_translucent_rays ||
               cfg.rgen_cull_backface ||
               cfg.rgen_translucent_max_dist > 0.0f ||
               cfg.rgen_bounce_max_dist > 0.0f ||
               cfg.rgen_secondary_bounce_max_dist > 0.0f ||
               cfg.rgen_max_trace_calls > 0;
    }
    if (info.is_closesthit) {
        return cfg.rchit_rq_force_opaque ||
               cfg.rchit_rq_cull_backface ||
               cfg.rchit_rq_max_dist > 0.0f;
    }
    if (info.is_compute && info.IsRayTracingRelated()) {
        return cfg.comp_rq_force_opaque ||
               cfg.comp_rq_cull_backface ||
               cfg.comp_rq_max_dist > 0.0f;
    }
    return false;
}

} // namespace

SpirvPatchStats PatchSpirvModule(const uint32_t* code,
                                 size_t code_size_bytes,
                                 const SpirvInfo& info,
                                 const ModConfig& cfg,
                                 std::vector<uint32_t>& out_code) {
    SpirvPatchStats stats;
    out_code.clear();

    if (!code || !info.valid || code_size_bytes < 20 || (code_size_bytes % 4) != 0) {
        return stats;
    }
    if (code[0] != kSpirvMagic) return stats;
    if (!HasAnySpirvPatchEnabled(info, cfg)) return stats;

    const size_t word_count = code_size_bytes / 4;

    // Pass 1: Scan types, constants, and find first OpFunction offset
    uint32_t type_bool_id = 0;
    uint32_t type_u32_id = 0;
    uint32_t type_f32_id = 0;
    size_t first_func_pos = word_count;

    std::unordered_map<uint32_t, uint32_t> u32_const_val; // id -> value
    std::unordered_map<uint32_t, uint32_t> u32_val_to_id; // value -> id
    std::unordered_map<uint32_t, uint32_t> f32_bits_to_id; // float bits -> id

    size_t pos = 5;
    while (pos < word_count) {
        uint32_t hdr = code[pos];
        uint16_t op = static_cast<uint16_t>(hdr & 0xFFFFu);
        uint16_t cnt = static_cast<uint16_t>(hdr >> 16);
        if (cnt == 0 || pos + cnt > word_count) return stats;

        if (op == kOpFunction) {
            first_func_pos = pos;
            break;
        }
        if (op == kOpTypeBool && cnt == 2) {
            type_bool_id = code[pos + 1];
        } else if (op == kOpTypeInt && cnt == 4 && code[pos + 2] == 32 && code[pos + 3] == 0) {
            type_u32_id = code[pos + 1];
        } else if (op == kOpTypeFloat && cnt == 3 && code[pos + 2] == 32) {
            type_f32_id = code[pos + 1];
        } else if (op == kOpConstant && cnt == 4) {
            uint32_t tid = code[pos + 1];
            uint32_t cid = code[pos + 2];
            uint32_t val = code[pos + 3];
            if (tid == type_u32_id && type_u32_id != 0) {
                u32_const_val[cid] = val;
                u32_val_to_id[val] = cid;
            } else if (tid == type_f32_id && type_f32_id != 0) {
                f32_bits_to_id[val] = cid;
            }
        }

        pos += cnt;
    }

    if (first_func_pos >= word_count) return stats;

    // Collect newly synthesized types/constants to insert right before first OpFunction
    uint32_t next_id = code[3]; // Header Bound
    std::vector<uint32_t> new_globals;

    auto ensure_bool_type = [&]() -> uint32_t {
        if (type_bool_id == 0) {
            type_bool_id = next_id++;
            new_globals.push_back(MakeWord(2, kOpTypeBool));
            new_globals.push_back(type_bool_id);
        }
        return type_bool_id;
    };

    auto ensure_u32_type = [&]() -> uint32_t {
        if (type_u32_id == 0) {
            type_u32_id = next_id++;
            new_globals.push_back(MakeWord(4, kOpTypeInt));
            new_globals.push_back(type_u32_id);
            new_globals.push_back(32);
            new_globals.push_back(0);
        }
        return type_u32_id;
    };

    auto ensure_f32_type = [&]() -> uint32_t {
        if (type_f32_id == 0) {
            type_f32_id = next_id++;
            new_globals.push_back(MakeWord(3, kOpTypeFloat));
            new_globals.push_back(type_f32_id);
            new_globals.push_back(32);
        }
        return type_f32_id;
    };

    auto get_u32_const = [&](uint32_t val) -> uint32_t {
        auto it = u32_val_to_id.find(val);
        if (it != u32_val_to_id.end()) return it->second;
        uint32_t tid = ensure_u32_type();
        uint32_t cid = next_id++;
        new_globals.push_back(MakeWord(4, kOpConstant));
        new_globals.push_back(tid);
        new_globals.push_back(cid);
        new_globals.push_back(val);
        u32_val_to_id[val] = cid;
        u32_const_val[cid] = val;
        return cid;
    };

    auto get_f32_const = [&](float fval) -> uint32_t {
        uint32_t bits = FloatToBits(fval);
        auto it = f32_bits_to_id.find(bits);
        if (it != f32_bits_to_id.end()) return it->second;
        uint32_t tid = ensure_f32_type();
        uint32_t cid = next_id++;
        new_globals.push_back(MakeWord(4, kOpConstant));
        new_globals.push_back(tid);
        new_globals.push_back(cid);
        new_globals.push_back(bits);
        f32_bits_to_id[bits] = cid;
        return cid;
    };

    // Helper: safely apply OpaqueKHR (0x01), CullBackFace (0x10), and extra bits (e.g. TerminateOnFirstHit 0x04)
    // while strictly honoring Vulkan's mutual exclusion rules for opacity and face-culling flags.
    auto emit_safe_flags_patch = [&](uint32_t flags_id,
                                     bool has_const,
                                     uint32_t const_val,
                                     bool want_opaque,
                                     bool want_cull_backface,
                                     uint32_t extra_or_bits,
                                     std::vector<uint32_t>& out_words,
                                     bool* out_changed) -> uint32_t {
        *out_changed = false;
        if (has_const) {
            uint32_t nf = const_val | extra_or_bits;
            if (want_opaque && (const_val & kRayFlagAnyCullOpacity) == 0) {
                nf = (nf & ~kRayFlagNoOpaque) | kRayFlagOpaque;
            }
            if (want_cull_backface && (const_val & kRayFlagConflictBackFace) == 0) {
                nf |= kRayFlagCullBackFace;
            }
            if (nf == const_val) return flags_id;
            *out_changed = true;
            return get_u32_const(nf);
        }

        uint32_t tid = ensure_u32_type();
        uint32_t cur = flags_id;

        if (want_opaque) {
            uint32_t b_tid = ensure_bool_type();
            uint32_t c_cull_mask = get_u32_const(kRayFlagAnyCullOpacity);
            uint32_t c_zero = get_u32_const(0u);
            uint32_t c_clear_no_op = get_u32_const(~kRayFlagNoOpaque);
            uint32_t c_opaque = get_u32_const(kRayFlagOpaque);

            uint32_t has_cull = next_id++;
            out_words.push_back(MakeWord(5, kOpBitwiseAnd));
            out_words.push_back(tid);
            out_words.push_back(has_cull);
            out_words.push_back(cur);
            out_words.push_back(c_cull_mask);

            uint32_t no_cull = next_id++;
            out_words.push_back(MakeWord(5, kOpIEqual));
            out_words.push_back(b_tid);
            out_words.push_back(no_cull);
            out_words.push_back(has_cull);
            out_words.push_back(c_zero);

            uint32_t cleared = next_id++;
            out_words.push_back(MakeWord(5, kOpBitwiseAnd));
            out_words.push_back(tid);
            out_words.push_back(cleared);
            out_words.push_back(cur);
            out_words.push_back(c_clear_no_op);

            uint32_t forced = next_id++;
            out_words.push_back(MakeWord(5, kOpBitwiseOr));
            out_words.push_back(tid);
            out_words.push_back(forced);
            out_words.push_back(cleared);
            out_words.push_back(c_opaque);

            uint32_t selected = next_id++;
            out_words.push_back(MakeWord(6, kOpSelect));
            out_words.push_back(tid);
            out_words.push_back(selected);
            out_words.push_back(no_cull);
            out_words.push_back(forced);
            out_words.push_back(cur);

            cur = selected;
            *out_changed = true;
        }

        if (want_cull_backface) {
            uint32_t b_tid = ensure_bool_type();
            uint32_t c_conflict = get_u32_const(kRayFlagConflictBackFace);
            uint32_t c_zero = get_u32_const(0u);
            uint32_t c_bf = get_u32_const(kRayFlagCullBackFace);

            uint32_t has_conf = next_id++;
            out_words.push_back(MakeWord(5, kOpBitwiseAnd));
            out_words.push_back(tid);
            out_words.push_back(has_conf);
            out_words.push_back(cur);
            out_words.push_back(c_conflict);

            uint32_t no_conf = next_id++;
            out_words.push_back(MakeWord(5, kOpIEqual));
            out_words.push_back(b_tid);
            out_words.push_back(no_conf);
            out_words.push_back(has_conf);
            out_words.push_back(c_zero);

            uint32_t with_bf = next_id++;
            out_words.push_back(MakeWord(5, kOpBitwiseOr));
            out_words.push_back(tid);
            out_words.push_back(with_bf);
            out_words.push_back(cur);
            out_words.push_back(c_bf);

            uint32_t selected = next_id++;
            out_words.push_back(MakeWord(6, kOpSelect));
            out_words.push_back(tid);
            out_words.push_back(selected);
            out_words.push_back(no_conf);
            out_words.push_back(with_bf);
            out_words.push_back(cur);

            cur = selected;
            *out_changed = true;
        }

        if (extra_or_bits != 0) {
            uint32_t c_extra = get_u32_const(extra_or_bits);
            uint32_t ored = next_id++;
            out_words.push_back(MakeWord(5, kOpBitwiseOr));
            out_words.push_back(tid);
            out_words.push_back(ored);
            out_words.push_back(cur);
            out_words.push_back(c_extra);
            cur = ored;
            *out_changed = true;
        }

        return cur;
    };

    auto emit_tmax_clamp = [&](uint32_t tmax_id, float clamp_dist, std::vector<uint32_t>& out_words) -> uint32_t {
        uint32_t b_tid = ensure_bool_type();
        uint32_t f_tid = ensure_f32_type();
        uint32_t max_cid = get_f32_const(clamp_dist);
        uint32_t cmp_id = next_id++;
        uint32_t sel_id = next_id++;

        out_words.push_back(MakeWord(5, kOpFOrdLessThan));
        out_words.push_back(b_tid);
        out_words.push_back(cmp_id);
        out_words.push_back(tmax_id);
        out_words.push_back(max_cid);

        out_words.push_back(MakeWord(6, kOpSelect));
        out_words.push_back(f_tid);
        out_words.push_back(sel_id);
        out_words.push_back(cmp_id);
        out_words.push_back(tmax_id);
        out_words.push_back(max_cid);
        return sel_id;
    };

    // Pass 2: Rewrite function section
    std::vector<uint32_t> func_words;
    func_words.reserve((word_count - first_func_pos) + 128);

    uint32_t trace_call_idx = 0;
    uint32_t bounce_call_idx = 0;
    pos = first_func_pos;
    while (pos < word_count) {
        uint32_t hdr = code[pos];
        uint16_t op = static_cast<uint16_t>(hdr & 0xFFFFu);
        uint16_t cnt = static_cast<uint16_t>(hdr >> 16);
        if (cnt == 0 || pos + cnt > word_count) {
            out_code.clear();
            return SpirvPatchStats{};
        }

        if (op == kOpTraceRayKHR && cnt == 12 && info.is_raygen) {
            uint32_t inst[12];
            std::memcpy(inst, &code[pos], sizeof(inst));

            uint32_t flags_id = inst[2];
            uint32_t tmax_id = inst[10];

            auto fit = u32_const_val.find(flags_id);
            bool has_const_flags = (fit != u32_const_val.end());
            uint32_t const_flags = has_const_flags ? fit->second : 0u;
            bool is_cull_opaque = has_const_flags && ((const_flags & kRayFlagCullOpaque) != 0);
            bool is_skip_chit = has_const_flags && ((const_flags & kRayFlagSkipClosestHit) != 0);

            bool skip_this_ray = false;

            // 1. Multi-bounce cap
            if (cfg.rgen_max_trace_calls > 0 &&
                static_cast<int>(trace_call_idx) >= cfg.rgen_max_trace_calls) {
                skip_this_ray = true;
                stats.trace_rays_bounce_skipped++;
            }

            // 2. Skip secondary CullOpaque (0x48) translucency/non-opaque ray pass
            if (!skip_this_ray && cfg.rgen_skip_translucent_rays && is_cull_opaque) {
                skip_this_ray = true;
                stats.trace_rays_translucent_skipped++;
            }

            if (skip_this_ray) {
                inst[10] = get_f32_const(0.0f);
                stats.modified = true;
            } else {
                // 3. RayFlags patches
                bool want_opaque = cfg.rgen_force_opaque_bounces && !is_cull_opaque;
                bool want_bf = cfg.rgen_cull_backface && !is_cull_opaque;
                uint32_t extra_or = (cfg.rgen_terminate_first_hit_translucent && (is_cull_opaque || is_skip_chit))
                                        ? kRayFlagTerminateOnFirstHit
                                        : 0u;

                if (want_opaque || want_bf || extra_or != 0) {
                    bool changed = false;
                    inst[2] = emit_safe_flags_patch(flags_id, has_const_flags, const_flags,
                                                    want_opaque, want_bf, extra_or, func_words, &changed);
                    if (changed) {
                        if (want_opaque) stats.trace_rays_opaque_patched++;
                        if (extra_or != 0) stats.trace_rays_firsthit_patched++;
                        stats.modified = true;
                    }
                }

                // 4. Tmax distance clamping (separate limits for translucent, primary bounce, secondary bounces)
                float clamp_dist = 0.0f;
                if (is_cull_opaque && cfg.rgen_translucent_max_dist > 0.0f) {
                    clamp_dist = cfg.rgen_translucent_max_dist;
                } else if (!is_cull_opaque) {
                    if (bounce_call_idx >= 1 && cfg.rgen_secondary_bounce_max_dist > 0.0f) {
                        clamp_dist = cfg.rgen_secondary_bounce_max_dist;
                    } else if (cfg.rgen_bounce_max_dist > 0.0f) {
                        clamp_dist = cfg.rgen_bounce_max_dist;
                    }
                }

                if (clamp_dist > 0.0f) {
                    inst[10] = emit_tmax_clamp(tmax_id, clamp_dist, func_words);
                    stats.trace_rays_tmax_clamped++;
                    stats.modified = true;
                }
            }

            func_words.insert(func_words.end(), inst, inst + 12);
            trace_call_idx++;
            if (!is_cull_opaque) bounce_call_idx++;
            pos += cnt;
            continue;
        }

        if (op == kOpRayQueryInitializeKHR && cnt == 9 &&
            (info.is_closesthit || (info.is_compute && info.IsRayTracingRelated()))) {
            uint32_t inst[9];
            std::memcpy(inst, &code[pos], sizeof(inst));

            bool want_opaque = info.is_closesthit ? cfg.rchit_rq_force_opaque : cfg.comp_rq_force_opaque;
            bool want_bf = info.is_closesthit ? cfg.rchit_rq_cull_backface : cfg.comp_rq_cull_backface;
            uint32_t extra_or = (info.is_closesthit && cfg.rchit_rq_force_opaque) ? kRayFlagTerminateOnFirstHit : 0u;
            float clamp_dist = info.is_closesthit ? cfg.rchit_rq_max_dist : cfg.comp_rq_max_dist;

            if (want_opaque || want_bf || extra_or != 0) {
                uint32_t flags_id = inst[3];
                auto fit = u32_const_val.find(flags_id);
                bool has_const = (fit != u32_const_val.end());
                uint32_t const_val = has_const ? fit->second : 0u;

                bool changed = false;
                inst[3] = emit_safe_flags_patch(flags_id, has_const, const_val,
                                                want_opaque, want_bf, extra_or, func_words, &changed);
                if (changed) {
                    stats.rayquery_flags_patched++;
                    stats.modified = true;
                }
            }

            if (clamp_dist > 0.0f) {
                inst[8] = emit_tmax_clamp(inst[8], clamp_dist, func_words);
                stats.trace_rays_tmax_clamped++;
                stats.modified = true;
            }

            func_words.insert(func_words.end(), inst, inst + 9);
            pos += cnt;
            continue;
        }

        func_words.insert(func_words.end(), &code[pos], &code[pos + cnt]);
        pos += cnt;
    }

    if (!stats.modified) {
        return stats;
    }

    // Assemble final SPIR-V module
    out_code.reserve(first_func_pos + new_globals.size() + func_words.size());
    out_code.insert(out_code.end(), code, code + first_func_pos);
    out_code[3] = next_id; // Updated ID Bound
    out_code.insert(out_code.end(), new_globals.begin(), new_globals.end());
    out_code.insert(out_code.end(), func_words.begin(), func_words.end());
    return stats;
}

} // namespace amdpt
