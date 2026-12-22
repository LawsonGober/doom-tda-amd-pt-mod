#include "benchmark.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <thread>

namespace amdpt {

namespace {

std::string MakeTimestamp() {
    std::time_t now = std::time(nullptr);
    std::tm tm_now{};
    localtime_s(&tm_now, &now);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d_%H%M%S", &tm_now);
    return std::string(buf);
}

std::string SanitizeLabel(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(c);
        } else if (c == ' ') {
            out.push_back('_');
        }
    }
    if (out.empty()) out = "run";
    return out;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    return out;
}

double Percentile(std::vector<double> vals, double p) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    double idx = (p / 100.0) * static_cast<double>(vals.size() - 1);
    size_t lo = static_cast<size_t>(std::floor(idx));
    size_t hi = static_cast<size_t>(std::ceil(idx));
    if (lo == hi) return vals[lo];
    double frac = idx - static_cast<double>(lo);
    return vals[lo] * (1.0 - frac) + vals[hi] * frac;
}

bool SaveWindowScreenshotBmp(HWND hwnd, const std::string& path) {
    if (!hwnd) return false;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return false;
    int width = rc.right - rc.left;
    int height = rc.bottom - rc.top;
    if (width <= 0 || height <= 0) return false;

    POINT pt{0, 0};
    ClientToScreen(hwnd, &pt);

    HDC screen_dc = GetDC(nullptr);
    if (!screen_dc) return false;
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    HBITMAP bmp = CreateCompatibleBitmap(screen_dc, width, height);
    HGDIOBJ old_obj = SelectObject(mem_dc, bmp);

    BOOL ok = BitBlt(mem_dc, 0, 0, width, height, screen_dc, pt.x, pt.y, SRCCOPY | CAPTUREBLT);

    BITMAPINFOHEADER bi{};
    bi.biSize = sizeof(BITMAPINFOHEADER);
    bi.biWidth = width;
    bi.biHeight = -height; // top-down DIB
    bi.biPlanes = 1;
    bi.biBitCount = 24;
    bi.biCompression = BI_RGB;

    size_t row_bytes = ((static_cast<size_t>(width) * 3u + 3u) & ~3u);
    size_t image_bytes = row_bytes * static_cast<size_t>(height);
    std::vector<uint8_t> pixels(image_bytes);

    bool wrote = false;
    if (ok) {
        BITMAPINFO bmi{};
        bmi.bmiHeader = bi;
        if (GetDIBits(mem_dc, bmp, 0, static_cast<UINT>(height), pixels.data(), &bmi, DIB_RGB_COLORS)) {
            BITMAPFILEHEADER bfh{};
            bfh.bfType = 0x4D42; // 'BM'
            bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
            bfh.bfSize = static_cast<DWORD>(bfh.bfOffBits + image_bytes);

            std::ofstream out(path, std::ios::binary);
            if (out.is_open()) {
                out.write(reinterpret_cast<const char*>(&bfh), sizeof(bfh));
                out.write(reinterpret_cast<const char*>(&bi), sizeof(bi));
                out.write(reinterpret_cast<const char*>(pixels.data()), static_cast<std::streamsize>(image_bytes));
                wrote = out.good();
            }
        }
    }

    SelectObject(mem_dc, old_obj);
    DeleteObject(bmp);
    DeleteDC(mem_dc);
    ReleaseDC(nullptr, screen_dc);
    return wrote;
}

} // namespace

const char* PassKindName(PassKind kind) {
    switch (kind) {
        case PassKind::TraceRays: return "TRACE_RAYS";
        case PassKind::RayQueryCompute: return "RAYQUERY_COMPUTE";
        case PassKind::OtherCompute: return "OTHER_COMPUTE";
        case PassKind::AccelBuildTLAS: return "ACCEL_BUILD_TLAS";
        case PassKind::AccelBuildBLAS: return "ACCEL_BUILD_BLAS";
        default: return "UNKNOWN";
    }
}

void BenchmarkController::Init(const ModConfig& cfg,
                               const std::string& gpu_name,
                               uint32_t driver_version,
                               uint32_t api_version,
                               float timestamp_period_ns) {
    std::lock_guard<std::mutex> lk(mutex_);
    cfg_ = cfg;
    gpu_name_ = gpu_name;
    driver_version_ = driver_version;
    api_version_ = api_version;
    timestamp_period_ns_ = timestamp_period_ns;
    profiling_active_.store(cfg.enable_gpu_timestamps && cfg.always_profile, std::memory_order_relaxed);
}

