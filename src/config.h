#pragma once

#include <cstdint>
#include <string>

namespace amdpt {

struct ModConfig {
    // [general]
    bool enabled = true;
    bool passthrough_mode = false;
    int log_level = 1;
    // Play a quick ascending 2-tone chime on launch to confirm the mod activated (set 0 to silence)
    bool startup_beep = true;

    // [dumper]
    bool dump_rt_shaders = true;
    bool dump_all_compute_shaders = false;
    bool dump_all_shaders = false;

    // [profiler]
    bool enable_gpu_timestamps = true;
    bool always_profile = false;
    bool profile_all_compute = true;

    // [benchmark]
    std::string label = "baseline";
    int hotkey_vk = 0x79;       // F10
    int dump_hotkey_vk = 0x78;  // F9
    int warmup_frames = 60;
    int measure_frames = 300;
    bool capture_screenshot = true;
    bool audio_feedback = true;

    // [patches] (Phase 2 & 3 modular AMD optimizations - all independent for controlled A/B tests)
    // 0 = off, 1 = RayQuery compute shaders (subgroupOps==0), 2 = ALL compute shaders (subgroupOps==0)
    int force_wave32_compute = 0;
    // Comma-separated 16-hex shader hashes to exclude from Wave32 forcing (e.g. "d894694b33277969")
    std::string wave32_blocklist;
    // SPIR-V RayFlags / Tmax patches
    bool rgen_force_opaque_bounces = false;
    bool rgen_terminate_first_hit_translucent = false;
    bool rgen_skip_translucent_rays = false;
    bool rgen_cull_backface = false;
    float rgen_translucent_max_dist = 0.0f;
    float rgen_bounce_max_dist = 0.0f;
    float rgen_secondary_bounce_max_dist = 0.0f;
    int rgen_max_trace_calls = 0;
    bool rchit_rq_force_opaque = false;
    bool rchit_rq_cull_backface = false;
    float rchit_rq_max_dist = 0.0f;
    bool comp_rq_force_opaque = false;
    bool comp_rq_cull_backface = false;
    float comp_rq_max_dist = 0.0f;
    // Temporal rate divider for low-res SHaRC/GI TraceRays pass (<= 640x360, e.g. 512x288): 0/1 = every frame, 2 = half-rate
    int lowres_rt_frame_skip = 0;

    // Paths & metadata
    std::string config_path;
    std::string output_dir;
    std::string raw_ini;
    std::string config_hash;
    std::string host_process_name;
    bool target_process_matched = false;
};

ModConfig LoadConfig();
uint64_t Fnv1a64(const void* data, size_t len);
std::string Hex64(uint64_t value);

} // namespace amdpt
