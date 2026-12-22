#pragma once

#include "config.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace amdpt {

enum class PassKind : uint8_t {
    TraceRays = 0,
    RayQueryCompute = 1,
    OtherCompute = 2,
    AccelBuildTLAS = 3,
    AccelBuildBLAS = 4,
};

const char* PassKindName(PassKind kind);

struct GpuPassSample {
    PassKind kind = PassKind::TraceRays;
    uint64_t pipeline_hash = 0;
    std::string shader_hashes;
    double gpu_ms = 0.0;
    uint32_t dim_x = 0;
    uint32_t dim_y = 0;
    uint32_t dim_z = 0;
    uint64_t tlas_instances = 0;
};

struct FrameRecord {
    uint32_t frame_idx = 0;
    double present_ms = 0.0;
    double gpu_rt_total_ms = 0.0;
    double trace_rays_ms = 0.0;
    double rayquery_compute_ms = 0.0;
    double other_compute_ms = 0.0;
    double accel_build_ms = 0.0;
    uint32_t trace_rays_calls = 0;
    uint32_t rayquery_calls = 0;
    uint32_t other_compute_calls = 0;
    uint32_t accel_builds = 0;
    uint64_t tlas_instances = 0;
};

struct PassAggregate {
    PassKind kind = PassKind::TraceRays;
    uint64_t pipeline_hash = 0;
    std::string shader_hashes;
    uint64_t calls = 0;
    double total_gpu_ms = 0.0;
    double max_gpu_ms = 0.0;
    uint64_t sum_dim_x = 0;
    uint64_t sum_dim_y = 0;
    uint64_t sum_dim_z = 0;
};

class BenchmarkController {
public:
    void Init(const ModConfig& cfg,
              const std::string& gpu_name,
              uint32_t driver_version,
              uint32_t api_version,
              float timestamp_period_ns);

    // Called once per vkQueuePresentKHR. Returns true if dump hotkey (F9) was just pressed.
    bool OnPresent(double present_ms, uint64_t frame_id, bool* out_recording_active);

    // Called when GPU timestamp results for an earlier frame_id arrive (lock-safe).
    void OnGpuFrameResults(uint64_t frame_id, const std::vector<GpuPassSample>& samples);

    bool IsProfilingActive() const;

private:
    enum class State {
        Idle,
        Warmup,
        Recording,
        DrainingGpu,
    };

    void StartRunLocked();
    void FinalizeRunLocked();
    void CaptureReferenceScreenshotAsync(const std::string& bmp_path);
    void PlayBeepAsync(int freq_hz, int duration_ms, int count);

    mutable std::mutex mutex_;
    ModConfig cfg_;
    std::string gpu_name_;
    uint32_t driver_version_ = 0;
    uint32_t api_version_ = 0;
    float timestamp_period_ns_ = 1.0f;

    State state_ = State::Idle;
    std::atomic<bool> profiling_active_{false};

    bool prev_bench_key_down_ = false;
    bool prev_dump_key_down_ = false;

    std::string current_run_id_;
    std::string current_run_dir_;
    int warmup_remaining_ = 0;
    int drain_remaining_ = 0;

    std::vector<FrameRecord> frames_;
    std::unordered_map<uint64_t, size_t> frame_id_to_index_;
    std::unordered_map<std::string, PassAggregate> pass_aggs_;
};

} // namespace amdpt
