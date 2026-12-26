// WASAPI exclusive on this PC's default device, through PhantomAudio.h alone. It HOLDS THE DEVICE ALONE: while it runs
// no other program is heard on the device. So it is in no list and runs only when it is asked for by its own words:
//
//   PhantomAudio.Device.Tests.exe exclusive-device hold-the-device [device]
//
// `device` is a place in the device list it prints (0 is the system's default device, and the one without the word).
// Windows' volume for this program does not reach a device that is held alone, so the tone is made quiet here: 40 dB
// below full scale. It reports what it found and judges only what the library promises whatever the device.
#include "PhantomAudio.h"

#include "TestTable.h"

#include <chrono>
#include <cmath>
#include <iostream>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

using namespace PhantomAudio;

namespace
{
    constexpr int ToneRate = 48000;
    constexpr int ToneSeconds = 60;
    // 40 dB below full scale.
    constexpr double ToneLevel = 0.01;
    constexpr double ToneHertz = 440.0;

    void Print(void*, const char* const record)
    {
        std::cout << "  " << record << '\n';
    }

    [[nodiscard]] const char* NameOf(const OutputKind kind) noexcept
    {
        if (kind == OutputKind::WasapiExclusive)
            return "WASAPI exclusive";
        return kind == OutputKind::Wasapi ? "WASAPI shared" : "another output";
    }

    // Updates for a while, as a program's frames would, and prints what the System recorded.
    void RunFor(System& system, const int milliseconds)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
        while (std::chrono::steady_clock::now() < until)
        {
            system.Update();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        system.TakeRecords(&Print, nullptr);
    }

    void Report(const System& system, const char* const when)
    {
        const StreamInfo stream = system.Stream();
        const double milliseconds = stream.sampleRate > 0 ? 1000.0 * system.OutputLatencyFrames() / stream.sampleRate : 0.0;
        std::cout << "  " << when << ": " << NameOf(stream.kind) << ", " << stream.sampleRate << " Hz, blocks of " << stream.blockFrames
                  << " (takes " << stream.leastBlockFrames << " to " << stream.mostBlockFrames << ", its own " << stream.deviceBlockFrames
                  << "), latency " << system.OutputLatencyFrames() << " frames (" << milliseconds << " ms)\n";
    }
} // namespace

int RunExclusiveDevice(const int device)
{
    Checks check;
    std::vector<float> tone(static_cast<std::size_t>(ToneRate) * ToneSeconds * 2);
    for (std::size_t frame = 0; frame < tone.size() / 2; ++frame)
    {
        const double sample = ToneLevel * std::sin(2.0 * std::numbers::pi * ToneHertz * static_cast<double>(frame) / ToneRate);
        tone[frame * 2] = tone[frame * 2 + 1] = static_cast<float>(sample);
    }

    System system;
    Config config;
    config.output = OutputKind::WasapiExclusive;
    config.blockFrames = DeviceBlock;
    config.device = device;
    const Result started = system.Start(config);
    if (started.failure != nullptr)
    {
        std::cout << "No playback device opened, alone or shared (" << started.failure << ").\n";
        return 1;
    }
    for (int index = 0; index < system.DeviceCount(); ++index)
        std::cout << "  device " << index << ": " << system.Device(index).name << '\n';
    const Made<SoundId> sound = system.CreateSound(PcmMemory{.samples = tone.data(), .frames = tone.size() / 2, .channels = 2, .sampleRate = ToneRate});
    const Made<VoiceId> voice = sound.failure == nullptr ? system.Play(sound.id, VoiceStart{}) : Made<VoiceId>{};
    check(sound.failure == nullptr && voice.failure == nullptr, "the quiet tone plays");
    RunFor(system, 2000);
    Report(system, "asked for alone, the device's own block");
    check(system.RequestedOutput() == OutputKind::WasapiExclusive, "the request stays");
    const bool held = system.Stream().kind == OutputKind::WasapiExclusive;
    if (!held)
    {
        std::cout << "The device could not be held alone on this PC; WASAPI shared plays in its place (see the record above).\n";
        system.Shutdown();
        return check.Failures();
    }

    const StreamInfo own = system.Stream();
    const std::uint64_t clock = system.Clock();
    check(own.blockFrames == own.deviceBlockFrames && own.leastBlockFrames <= own.mostBlockFrames, "the device's own block opened, and its lengths are told");
    // The shortest block, and back. The tone goes on and the clock with it.
    check(system.SetBlockFrames(own.leastBlockFrames).failure == nullptr, "the shortest block is taken");
    RunFor(system, 3000);
    Report(system, "its shortest block");
    check(system.Stream().kind == OutputKind::WasapiExclusive, "the device is still held alone");
    check(system.SetBlockFrames(DeviceBlock).failure == nullptr, "its own block again");
    RunFor(system, 1000);

    // Let go and taken again, as a game does when its window goes behind and comes back.
    check(system.SetExclusiveHeld(false).failure == nullptr && system.Stream().kind == OutputKind::Wasapi, "let go, shared plays");
    RunFor(system, 2000);
    Report(system, "let go");
    check(system.SetExclusiveHeld(true).failure == nullptr, "taking it again is no failure");
    RunFor(system, 2000);
    Report(system, "taken again");
    check(system.Stream().kind == OutputKind::WasapiExclusive, "the device is held alone again");

    // Ten seconds held alone: the records tell every period that went unanswered.
    RunFor(system, 10000);
    Report(system, "after ten seconds");
    check(system.IsPlaying(voice.id) && system.Clock() > clock, "the tone and the clock went on through all of it");
    check(system.SetOutput(OutputKind::Wasapi).failure == nullptr && system.Stream().kind == OutputKind::Wasapi, "back to shared by request");
    RunFor(system, 500);
    system.Shutdown();
    return check.Failures();
}
