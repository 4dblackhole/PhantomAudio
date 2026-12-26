#include "AudioMixerTests.h"
#include "AudioOutputTests.h"
#include "ClockPaceTests.h"
#include "DeviceSampleWriterTests.h"
#include "ExclusiveOutputTests.h"
#include "PcmWindowTests.h"
#include "SharedBufferTimelineTests.h"
#include "TestTable.h"

#include <array>

int TestContractFailure();
int TestEffects();
int TestPublicHeader();
int TestStreams();
int TestSupport();
int TestSystem();
// The child process of TestContractFailure: breaks a contract and does not return, or returns without having broken one.
int RunContractChild(std::string_view kind);

int main(const int argc, const char* const* const argv)
{
    ReportFailuresWithoutWindows();
    if (argc == 3 && std::string_view(argv[1]) == "--contract-child")
        return RunContractChild(argv[2]);
    constexpr std::array Tests{
        NamedTest{"clock-pace", &TestClockPace},
        NamedTest{"contract-failure", &TestContractFailure},
        NamedTest{"device-sample-writer", &TestDeviceSampleWriter},
        NamedTest{"effects", &TestEffects},
        NamedTest{"exclusive-output", &TestExclusiveOutput},
        NamedTest{"mixer", &TestAudioMixer},
        NamedTest{"mixer-stress", &TestAudioMixerStress},
        NamedTest{"outputs", &TestAudioOutputs},
        NamedTest{"pcm-window", &TestPcmWindow},
        NamedTest{"public-header", &TestPublicHeader},
        NamedTest{"shared-buffer-timeline", &TestSharedBufferTimeline},
        NamedTest{"streams", &TestStreams},
        NamedTest{"support", &TestSupport},
        NamedTest{"system", &TestSystem},
    };
    return RunTests(Tests, argc, argv);
}
