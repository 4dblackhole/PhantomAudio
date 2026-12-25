#include "AudioMixerTests.h"
#include "TestTable.h"

#include <array>

int TestContractFailure();
int TestPublicHeader();
int TestSupport();
// The child process of TestContractFailure: breaks a contract and does not return, or returns without having broken one.
int RunContractChild(std::string_view kind);

int main(const int argc, const char* const* const argv)
{
    ReportFailuresWithoutWindows();
    if (argc == 3 && std::string_view(argv[1]) == "--contract-child")
        return RunContractChild(argv[2]);
    constexpr std::array Tests{
        NamedTest{"contract-failure", &TestContractFailure},
        NamedTest{"mixer", &TestAudioMixer},
        NamedTest{"mixer-stress", &TestAudioMixerStress},
        NamedTest{"public-header", &TestPublicHeader},
        NamedTest{"support", &TestSupport},
    };
    return RunTests(Tests, argc, argv);
}
