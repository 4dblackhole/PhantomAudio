#include "TestTable.h"
#include "WasapiOutputTests.h"

#include <array>

int TestDefaultDevice();

int main(const int argc, const char* const* const argv)
{
    ReportFailuresWithoutWindows();
    // VerifyAudio.ps1 runs each of these in a process of its own.
    constexpr std::array Tests{
        NamedTest{"default-device", &TestDefaultDevice},
        NamedTest{"wasapi-output", &TestWasapiOutput},
    };
    return RunTests(Tests, argc, argv);
}
