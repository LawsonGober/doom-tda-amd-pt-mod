#include "config.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace amdpt {

namespace {

std::string Trim(std::string s) {
    auto not_space = [](unsigned char ch) { return !std::isspace(ch); };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
    s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
    return s;
}

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string GetEnvString(const char* name) {
    char buf[4096];
    DWORD n = GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
    if (n == 0 || n >= sizeof(buf)) return {};
    return std::string(buf, n);
}

std::string GetDllDirectory() {
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&GetDllDirectory), &mod)) {
        char path[MAX_PATH];
        DWORD len = GetModuleFileNameA(mod, path, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            return std::filesystem::path(path).parent_path().string();
        }
    }
    return ".";
}

bool ParseBool(const std::string& v) {
    std::string l = ToLower(v);
    return (l == "1" || l == "true" || l == "yes" || l == "on");
}

int ParseInt(const std::string& v, int fallback) {
    try {
        return std::stoi(v, nullptr, 0);
    } catch (...) {
        return fallback;
    }
}

float ParseFloat(const std::string& v, float fallback) {
    try {
        return std::stof(v);
    } catch (...) {
        return fallback;
    }
}

} // namespace

uint64_t Fnv1a64(const void* data, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string Hex64(uint64_t value) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
    return std::string(buf);
}

