#include "config.h"
#include "spirv_inspect.h"
#include "spirv_patch.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "Usage: test_spirv_patcher <in_shaders_dir> <out_patched_dir> <preset>\n"
                  << "Presets: opaque_bounces | firsthit_transl | skip_transl | clamp_dist | max_bounces | rchit_opaque | all\n";
        return 1;
    }

    fs::path in_dir(argv[1]);
    fs::path out_dir(argv[2]);
    std::string preset(argv[3]);

    amdpt::ModConfig cfg;
    if (preset == "opaque_bounces") {
        cfg.rgen_force_opaque_bounces = true;
    } else if (preset == "firsthit_transl") {
        cfg.rgen_terminate_first_hit_translucent = true;
    } else if (preset == "skip_transl") {
        cfg.rgen_skip_translucent_rays = true;
    } else if (preset == "clamp_dist") {
        cfg.rgen_translucent_max_dist = 15.0f;
        cfg.rgen_bounce_max_dist = 45.0f;
    } else if (preset == "max_bounces") {
        cfg.rgen_max_trace_calls = 5;
    } else if (preset == "rchit_opaque") {
        cfg.rchit_rq_force_opaque = true;
        cfg.comp_rq_force_opaque = true;
    } else if (preset == "all") {
        cfg.rgen_force_opaque_bounces = true;
        cfg.rgen_terminate_first_hit_translucent = true;
        cfg.rgen_cull_backface = true;
        cfg.rgen_translucent_max_dist = 15.0f;
        cfg.rgen_bounce_max_dist = 25.0f;
        cfg.rgen_secondary_bounce_max_dist = 12.0f;
        cfg.rgen_max_trace_calls = 5;
        cfg.rchit_rq_force_opaque = true;
        cfg.rchit_rq_cull_backface = true;
        cfg.rchit_rq_max_dist = 25.0f;
        cfg.comp_rq_force_opaque = true;
        cfg.comp_rq_cull_backface = true;
        cfg.comp_rq_max_dist = 30.0f;
    } else if (preset == "p3_aggressive") {
        cfg.rgen_force_opaque_bounces = true;
        cfg.rgen_terminate_first_hit_translucent = true;
        cfg.rgen_cull_backface = true;
        cfg.rgen_bounce_max_dist = 18.0f;
        cfg.rgen_secondary_bounce_max_dist = 8.0f;
        cfg.rgen_max_trace_calls = 1;
        cfg.rchit_rq_force_opaque = true;
        cfg.rchit_rq_cull_backface = true;
        cfg.rchit_rq_max_dist = 18.0f;
        cfg.comp_rq_force_opaque = true;
        cfg.comp_rq_cull_backface = true;
        cfg.comp_rq_max_dist = 20.0f;
    } else {
        std::cerr << "Unknown preset: " << preset << "\n";
        return 1;
    }

    fs::create_directories(out_dir);

    int total = 0;
    int patched = 0;
    for (const auto& entry : fs::directory_iterator(in_dir)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".spv") continue;
        total++;

        std::ifstream in(entry.path(), std::ios::binary | std::ios::ate);
        auto sz = static_cast<size_t>(in.tellg());
        in.seekg(0);
        std::vector<uint32_t> words(sz / 4);
        in.read(reinterpret_cast<char*>(words.data()), static_cast<std::streamsize>(sz));

        amdpt::SpirvInfo info = amdpt::InspectSpirv(words.data(), sz);
        std::vector<uint32_t> out_words;
        amdpt::SpirvPatchStats st = amdpt::PatchSpirvModule(words.data(), sz, info, cfg, out_words);
        if (st.modified) {
            patched++;
            fs::path dst = out_dir / entry.path().filename();
            std::ofstream out(dst, std::ios::binary);
            out.write(reinterpret_cast<const char*>(out_words.data()),
                      static_cast<std::streamsize>(out_words.size() * 4));
        }
    }

    std::cout << "Preset '" << preset << "': scanned=" << total << " patched=" << patched << "\n";
    return 0;
}
