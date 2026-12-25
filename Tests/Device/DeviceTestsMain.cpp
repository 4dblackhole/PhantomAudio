#include "TestTable.h"

#include <array>

int TestDefaultDevice();

int main(const int argc, const char* const* const argv)
{
    ReportFailuresWithoutWindows();
    // VerifyAudio.ps1 runs each of these in a process of its own.
    constexpr std::array Tests{
        NamedTest{"default-device", &TestDefaultDevice},
    };
    return RunTests(Tests, argc, argv);
}