ModConfig LoadConfig() {
    ModConfig cfg;

    // Identify host process so implicit layer ONLY activates for DOOMTheDarkAges.exe
    char exe_path[MAX_PATH] = {};
    DWORD exe_len = GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
    if (exe_len > 0 && exe_len < MAX_PATH) {
        cfg.host_process_name = std::filesystem::path(exe_path).filename().string();
    }
    std::string host_lower = ToLower(cfg.host_process_name);
    std::string force_env = GetEnvString("AMD_PT_MOD_FORCE_ENABLE");
    bool force_enable = (!force_env.empty() && ParseBool(force_env));
    cfg.target_process_matched = (host_lower == "doomthedarkages.exe") || force_enable;
    if (!cfg.target_process_matched) {
        cfg.enabled = false;
        cfg.passthrough_mode = true;
        return cfg;
    }

    std::string dll_dir = GetDllDirectory();
    std::filesystem::path default_root = std::filesystem::path(dll_dir).parent_path();

    cfg.output_dir = GetEnvString("AMD_PT_MOD_OUT");
    if (cfg.output_dir.empty()) {
        cfg.output_dir = default_root.string();
    }

    cfg.config_path = GetEnvString("AMD_PT_MOD_CONFIG");
    if (cfg.config_path.empty()) {
        cfg.config_path = (default_root / "amd_pt_mod.ini").string();
    }

    std::ifstream in(cfg.config_path);
    if (in.is_open()) {
        std::ostringstream raw;
        raw << in.rdbuf();
        cfg.raw_ini = raw.str();

        std::istringstream lines(cfg.raw_ini);
        std::string line;
        std::string section;
        while (std::getline(lines, line)) {
            size_t comment_pos = line.find_first_of(";#");
            if (comment_pos != std::string::npos) {
                line = line.substr(0, comment_pos);
            }
            line = Trim(line);
            if (line.empty()) continue;

            if (line.front() == '[' && line.back() == ']') {
                section = ToLower(Trim(line.substr(1, line.size() - 2)));
                continue;
            }

            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = ToLower(Trim(line.substr(0, eq)));
            std::string val = Trim(line.substr(eq + 1));

            if (section == "general") {
                if (key == "enabled") cfg.enabled = ParseBool(val);
                else if (key == "passthrough_mode") cfg.passthrough_mode = ParseBool(val);
                else if (key == "log_level") cfg.log_level = ParseInt(val, cfg.log_level);
                else if (key == "startup_beep") cfg.startup_beep = ParseBool(val);
            } else if (section == "dumper") {
                if (key == "dump_rt_shaders") cfg.dump_rt_shaders = ParseBool(val);
                else if (key == "dump_all_compute_shaders") cfg.dump_all_compute_shaders = ParseBool(val);
                else if (key == "dump_all_shaders") cfg.dump_all_shaders = ParseBool(val);
            } else if (section == "profiler") {
                if (key == "enable_gpu_timestamps") cfg.enable_gpu_timestamps = ParseBool(val);
                else if (key == "always_profile") cfg.always_profile = ParseBool(val);
                else if (key == "profile_all_compute") cfg.profile_all_compute = ParseBool(val);
            } else if (section == "benchmark") {
                if (key == "label") cfg.label = val;
                else if (key == "hotkey_vk") cfg.hotkey_vk = ParseInt(val, cfg.hotkey_vk);
                else if (key == "dump_hotkey_vk") cfg.dump_hotkey_vk = ParseInt(val, cfg.dump_hotkey_vk);
                else if (key == "warmup_frames") cfg.warmup_frames = std::max(0, ParseInt(val, cfg.warmup_frames));
                else if (key == "measure_frames") cfg.measure_frames = std::max(10, ParseInt(val, cfg.measure_frames));
                else if (key == "capture_screenshot") cfg.capture_screenshot = ParseBool(val);
                else if (key == "audio_feedback") cfg.audio_feedback = ParseBool(val);
            } else if (section == "patches") {
                if (key == "force_wave32_compute") cfg.force_wave32_compute = ParseInt(val, 0);
                else if (key == "wave32_blocklist") cfg.wave32_blocklist = ToLower(val);
                else if (key == "rgen_force_opaque_bounces") cfg.rgen_force_opaque_bounces = ParseBool(val);
                else if (key == "rgen_terminate_first_hit_translucent") cfg.rgen_terminate_first_hit_translucent = ParseBool(val);
                else if (key == "rgen_skip_translucent_rays") cfg.rgen_skip_translucent_rays = ParseBool(val);
                else if (key == "rgen_cull_backface") cfg.rgen_cull_backface = ParseBool(val);
                else if (key == "rgen_translucent_max_dist") cfg.rgen_translucent_max_dist = std::max(0.0f, ParseFloat(val, 0.0f));
                else if (key == "rgen_bounce_max_dist") cfg.rgen_bounce_max_dist = std::max(0.0f, ParseFloat(val, 0.0f));
                else if (key == "rgen_secondary_bounce_max_dist") cfg.rgen_secondary_bounce_max_dist = std::max(0.0f, ParseFloat(val, 0.0f));
                else if (key == "rgen_max_trace_calls") cfg.rgen_max_trace_calls = std::max(0, ParseInt(val, 0));
                else if (key == "rchit_rq_force_opaque") cfg.rchit_rq_force_opaque = ParseBool(val);
                else if (key == "rchit_rq_cull_backface") cfg.rchit_rq_cull_backface = ParseBool(val);
                else if (key == "rchit_rq_max_dist") cfg.rchit_rq_max_dist = std::max(0.0f, ParseFloat(val, 0.0f));
                else if (key == "comp_rq_force_opaque") cfg.comp_rq_force_opaque = ParseBool(val);
                else if (key == "comp_rq_cull_backface") cfg.comp_rq_cull_backface = ParseBool(val);
                else if (key == "comp_rq_max_dist") cfg.comp_rq_max_dist = std::max(0.0f, ParseFloat(val, 0.0f));
                else if (key == "lowres_rt_frame_skip") cfg.lowres_rt_frame_skip = std::max(0, ParseInt(val, 0));
            }
        }
    }

    // Env overrides for quick scripted A/B runs
    std::string env_label = GetEnvString("AMD_PT_MOD_LABEL");
    if (!env_label.empty()) cfg.label = env_label;

    std::string env_pass = GetEnvString("AMD_PT_MOD_PASSTHROUGH");
    if (!env_pass.empty() && ParseBool(env_pass)) cfg.passthrough_mode = true;

    std::string env_nodump = GetEnvString("AMD_PT_MOD_NODUMP");
    if (!env_nodump.empty() && ParseBool(env_nodump)) {
        cfg.dump_rt_shaders = false;
        cfg.dump_all_compute_shaders = false;
        cfg.dump_all_shaders = false;
    }

    // Canonical hash over effective config fields
    std::ostringstream canonical;
    canonical << cfg.enabled << "|" << cfg.passthrough_mode << "|"
              << cfg.enable_gpu_timestamps << "|" << cfg.profile_all_compute << "|"
              << cfg.warmup_frames << "|" << cfg.measure_frames << "|"
              << cfg.force_wave32_compute << "|" << cfg.wave32_blocklist << "|"
              << cfg.rgen_force_opaque_bounces << "|"
              << cfg.rgen_terminate_first_hit_translucent << "|"
              << cfg.rgen_skip_translucent_rays << "|"
              << cfg.rgen_cull_backface << "|"
              << cfg.rgen_translucent_max_dist << "|"
              << cfg.rgen_bounce_max_dist << "|"
              << cfg.rgen_secondary_bounce_max_dist << "|"
              << cfg.rgen_max_trace_calls << "|"
              << cfg.rchit_rq_force_opaque << "|"
              << cfg.rchit_rq_cull_backface << "|"
              << cfg.rchit_rq_max_dist << "|"
              << cfg.comp_rq_force_opaque << "|"
              << cfg.comp_rq_cull_backface << "|"
              << cfg.comp_rq_max_dist << "|"
              << cfg.lowres_rt_frame_skip;
    std::string canon_str = canonical.str();
    cfg.config_hash = Hex64(Fnv1a64(canon_str.data(), canon_str.size()));

    return cfg;
}

} // namespace amdpt
