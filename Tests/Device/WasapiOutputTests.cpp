#include "WasapiOutputTests.h"
#include "AudioResults.h"
#include "Output/AudioOutput.h"
#include "Output/Wasapi/WasapiSharedOutput.h"
#include "Support/ComApartment.h"
#include "Support/UniqueHandle.h"

#include <Windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <crtdbg.h>
#include <mmdeviceapi.h>
#include <objbase.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "avrt.lib")

using namespace PhantomAudio;

namespace
{
    constexpr int StandstillMilliseconds = 170;
    constexpr int Standstills = 8;
    constexpr int OpenCloseRounds = 100;
    // Of the source's timeline against the time its frames are heard, over a whole run.
    constexpr double MaximumDriftMilliseconds = 1.5;
    // Runs that another program's stream disturbed before the test gives up. Windows keeps a period for ten seconds
    // after the stream that wanted it, so a run of a few seconds seldom sees two changes.
    constexpr int MaximumDisturbedRuns = 5;

    int failureCount = 0;

    void Check(const bool condition, const std::string& description)
    {
        if (!condition)
        {
            ++failureCount;
            std::cerr << "FAILED: " << description << '\n';
        }
    }

    std::int64_t Now()
    {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        return counter.QuadPart;
    }

    double Milliseconds(const std::int64_t counters)
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return static_cast<double>(counters) * 1000.0 / static_cast<double>(frequency.QuadPart);
    }

    // The CRT's allocations on the output's thread (Debug builds only).
    std::atomic<DWORD> watchedThread{};
    std::atomic<int> watchedAllocations{};
#if defined(_DEBUG)
    int CountAllocation(int, void*, size_t, int, long, const unsigned char*, int)
    {
        if (GetCurrentThreadId() == watchedThread.load(std::memory_order_relaxed))
            ++watchedAllocations;
        return TRUE;
    }
