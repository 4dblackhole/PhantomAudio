// The System as a program uses it, through PhantomAudio.h alone, on this PC's default device. Nothing is played.
#include "PhantomAudio.h"

#include "TestTable.h"

#include <chrono>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace PhantomAudio;

namespace
{
    void Keep(void* const context, const char* const record)
    {
        static_cast<std::vector<std::string>*>(context)->emplace_back(record);
    }
} // namespace

int TestSystemOnDevice()
{
    Checks check;
    System system;
    const Result started = system.Start(Config{});
    if (started.failure != nullptr)
    {
        std::cout << "This PC has no playback device that opens (" << started.failure << "); the test was skipped.\n";
        return 0;
    }
    const StreamInfo stream = system.Stream();
    check(stream.kind == OutputKind::Wasapi && stream.realTime, "Automatic plays through WASAPI");
    check(system.RequestedOutput() == OutputKind::Automatic && system.RequestedSampleRate() == DeviceRate, "the requests stay as they were made");
    check(system.DeviceCount() >= 1 && stream.device == 0, "the default device is in use and first in the list");
    const DeviceInfo device = system.Device(stream.device);
    check(device.name != nullptr && device.sampleRate > 0 && device.channels > 0, "the device in use is described");
    check(system.Device(system.DeviceCount()).name == nullptr, "an index outside the list names no device");

    const std::uint64_t before = system.Clock();
    for (int update = 0; update < 100; ++update)
    {
        system.Update();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    check(system.Clock() > before && system.OutputLatencyFrames() > 0, "the device moves the clock and tells its latency");

    std::vector<std::string> records;
    system.TakeRecords(&Keep, &records);
    bool told = false;
    for (const std::string& record : records)
    {
        std::cout << "  " << record << '\n';
        told = told || record.find("audio: playing on ") != std::string::npos;
    }
    check(told, "the records say what plays");
    std::cout << "  " << (device.name != nullptr ? device.name : "?") << ", blocks of " << stream.blockFrames << " at " << stream.sampleRate << " Hz, latency "
              << system.OutputLatencyFrames() << " frames\n";
    return check.Failures();
}