bool BenchmarkController::IsProfilingActive() const {
    return profiling_active_.load(std::memory_order_relaxed);
}

void BenchmarkController::PlayBeepAsync(int freq_hz, int duration_ms, int count) {
    if (!cfg_.audio_feedback) return;
    std::thread([freq_hz, duration_ms, count]() {
        for (int i = 0; i < count; ++i) {
            Beep(static_cast<DWORD>(freq_hz), static_cast<DWORD>(duration_ms));
            if (i + 1 < count) Sleep(50);
        }
    }).detach();
}

void BenchmarkController::CaptureReferenceScreenshotAsync(const std::string& bmp_path) {
    if (!cfg_.capture_screenshot) return;
    HWND fg = GetForegroundWindow();
    std::thread([fg, bmp_path]() {
        SaveWindowScreenshotBmp(fg, bmp_path);
    }).detach();
}

void BenchmarkController::StartRunLocked() {
    current_run_id_ = MakeTimestamp() + "_" + SanitizeLabel(cfg_.label);
    std::filesystem::path dir = std::filesystem::path(cfg_.output_dir) / "benchmarks" / current_run_id_;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    current_run_dir_ = dir.string();

    frames_.clear();
    frames_.reserve(static_cast<size_t>(cfg_.measure_frames));
    frame_id_to_index_.clear();
    pass_aggs_.clear();

    warmup_remaining_ = cfg_.warmup_frames;
    drain_remaining_ = 8; // Wait up to 8 extra frames after recording to drain in-flight GPU queries

    if (warmup_remaining_ > 0) {
        state_ = State::Warmup;
    } else {
        state_ = State::Recording;
        CaptureReferenceScreenshotAsync((dir / "reference.bmp").string());
    }

    if (cfg_.enable_gpu_timestamps) {
        profiling_active_.store(true, std::memory_order_relaxed);
    }

    PlayBeepAsync(880, 90, 1);
}

bool BenchmarkController::OnPresent(double present_ms, uint64_t frame_id, bool* out_recording_active) {
    std::lock_guard<std::mutex> lk(mutex_);

    bool bench_down = (cfg_.hotkey_vk > 0) && ((GetAsyncKeyState(cfg_.hotkey_vk) & 0x8000) != 0);
    bool dump_down = (cfg_.dump_hotkey_vk > 0) && ((GetAsyncKeyState(cfg_.dump_hotkey_vk) & 0x8000) != 0);

    bool bench_pressed = bench_down && !prev_bench_key_down_;
    bool dump_pressed = dump_down && !prev_dump_key_down_;
    prev_bench_key_down_ = bench_down;
    prev_dump_key_down_ = dump_down;

    if (bench_pressed) {
        if (state_ == State::Idle) {
            StartRunLocked();
        } else if (state_ == State::Recording && frames_.size() >= 10) {
            // Early manual stop
            state_ = State::DrainingGpu;
            drain_remaining_ = 6;
        }
    }

    switch (state_) {
        case State::Idle:
            break;

        case State::Warmup:
            if (warmup_remaining_ > 0) {
                warmup_remaining_--;
            }
            if (warmup_remaining_ <= 0) {
                state_ = State::Recording;
                CaptureReferenceScreenshotAsync(
                    (std::filesystem::path(current_run_dir_) / "reference.bmp").string());
            }
            break;

        case State::Recording: {
            FrameRecord rec;
            rec.frame_idx = static_cast<uint32_t>(frames_.size());
            rec.present_ms = present_ms;
            size_t idx = frames_.size();
            frames_.push_back(rec);
            frame_id_to_index_[frame_id] = idx;

            if (static_cast<int>(frames_.size()) >= cfg_.measure_frames) {
                state_ = State::DrainingGpu;
                drain_remaining_ = 8;
            }
            break;
        }

        case State::DrainingGpu:
            drain_remaining_--;
            if (drain_remaining_ <= 0) {
                FinalizeRunLocked();
                state_ = State::Idle;
                profiling_active_.store(cfg_.enable_gpu_timestamps && cfg_.always_profile,
                                        std::memory_order_relaxed);
                PlayBeepAsync(1320, 80, 2);
            }
            break;
    }

    if (out_recording_active) {
        *out_recording_active = (state_ == State::Warmup || state_ == State::Recording);
    }
    return dump_pressed;
}