#endif

    struct HeardBlock
    {
        // The source's clock at the block's first frame, after the skipped frames.
        std::uint64_t clock{};
        std::uint64_t skippedFrames{};
        std::uint32_t frames{};
        std::uint32_t latencyFrames{};
        std::int64_t counter{};
    };

    // A quiet sine that follows the skipped frames as the mixer does, and keeps what it was asked for.
    class ToneSource final : public IAudioOutputSource
    {
    public:
        explicit ToneSource(const int sampleRate) : sampleRate_(sampleRate), blocks_(MaximumBlocks) {}

        void Render(const AudioOutputBlock& block) noexcept override
        {
            const std::size_t index = count_.load(std::memory_order_relaxed);
            if (index == 0)
            {
                threadId_.store(GetCurrentThreadId());
                DWORD task{};
                const bool joined = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task) != nullptr;
                inAudioClass_.store(!joined && GetLastError() == ERROR_THREAD_ALREADY_IN_TASK);
            }
            clock_ += block.skippedFrames;
            if (index < MaximumBlocks)
                blocks_[index] = {clock_, block.skippedFrames, block.frames, block.latencyFrames,
                                  block.performanceCounterTicks};
            for (std::uint32_t frame = 0; frame < block.frames; ++frame)
            {
                const double phase = static_cast<double>((clock_ + frame) % static_cast<std::uint64_t>(sampleRate_)) *
                                     ToneFrequency / sampleRate_;
                const auto sample = static_cast<float>(ToneAmplitude * std::sin(2.0 * std::numbers::pi * phase));
                block.samples[frame * std::size_t{AudioOutputChannels}] = sample;
                block.samples[frame * std::size_t{AudioOutputChannels} + 1] = sample;
            }
            clock_ += block.frames;
            if (const int milliseconds = sleep_.exchange(0); milliseconds > 0)
            {
                const std::int64_t begin = Now();
                Sleep(static_cast<DWORD>(milliseconds));
                slept_.store(Now() - begin);
            }
            count_.store(index + 1, std::memory_order_release);
        }

        // The next block takes this long to mix.
        void SleepInRender(const int milliseconds) { sleep_.store(milliseconds); }
        // How long the last sleep really was.
        [[nodiscard]] double SleptMilliseconds() const { return Milliseconds(slept_.load()); }
        [[nodiscard]] std::size_t Count() const { return count_.load(std::memory_order_acquire); }
        [[nodiscard]] std::span<const HeardBlock> Blocks() const
        {
            return std::span(blocks_).first(std::min(Count(), MaximumBlocks));
        }
        [[nodiscard]] DWORD ThreadId() const { return threadId_.load(); }
        [[nodiscard]] bool InAudioClass() const { return inAudioClass_.load(); }

    private:
        static constexpr std::size_t MaximumBlocks = 20'000;
        static constexpr double ToneFrequency = 440.0;
        static constexpr double ToneAmplitude = 0.03;

        int sampleRate_{};
        std::vector<HeardBlock> blocks_;
        std::uint64_t clock_{};
        std::atomic<std::size_t> count_{};
        std::atomic<int> sleep_{};
        std::atomic<std::int64_t> slept_{};
        std::atomic<DWORD> threadId_{};
        std::atomic<bool> inAudioClass_{};
    };

    // Stops the output's thread wherever it is, as a process that stands still does. Returns for how long.
    double SuspendThreadOf(const ToneSource& source)
    {
        const UniqueHandle thread(OpenThread(THREAD_SUSPEND_RESUME, FALSE, source.ThreadId()));
        if (!thread)
            return 0.0;
        const std::int64_t begin = Now();
        SuspendThread(thread.Get());
        Sleep(StandstillMilliseconds);
        ResumeThread(thread.Get());
        return Milliseconds(Now() - begin);
    }

    std::uint64_t SkippedIn(const std::span<const HeardBlock> blocks)
    {
        std::uint64_t skipped = 0;
        for (const HeardBlock& block : blocks)
            skipped += block.skippedFrames;
        return skipped;
    }

    // When each block is heard (its time plus its latency) against the source's clock: how far the two move apart.
    double HeardSpreadMilliseconds(const std::span<const HeardBlock> blocks, const int sampleRate)
    {
        const HeardBlock& first = blocks.front();
        double least = 0.0;
        double most = 0.0;
        for (const HeardBlock& block : blocks)
        {
            const double heard = Milliseconds(block.counter - first.counter) +
                                 (static_cast<double>(block.latencyFrames) - first.latencyFrames) * 1000.0 / sampleRate;
            const double clock = static_cast<double>(block.clock - first.clock) * 1000.0 / sampleRate;
            least = std::min(least, heard - clock);
            most = std::max(most, heard - clock);
        }
        return most - least;
    }

    // The frames Windows' audio engine takes from every stream of the default device at one tick now; empty when it
    // does not say. Any program that opens a small buffer changes it.
    std::optional<UINT32> EnginePeriod()
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IMMDeviceEnumerator> devices;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient3> client;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices))) ||
            FAILED(devices->GetDefaultAudioEndpoint(eRender, eConsole, &device)))
            return std::nullopt;
        if (FAILED(device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(client.GetAddressOf()))))
            return std::nullopt;
        WAVEFORMATEX* format{};
        UINT32 frames{};
        const HRESULT result = client->GetCurrentSharedModeEnginePeriod(&format, &frames);
        CoTaskMemFree(format);
        return SUCCEEDED(result) ? std::optional(frames) : std::nullopt;
    }

    struct StandstillRun
    {
        std::vector<std::string> failures;
        // Windows changed the engine's period meanwhile, which moves every playing stream by milliseconds: the run
        // says nothing about the output.
        bool disturbed{};
    };

    StandstillRun RunStandstills(IAudioOutput& output, const std::string& name, const AudioOutputRequest& request)
    {
        StandstillRun run;
        const auto check = [&](const bool condition, std::string description) {
            if (!condition)
                run.failures.push_back(std::move(description));
        };
        std::string error;
        const auto stream = Value(output.Open(request), error);
        check(stream.has_value(), name + ": opens (" + error + ")");
        if (!stream)
            return run;
        const double perMillisecond = stream->sampleRate / 1000.0;
        std::cout << name << ": " << stream->sampleRate << " Hz, block " << stream->blockFrames << ", buffer "
                  << stream->bufferFrames << " frames\n";
        check(stream->deviceIndex == 0, name + ": the default device is the list's first");
        check(!request.sampleRate || stream->sampleRate == *request.sampleRate, name + ": opens at the rate asked for");

        ToneSource source(stream->sampleRate);
        check(Done(output.Start(source), error), name + ": starts (" + error + ")");
        Sleep(300);
        check(source.Count() > 0, name + ": the source is asked for blocks");
        if (source.Count() == 0)
        {
            output.Close();
            return run;
        }
        check(source.InAudioClass(), name + ": the thread is in Windows' audio class");
        check(SkippedIn(source.Blocks()) == 0, name + ": nothing is skipped while it plays");
        check(std::ranges::all_of(source.Blocks(),
                                  [&](const HeardBlock& block) { return block.frames <= stream->blockFrames; }),
              name + ": no block is longer than the stream says");
        // A device that Windows has just switched to the small buffer holds a little more than it needs until it runs
        // out for the first time. The latency says so; from then on it stays.
        const double openedLatency = source.Blocks().back().latencyFrames / perMillisecond;
        const std::optional<UINT32> enginePeriod = EnginePeriod();
        SuspendThreadOf(source);
        Sleep(200);
        const std::size_t settled = source.Count();
        watchedAllocations = 0;
        watchedThread = source.ThreadId();

        // The device goes on for as long as its buffer lasts, and Windows takes whole periods.
        const double bridged = stream->bufferFrames / perMillisecond;
        const double period = std::max(stream->blockFrames / perMillisecond, 10.0);
        for (int round = 0; round < Standstills; ++round)
        {
            const std::size_t before = source.Count();
            const bool inRender = round % 2 != 0;
            double stood = 0.0;
            if (inRender)
                source.SleepInRender(StandstillMilliseconds);
            else
                stood = SuspendThreadOf(source);
            Sleep(inRender ? StandstillMilliseconds + 150 : 150 + round);
            if (inRender)
                stood = source.SleptMilliseconds();
            const double skipped = static_cast<double>(SkippedIn(source.Blocks().subspan(before))) / perMillisecond;
            std::cout << "  stood still " << stood << " ms " << (inRender ? "in Render" : "suspended") << ", skipped "
                      << skipped << " ms\n";
            run.disturbed = run.disturbed || EnginePeriod() != enginePeriod;
            const bool longEnough = skipped >= stood - bridged - period;
            const bool shortEnough = skipped <= stood + period;
            check(longEnough && shortEnough, name + ": the skipped frames are the standstill less the buffer");
        }
        watchedThread = 0;
        check(watchedAllocations == 0, name + ": the output's thread allocates nothing");

        const auto blocks = source.Blocks().subspan(settled);
        // Asked after the last block was taken: a change that any of them felt has happened by now.
        run.disturbed = run.disturbed || EnginePeriod() != enginePeriod;
        const double spread = HeardSpreadMilliseconds(blocks, stream->sampleRate);
        const double latency = blocks.back().latencyFrames / perMillisecond;
        std::cout << "  latency " << openedLatency << " ms when opened, then " << latency
                  << " ms; heard against the source's clock within " << spread << " ms\n";
        check(latency > 0.0 && latency < 200.0, name + ": the latency is that of a playing device");
        check(spread <= MaximumDriftMilliseconds, name + ": after every standstill the sound is back in time");
        const AudioOutputChanges changes = output.Update();
        check(!changes.lost, name + ": the stream is not lost");
        output.Stop();
        const std::size_t stopped = source.Count();
        Sleep(50);
        check(source.Count() == stopped, name + ": no block is asked for after Stop");
        return run;
    }

    void TestStandstills(IAudioOutput& output, const std::string& name, const AudioOutputRequest& request)
    {
        for (int attempt = 0; attempt < MaximumDisturbedRuns; ++attempt)
        {
            const StandstillRun run = RunStandstills(output, name, request);
            if (!run.disturbed)
            {
                for (const std::string& failure : run.failures)
                    Check(false, failure);
                return;
            }
            std::cout << name << ": Windows changed its audio period meanwhile (another program's stream); again\n";
        }
        Check(false, name + ": Windows kept changing its audio period, so nothing could be measured");
    }

    // One open stream stopped and started again, and what the owner may get wrong as values.
    void TestRestart(IAudioOutput& output)
    {
        std::string error;
        Check(!Value(output.Open({.deviceIndex = 10'000}), error) && !error.empty(),
              "a device that is not in the list gives a reason");
        std::cout << "  " << error << '\n';
        const auto stream = Value(output.Open({}), error);
        Check(stream.has_value(), "opens after a refused device");
        if (!stream)
            return;
        for (int round = 0; round < 20; ++round)
        {
            ToneSource source(stream->sampleRate);
            Check(Done(output.Start(source), error), "a stopped stream starts again");
            Sleep(40);
            output.Stop();
            Check(source.Count() > 0 && SkippedIn(source.Blocks()) == 0, "a stream that starts again skips nothing");
        }
    }

    void TestOpenAndClose(IAudioOutput& output)
    {
        std::string error;
        DWORD handlesBefore{};
        double longest = 0.0;
        for (int round = 0; round < OpenCloseRounds; ++round)
        {
            const std::int64_t begin = Now();
            const auto stream = Value(output.Open({.blockFrames = round % 2 == 0 ? 0U : 128U}), error);
            Check(stream.has_value(), "opens again and again (" + error + ")");
            if (!stream)
                return;
            ToneSource source(stream->sampleRate);
            Check(Done(output.Start(source), error), "starts again and again (" + error + ")");
            // Close takes the stream wherever it is.
            Sleep(static_cast<DWORD>(round % 12));
            output.Close();
            longest = std::max(longest, Milliseconds(Now() - begin));
            if (round == OpenCloseRounds / 4)
                GetProcessHandleCount(GetCurrentProcess(), &handlesBefore);
        }
        DWORD handlesAfter{};
        GetProcessHandleCount(GetCurrentProcess(), &handlesAfter);
        std::cout << "Opened and closed " << OpenCloseRounds << " times, at most " << longest << " ms; handles "
                  << handlesBefore << " -> " << handlesAfter << '\n';
        // Windows' own threads come and go with a few handles.
        Check(handlesAfter <= handlesBefore + 10, "a closed stream leaves no handle behind");
    }

    void TestDeviceList(IAudioOutput& output)
    {
        std::string error;
        const std::int64_t begin = Now();
        const auto devices = Value(output.Devices(), error);
        const double milliseconds = Milliseconds(Now() - begin);
        Check(devices && !devices->empty(), "the devices are listed (" + error + ")");
        if (!devices)
            return;
        std::cout << devices->size() << " devices in " << milliseconds << " ms\n";
        for (std::size_t index = 0; index < devices->size(); ++index)
        {
            const AudioDeviceInfo& device = (*devices)[index];
            Check(device.driverIndex == static_cast<int>(index), "each device knows its place");
            Check(device.backend == AudioOutputBackend::Wasapi && !device.name.empty(), "each device has a name");
            Check(device.sampleRate > 0 && device.speakerChannels > 0, "each device has a format");
        }
        Check(!output.Update().devicesChanged, "nothing changed since the list was made");
    }
}

int TestWasapiOutput()
{
    failureCount = 0;
#if defined(_DEBUG)
    _CrtSetAllocHook(&CountAllocation);
#endif
    const ComApartment apartment(COINIT_APARTMENTTHREADED);
    WasapiSharedOutput output;
    TestDeviceList(output);
    TestStandstills(output, "Normal buffer", {});
    TestStandstills(output, "Small buffer", {.blockFrames = 128});
    TestStandstills(output, "44.1 kHz", {.sampleRate = 44'100});
    TestStandstills(output, "Small buffer at 44.1 kHz", {.sampleRate = 44'100, .blockFrames = 128});
    TestRestart(output);
    TestOpenAndClose(output);
    if (failureCount == 0)
        std::cout << "WASAPI shared output: passed.\n";
    return failureCount == 0 ? 0 : 1;
}
