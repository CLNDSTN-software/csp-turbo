// Standalone driver for tests/smart_fill_freehand_tests.hpp (fast iteration without the full csp_turbo_tests.exe build).
//   smart_fill_freehand.exe            F1-F22 (timing reported, not asserted)
//   smart_fill_freehand.exe --bench    also asserts the F21 raster timing target (Release /O2 builds only)
#include "pch.hpp"
#include "smart_fill_freehand_tests.hpp"

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    bool bench = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bench") == 0) bench = true;
    }
    const int f = smart_fill_freehand_tests::run_smart_fill_freehand_tests(bench);
    std::printf(f == 0 ? "ALL SMART FILL FREEHAND TESTS PASSED\n" : "SMART FILL FREEHAND: %d failures\n", f);
    return f == 0 ? 0 : 1;
}
