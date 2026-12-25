// How this PC's default device's clock runs against the system clock, and that a timeline stays with the system clock
// on it (Docs/Output.md, "장치 시계 맞추기"). Nothing is played.
#include "Output/ClockPaceLoop.h"
#include "System/SystemCore.h"
#include "TestTable.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace PhantomAudio;

namespace
{
    // What the device's blocks said, noted by the output's thread into room made beforehand.
    struct Noted
    {
        SystemCore* core{}; // style-allow(raw-pointer-member): the test's, set before the System starts
        std::int64_t ticksPerSecond{};
        // 0 until the stream is known; blocks before that are not noted.
        std::atomic<std::int64_t> rate{};
        std::uint64_t clockBefore{};
        // Where the block says clock 0 is heard, in frames of system time, and the pace it was mixed at.
        std::vector<double> lines;
        std::vector<double> paces;
        std::vector<std::int64_t> ticks;
        std::atomic<std::size_t> count{};
    };

    void Note(void* const context, const BlockInfo& block) noexcept
    {
        Noted& noted = *static_cast<Noted*>(context);
        const std::size_t count = noted.count.load(std::memory_order_relaxed);
        const std::uint64_t clockBefore = noted.clockBefore;
        noted.clockBefore = block.clock;
        const std::int64_t rate = noted.rate.load(std::memory_order_acquire);
        if (count >= noted.lines.size() || rate == 0 || !block.clockMoved)
            return;
        const std::int64_t asked = block.performanceCounterTicks;
        const std::int64_t heard = asked / noted.ticksPerSecond * rate + asked % noted.ticksPerSecond * rate / noted.ticksPerSecond +
                                   noted.core->OutputLatencyFrames();
        noted.lines[count] = static_cast<double>(heard - static_cast<std::int64_t>(clockBefore));
        noted.paces[count] = noted.core->ClockPace();
        noted.ticks[count] = asked;
        noted.count.store(count + 1, std::memory_order_release);
    }

    // The mean of the middle half of the values from `from` up to `to`: a block that was asked for late says
    // nothing of the clocks, and a mean tells less than a frame.
    [[nodiscard]] double Middle(const std::vector<double>& values, const std::size_t from, const std::size_t to)
    {
        std::vector<double> part(values.begin() + static_cast<std::ptrdiff_t>(from), values.begin() + static_cast<std::ptrdiff_t>(to));
        std::ranges::sort(part);
        const std::size_t quarter = part.size() / 4;
        double sum = 0.0;
        for (std::size_t index = quarter; index < part.size() - quarter; ++index)
            sum += part[index];
        return sum / static_cast<double>(part.size() - 2 * quarter);
    }

    [[nodiscard]] int Run(const int seconds)
    {
        Checks check;
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        Noted noted;
        noted.ticksPerSecond = frequency.QuadPart;
        // More than a device asks for in that time at its shortest period.
        const std::size_t room = static_cast<std::size_t>(seconds) * 1000;
        noted.lines.assign(room, 0.0);
        noted.paces.assign(room, 1.0);
        noted.ticks.assign(room, 0);

        SystemCore core(&CreateAudioOutput);
        noted.core = &core;
        SystemSettings settings;
        settings.observer = &Note;
        settings.observerContext = &noted;
        if (const std::optional<std::string> failed = core.Start(settings))
        {
            std::cout << "This PC has no playback device that opens (" << *failed << "); the test was skipped.\n";
            return 0;
        }
        if (core.ActiveOutput() != OutputKind::Wasapi)
        {
            std::cout << "No device plays (NoSound stands in); the test was skipped.\n";
            return 0;
        }
        const AudioOutputStream stream = core.Stream();
        check(stream.ownClock, "a device's stream plays by the device's clock");
        noted.rate.store(stream.sampleRate, std::memory_order_release);

        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (std::chrono::steady_clock::now() < until)
        {
            core.Update();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const double pace = core.ClockPace();
        std::vector<std::string> records = core.TakeRecords();
        core.Shutdown();
        for (const std::string& record : records)
            std::cout << "  " << record << '\n';

        const std::size_t count = noted.count.load(std::memory_order_acquire);
        // Windows of a second of blocks; the first is where the stream said its line is.
        const double played = static_cast<double>(noted.ticks[count == 0 ? 0 : count - 1] - noted.ticks[0]) / static_cast<double>(noted.ticksPerSecond);
        const std::size_t perSecond = played > 0.0 ? static_cast<std::size_t>(static_cast<double>(count) / played) : 0;
        check(perSecond >= 10 && count >= perSecond * 4, "the device asked for blocks all the while");
        if (check.Failures() != 0)
            return check.Failures();
        const double framesPerMillisecond = static_cast<double>(stream.sampleRate) / 1000.0;
        const double reference = Middle(noted.lines, perSecond / 8, perSecond / 4 + 1);
        double furthest = 0.0;
        for (std::size_t from = perSecond; from + perSecond <= count; from += perSecond)
            furthest = std::max(furthest, std::abs(Middle(noted.lines, from, from + perSecond) - reference));
        // A longer run tells how the pace was found, minute by minute.
        for (std::size_t minute = 1; minute * 60 * perSecond <= count; ++minute)
        {
            const std::size_t to = minute * 60 * perSecond;
            std::cout << "    after " << minute << " min: pace " << (Middle(noted.paces, to - perSecond, to) - 1.0) * 1e6 << " ppm, the timeline "
                      << (Middle(noted.lines, to - perSecond, to) - reference) / framesPerMillisecond << " ms from where it began\n";
        }
        const double atTheEnd = Middle(noted.lines, count - perSecond, count) - reference;
        const double learned = (Middle(noted.paces, count - perSecond, count) - 1.0) * 1e6;
        std::cout << "  " << played << " s on the default device (blocks of " << stream.blockFrames << " at " << stream.sampleRate << " Hz):\n"
                  << "  the device's clock is " << -learned << " ppm off the system's by the pace at the end (" << (pace - 1.0) * 1e6
                  << " ppm in the last block); left alone the timeline would have parted by " << -learned * 1e-6 * played * 1000.0 << " ms\n"
                  << "  second by second the timeline was heard within " << furthest / framesPerMillisecond << " ms of where it began, and "
                  << atTheEnd / framesPerMillisecond << " ms from it in the last second\n";
        check(std::abs(pace - 1.0) <= ClockPaceLoop::Limit, "the pace is within its limit");
        check(furthest < 1.0 * framesPerMillisecond, "the timeline stays within a millisecond of where it is heard");
        return check.Failures();
    }
} // namespace

int TestDeviceClock()
{
    constexpr int Seconds = 12;
    return Run(Seconds);
}

int RunDeviceClockFor(const int seconds)
{
    return Run(std::max(seconds, 5));
}
