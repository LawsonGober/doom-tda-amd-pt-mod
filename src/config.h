#pragma once

#include <cstdint>
#include <string>

namespace amdpt {

struct ModConfig {
    // [general]
    bool enabled = true;
    bool passthrough_mode = false;
    int log_level = 1;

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

    // [patches] (Phase 2 toggles)
    bool force_wave32_rt = false;
    bool force_wave32_compute = false;
    float alpha_anyhit_cull_distance = 0.0f;
    float glossy_roughness_cutoff = 1.0f;
    uint32_t max_tlas_instances = 0;

    // Paths & metadata
    std::string config_path;
    std::string output_dir;
    std::string raw_ini;
    std::string config_hash;
};

ModConfig LoadConfig();
uint64_t Fnv1a64(const void* data, size_t len);
std::string Hex64(uint64_t value);

} // namespace amdpt
