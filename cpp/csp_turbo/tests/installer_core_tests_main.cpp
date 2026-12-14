// Standalone driver for installer_core_tests.hpp (built by build.ps1 -BuildInstaller, or by hand):
//   cl /nologo /std:c++20 /EHsc /W3 /MT /DUNICODE /D_UNICODE /DNOMINMAX
//      /Itests\installer_stub /Iinstaller tests\installer_core_tests_main.cpp
//      /link /SUBSYSTEM:CONSOLE shell32.lib ole32.lib advapi32.lib user32.lib bcrypt.lib version.lib cabinet.lib
// Every test works only inside a fresh folder under the user's temp directory.

#include "installer_core_tests.hpp"

#include <cstdio>
#include <cwchar>

int wmain(int argc, wchar_t** argv) {
    // Helper mode for the running-exe relocation test: stay alive for N ms, then exit.
    if (argc >= 3 && std::wcscmp(argv[1], L"--sleep-ms") == 0) {
        Sleep(static_cast<DWORD>(_wtoi(argv[2])));
        return 0;
    }
    std::string report;
    int rc = installer_core_tests::run_all(report);
    std::fwrite(report.data(), 1, report.size(), stdout);
    return rc;
}
