#include "SystemDeviceTests.h"
#include "TestTable.h"
#include "WasapiOutputTests.h"

#include <array>

int TestDefaultDevice();
int TestSystemOnDevice();

int main(const int argc, const char* const* const argv)
{
    ReportFailuresWithoutWindows();
    // VerifyAudio.ps1 runs each of these in a process of its own.
    constexpr std::array Tests{
        NamedTest{"default-device", &TestDefaultDevice},
        NamedTest{"system", &TestSystemOnDevice},
        NamedTest{"system-devices", &TestSystemDevices},
        NamedTest{"wasapi-output", &TestWasapiOutput},
    };
    return RunTests(Tests, argc, argv);
}
