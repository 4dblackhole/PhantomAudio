#include "SystemDeviceTests.h"
#include "TestTable.h"
#include "WasapiOutputTests.h"

#include <array>
#include <cstdlib>
#include <string_view>

int TestDefaultDevice();
int TestDeviceClock();
// `device-clock <seconds>`: the same test for longer, to see how a device's clock runs over minutes.
int RunDeviceClockFor(int seconds);
int TestSystemOnDevice();

int main(const int argc, const char* const* const argv)
{
    ReportFailuresWithoutWindows();
    // VerifyAudio.ps1 runs each of these in a process of its own.
    if (argc == 3 && std::string_view(argv[1]) == "device-clock")
        return RunDeviceClockFor(std::atoi(argv[2])) == 0 ? 0 : 1;
    constexpr std::array Tests{
        NamedTest{"default-device", &TestDefaultDevice},
        NamedTest{"device-clock", &TestDeviceClock},
        NamedTest{"system", &TestSystemOnDevice},
        NamedTest{"system-devices", &TestSystemDevices},
        NamedTest{"wasapi-output", &TestWasapiOutput},
    };
    return RunTests(Tests, argc, argv);
}
