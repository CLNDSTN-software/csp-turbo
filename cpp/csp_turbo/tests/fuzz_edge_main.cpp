// Standalone driver for tests/fuzz_edge_tests.hpp (fast iteration without the full csp_turbo_tests.exe build).
//   fuzz_edge.exe            fast pass (x1)
//   fuzz_edge.exe --heavy    10x iterations
//   fuzz_edge.exe --seed N   another master seed
#include "pch.hpp"
#include "pw_block_render.hpp"
#include "hook_x64.hpp"
#include "worker_pool.hpp"
#include "composite_tile_cache.hpp"
#include "redo_recovery_turbo.hpp"
#include "gpu_playback_renderer.hpp"
#include "smooth_viewport.hpp"
#include "vertical_panel_dock.hpp"
#include "timeline_view_memory.hpp"
#include "dock_header_double_tap.hpp"
#include "timeline_gpu/timeline_gpu.hpp"

#include "fuzz_edge_tests.hpp"

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    uint32_t mult = 1u;
    uint64_t seed = 0xC5B7F00DD15EA5EULL;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--heavy") == 0) mult = 10u;
        if (std::strcmp(argv[i], "--seed") == 0 && i + 1 < argc) seed = std::strtoull(argv[++i], nullptr, 0);
    }
    const int f = fuzz_edge::run_fuzz_edge_tests(mult, seed);
    std::printf(f == 0 ? "ALL FUZZ TESTS PASSED\n" : "FUZZ: %d failures\n", f);
    return f == 0 ? 0 : 1;
}