void BenchmarkController::OnGpuFrameResults(uint64_t frame_id, const std::vector<GpuPassSample>& samples) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (state_ != State::Recording && state_ != State::DrainingGpu) return;

    auto it = frame_id_to_index_.find(frame_id);
    if (it == frame_id_to_index_.end()) return;

    FrameRecord& rec = frames_[it->second];
    for (const auto& s : samples) {
        if (s.gpu_ms < 0.0 || s.gpu_ms > 5000.0) continue; // Ignore bogus/wrapped timestamps

        switch (s.kind) {
            case PassKind::TraceRays:
                rec.trace_rays_ms += s.gpu_ms;
                rec.gpu_rt_total_ms += s.gpu_ms;
                rec.trace_rays_calls++;
                break;
            case PassKind::RayQueryCompute:
                rec.rayquery_compute_ms += s.gpu_ms;
                rec.gpu_rt_total_ms += s.gpu_ms;
                rec.rayquery_calls++;
                break;
            case PassKind::OtherCompute:
                rec.other_compute_ms += s.gpu_ms;
                rec.other_compute_calls++;
                break;
            case PassKind::AccelBuildTLAS:
                rec.accel_build_ms += s.gpu_ms;
                rec.gpu_rt_total_ms += s.gpu_ms;
                rec.accel_builds++;
                rec.tlas_instances += s.tlas_instances;
                break;
            case PassKind::AccelBuildBLAS:
                rec.accel_build_ms += s.gpu_ms;
                rec.gpu_rt_total_ms += s.gpu_ms;
                rec.accel_builds++;
                break;
        }

        std::string key = std::string(PassKindName(s.kind)) + "|" + Hex64(s.pipeline_hash);
        auto& agg = pass_aggs_[key];
        if (agg.calls == 0) {
            agg.kind = s.kind;
            agg.pipeline_hash = s.pipeline_hash;
            agg.shader_hashes = s.shader_hashes;
        }
        agg.calls++;
        agg.total_gpu_ms += s.gpu_ms;
        if (s.gpu_ms > agg.max_gpu_ms) agg.max_gpu_ms = s.gpu_ms;
        agg.sum_dim_x += s.dim_x;
        agg.sum_dim_y += s.dim_y;
        agg.sum_dim_z += s.dim_z;
    }
}

void BenchmarkController::FinalizeRunLocked() {
    if (frames_.empty()) return;

    std::filesystem::path dir(current_run_dir_);

    // 1. Write frames.csv
    {
        std::ofstream f(dir / "frames.csv");
        f << "frame_idx,present_ms,gpu_rt_total_ms,trace_rays_ms,rayquery_compute_ms,"
             "other_compute_ms,accel_build_ms,trace_rays_calls,rayquery_calls,"
             "other_compute_calls,accel_builds,tlas_instances\n";
        f << std::fixed << std::setprecision(4);
        for (const auto& r : frames_) {
            f << r.frame_idx << ","
              << r.present_ms << ","
              << r.gpu_rt_total_ms << ","
              << r.trace_rays_ms << ","
              << r.rayquery_compute_ms << ","
              << r.other_compute_ms << ","
              << r.accel_build_ms << ","
              << r.trace_rays_calls << ","
              << r.rayquery_calls << ","
              << r.other_compute_calls << ","
              << r.accel_builds << ","
              << r.tlas_instances << "\n";
        }
    }

    // 2. Write passes.csv sorted by total GPU ms descending
    std::vector<PassAggregate> sorted_passes;
    sorted_passes.reserve(pass_aggs_.size());
    for (const auto& kv : pass_aggs_) sorted_passes.push_back(kv.second);
    std::sort(sorted_passes.begin(), sorted_passes.end(),
              [](const PassAggregate& a, const PassAggregate& b) {
                  return a.total_gpu_ms > b.total_gpu_ms;
              });

    const double n_frames = static_cast<double>(frames_.size());
    {
        std::ofstream p(dir / "passes.csv");
        p << "pass_type,pipeline_hash,shader_hashes,calls,total_gpu_ms,avg_ms_per_frame,avg_ms_per_call,max_call_ms,avg_dim_x,avg_dim_y,avg_dim_z\n";
        p << std::fixed << std::setprecision(4);
        for (const auto& agg : sorted_passes) {
            double avg_call = agg.calls ? (agg.total_gpu_ms / static_cast<double>(agg.calls)) : 0.0;
            double avg_frame = agg.total_gpu_ms / n_frames;
            double dx = agg.calls ? (static_cast<double>(agg.sum_dim_x) / static_cast<double>(agg.calls)) : 0.0;
            double dy = agg.calls ? (static_cast<double>(agg.sum_dim_y) / static_cast<double>(agg.calls)) : 0.0;
            double dz = agg.calls ? (static_cast<double>(agg.sum_dim_z) / static_cast<double>(agg.calls)) : 0.0;
            p << PassKindName(agg.kind) << ","
              << Hex64(agg.pipeline_hash) << ","
              << "\"" << agg.shader_hashes << "\","
              << agg.calls << ","
              << agg.total_gpu_ms << ","
              << avg_frame << ","
              << avg_call << ","
              << agg.max_gpu_ms << ","
              << dx << "," << dy << "," << dz << "\n";
        }
    }

    // 3. Compute aggregate statistics and write summary.json
    std::vector<double> present_ms_vals;
    present_ms_vals.reserve(frames_.size());
    double sum_present = 0.0, sum_rt = 0.0, sum_tr = 0.0, sum_rq = 0.0, sum_oc = 0.0, sum_ab = 0.0;
    double sum_tlas = 0.0;
    for (const auto& r : frames_) {
        present_ms_vals.push_back(r.present_ms);
        sum_present += r.present_ms;
        sum_rt += r.gpu_rt_total_ms;
        sum_tr += r.trace_rays_ms;
        sum_rq += r.rayquery_compute_ms;
        sum_oc += r.other_compute_ms;
        sum_ab += r.accel_build_ms;
        sum_tlas += static_cast<double>(r.tlas_instances);
    }

    double avg_present = sum_present / n_frames;
    double avg_fps = (avg_present > 0.0) ? (1000.0 / avg_present) : 0.0;
    double p50 = Percentile(present_ms_vals, 50.0);
    double p95 = Percentile(present_ms_vals, 95.0);
    double p99 = Percentile(present_ms_vals, 99.0);
    double p99_9 = Percentile(present_ms_vals, 99.9);
    double fps_1pct = (p99 > 0.0) ? (1000.0 / p99) : 0.0;
    double fps_0_1pct = (p99_9 > 0.0) ? (1000.0 / p99_9) : 0.0;

    {
        std::ofstream j(dir / "summary.json");
        j << std::fixed << std::setprecision(4);
        j << "{\n"
          << "  \"run_id\": \"" << JsonEscape(current_run_id_) << "\",\n"
          << "  \"label\": \"" << JsonEscape(cfg_.label) << "\",\n"
          << "  \"gpu_name\": \"" << JsonEscape(gpu_name_) << "\",\n"
          << "  \"driver_version\": " << driver_version_ << ",\n"
          << "  \"api_version\": " << api_version_ << ",\n"
          << "  \"timestamp_period_ns\": " << timestamp_period_ns_ << ",\n"
          << "  \"config_hash\": \"" << JsonEscape(cfg_.config_hash) << "\",\n"
          << "  \"passthrough_mode\": " << (cfg_.passthrough_mode ? "true" : "false") << ",\n"
          << "  \"warmup_frames\": " << cfg_.warmup_frames << ",\n"
          << "  \"measure_frames\": " << frames_.size() << ",\n"
          << "  \"avg_fps\": " << avg_fps << ",\n"
          << "  \"avg_present_ms\": " << avg_present << ",\n"
          << "  \"p50_ms\": " << p50 << ",\n"
          << "  \"p95_ms\": " << p95 << ",\n"
          << "  \"p99_ms\": " << p99 << ",\n"
          << "  \"fps_1pct_low\": " << fps_1pct << ",\n"
          << "  \"fps_0_1pct_low\": " << fps_0_1pct << ",\n"
          << "  \"avg_gpu_rt_total_ms\": " << (sum_rt / n_frames) << ",\n"
          << "  \"avg_trace_rays_ms\": " << (sum_tr / n_frames) << ",\n"
          << "  \"avg_rayquery_compute_ms\": " << (sum_rq / n_frames) << ",\n"
          << "  \"avg_other_compute_ms\": " << (sum_oc / n_frames) << ",\n"
          << "  \"avg_accel_build_ms\": " << (sum_ab / n_frames) << ",\n"
          << "  \"avg_tlas_instances\": " << (sum_tlas / n_frames) << ",\n"
          << "  \"config_ini\": \"" << JsonEscape(cfg_.raw_ini) << "\"\n"
          << "}\n";
    }
}

} // namespace amdpt
