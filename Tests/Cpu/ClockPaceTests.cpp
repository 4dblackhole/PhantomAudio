#include "ClockPaceTests.h"
#include "Mixer/AudioMixer.h"
#include "Output/AudioOutput.h"
#include "Output/AudioStreamHandover.h"
#include "Output/ClockPaceLoop.h"
#include "System/PacedSource.h"
#include "System/SystemCore.h"
#include "TestAllocations.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

using namespace PhantomAudio;

namespace
{
    int failureCount = 0;

    void Check(const bool condition, const std::string_view description)
    {
        if (!condition)
        {
            ++failureCount;
            std::cerr << "FAILED: " << description << '\n';
        }
    }

    constexpr int Rate = 48000;
    constexpr std::int64_t TicksPerSecond = 10'000'000;
    constexpr std::int64_t StartTicks = 1000 * TicksPerSecond;
    constexpr std::uint32_t BlockFrames = 480;
    constexpr int BlocksPerSecond = Rate / static_cast<int>(BlockFrames);
    constexpr double FramesPerMillisecond = Rate / 1000.0;
    // What the device keeps ahead of the speaker.
    constexpr std::uint32_t DeviceLatency = 1440;

    // A device that plays by its own clock: Rate * (1 + off) of its frames in a second of the system clock. The block
    // that starts at its frame n is asked for when the device is there, and heard DeviceLatency of its frames later.
    struct DeviceClock
    {
        double off{};

        // System time, in frames, at which the device plays its frame `frame`.
        [[nodiscard]] double SystemFrames(const double frame) const noexcept { return frame / (1.0 + off); }
        [[nodiscard]] std::int64_t TicksAt(const std::uint64_t frame) const noexcept
        {
            return StartTicks + std::llround(SystemFrames(static_cast<double>(frame)) / Rate * TicksPerSecond);
        }
    };

    [[nodiscard]] double PartsPerMillion(const double pace) noexcept
    {
        return (pace - 1.0) * 1e6;
    }

    // ---- The handover and its pace loop, with the timeline moved as whoever mixes would move it ----

    // Blocks until a timeline's first stream has said where its line is (a quarter of a second), less the few after
    // the middle of what it says it by.
    constexpr int AdoptingBlocks = 19;

    struct PacedTimeline
    {
        explicit PacedTimeline(const double off, const bool ownClock = true) : device{off}
        {
            handover.Begin(Rate, TicksPerSecond, true, ownClock, BlockFrames, BlockFrames);
        }

        // One block of the device. `lateTicks` is how much after its time it is asked for, and `moreLatency` what the
        // device takes longer than DeviceLatency (and says so).
        void Step(const std::int64_t lateTicks = 0, const std::uint32_t moreLatency = 0)
        {
            AudioOutputBlock block;
            block.frames = BlockFrames;
            block.performanceCounterTicks = device.TicksAt(deviceFrames) + lateTicks;
            block.latencyFrames = DeviceLatency + moreLatency;
            // The clock counts whole frames taken from the timeline; the block's first frame plays `played`.
            const std::uint64_t clock = static_cast<std::uint64_t>(std::ceil(played));
            const AudioStreamJoin join = handover.Take(block, clock, static_cast<double>(clock) - played);
            played += static_cast<double>(join.skippedFrames);
            played += join.slipFrames;
            skipped += join.skippedFrames;
            if (join.slipFrames != 0)
            {
                const double seconds = static_cast<double>(deviceFrames) / Rate;
                firstSlip = slips == 0 ? seconds : firstSlip;
                lastSlip = seconds;
                ++slips;
                smallestSlip = std::min(smallestSlip, std::abs(join.slipFrames));
                largestSlip = std::max(largestSlip, std::abs(join.slipFrames));
            }
            held += join.heldFrames;
            shifts += join.shifted ? 1 : 0;
            pace = join.pace;
            lowestPace = std::min(lowestPace, pace);
            highestPace = std::max(highestPace, pace);
            // Where the timeline's frame 0 is heard, in frames of system time, by this block.
            line = device.SystemFrames(static_cast<double>(deviceFrames + DeviceLatency + moreLatency + join.heldFrames)) - played;
            played += static_cast<double>(BlockFrames - join.heldFrames) * join.pace;
            mixed = device.SystemFrames(static_cast<double>(deviceFrames)) + static_cast<double>(lateTicks) * Rate / TicksPerSecond - played;
            latencyMoved += join.latencyFrames;
            deviceFrames += BlockFrames;
        }

        // Plays until the first stream has said where the line is; gives the line.
        [[nodiscard]] double Adopt()
        {
            for (int block = 0; block < AdoptingBlocks; ++block)
                Step();
            return line;
        }

        // Plays for `seconds`; gives how far the line was from `reference` at the most, in frames.
        template <typename Late>
        [[nodiscard]] double Play(const int seconds, const double reference, const Late& late)
        {
            double furthest = 0.0;
            for (int block = 0; block < seconds * BlocksPerSecond; ++block)
            {
                Step(late(block));
                furthest = std::max(furthest, std::abs(line - reference));
            }
            return furthest;
        }
        [[nodiscard]] double Play(const int seconds, const double reference)
        {
            return Play(seconds, reference, [](int) { return std::int64_t{0}; });
        }

        DeviceClock device;
        AudioStreamHandover handover;
        // The timeline's frame the device's next frame plays.
        double played{};
        std::uint64_t deviceFrames{};
        double line{};
        // The system time less the clock as the block left it: when the timeline is mixed.
        double mixed{};
        std::int64_t latencyMoved{};
        double pace{1.0};
        double lowestPace{1.0};
        double highestPace{1.0};
        std::uint64_t skipped{};
        std::uint64_t held{};
        int shifts{};
        // How often the sound was moved back to its time, when, and by how many frames.
        int slips{};
        double firstSlip{};
        double lastSlip{};
        std::int32_t smallestSlip{Rate};
        std::int32_t largestSlip{};
    };

    void TestPaceLoop()
    {
        // A steady error is answered in its direction and within the limit; no error leaves what was learned.
        ClockPaceLoop loop;
        Check(loop.Held() == 1.0, "a loop that knows nothing keeps the pace of the stream");
        double pace = 1.0;
        for (int block = 0; block < 100 * BlocksPerSecond; ++block)
            pace = loop.Follow(0.050, 0.01);
        Check(pace == 1.0 + ClockPaceLoop::Limit, "a timeline far behind its line is sped up to the limit and no further");
        Check(loop.AtLimit() && loop.Held() == 1.0 + ClockPaceLoop::Limit, "and the loop knows that the pace cannot match such a clock");
        loop.Reset();
        for (int block = 0; block < 100 * BlocksPerSecond; ++block)
            pace = loop.Follow(-0.050, 0.01);
        Check(pace == 1.0 - ClockPaceLoop::Limit, "a timeline far before its line is slowed to the limit");
        loop.Reset();
        for (int block = 0; block < BlocksPerSecond; ++block)
            pace = loop.Follow(0.0002, 0.01);
        Check(pace > 1.0 && !loop.AtLimit(), "a small error is answered by a small change of pace");
        loop.Settle();
        Check(loop.Follow(0.0, 0.01) == loop.Held(), "once the timeline is set on its line only what was learned is left");
    }

    void TestDeviceClocks()
    {
        // Ten minutes on devices whose clocks are off the system's by what is usual (13 parts in a million is 4 ms in
        // five minutes) and by much more. Left to itself the timeline would part by `off` of the time played.
        for (const double partsPerMillion : {13.0, -13.0, 100.0, -100.0, 200.0, -200.0})
        {
            PacedTimeline timeline(partsPerMillion / 1e6);
            const double reference = timeline.Adopt();
            const double onTheWay = timeline.Play(60, reference);
            const double settled = timeline.Play(540, reference);
            std::cout << "a device clock " << partsPerMillion << " ppm off, 10 minutes: the timeline was " << onTheWay / FramesPerMillisecond
                      << " ms off at the most in the first minute, " << settled / FramesPerMillisecond << " ms after it; pace "
                      << PartsPerMillion(timeline.pace) << " ppm\n";
            const std::string name = " (" + std::to_string(partsPerMillion) + " ppm)";
            Check(timeline.skipped + timeline.held == 0 && timeline.shifts == 0, "a device clock that is off is matched without a cut" + name);
            Check(onTheWay < 0.5 * FramesPerMillisecond, "the timeline stays within half a millisecond while the clock is learned" + name);
            Check(settled < 0.05 * FramesPerMillisecond, "and what is heard does not part from the system clock however long it plays" + name);
            Check(std::abs(PartsPerMillion(timeline.pace) + partsPerMillion) < 2.0, "the pace is the device's clock, the other way" + name);
        }

        // The same device on a stream that is not matched (as one the system clock paces would be if it parted): the
        // line follows, which is what the pace is there to end.
        PacedTimeline followed(100.0 / 1e6, false);
        const double before = followed.Adopt();
        static_cast<void>(followed.Play(600, before));
        Check(std::abs(followed.line - before) > 50.0 * FramesPerMillisecond && followed.pace == 1.0,
              "without the pace ten minutes at 100 ppm part by 60 ms (" + std::to_string((followed.line - before) / FramesPerMillisecond) + " ms)");

        // Blocks that are asked for up to 2 ms late, unevenly: the pace does not chase them.
        PacedTimeline uneven(100.0 / 1e6);
        std::uint32_t random = 2463534242U;
        const auto late = [&random](int) {
            random = random * 1664525U + 1013904223U;
            return static_cast<std::int64_t>((random >> 8) % 20001U);
        };
        static_cast<void>(uneven.Play(60, 0.0, late));
        uneven.lowestPace = uneven.highestPace = uneven.pace;
        const double unevenReference = uneven.line;
        const double unevenOff = uneven.Play(540, unevenReference, late);
        std::cout << "blocks up to 2 ms late on a device 100 ppm off: " << unevenOff / FramesPerMillisecond << " ms off at the most, pace "
                  << PartsPerMillion(uneven.lowestPace) << " to " << PartsPerMillion(uneven.highestPace) << " ppm\n";
        Check(uneven.shifts == 0 && uneven.skipped + uneven.held == 0, "unevenly timed blocks are not taken for a shift");
        Check(unevenOff < 0.2 * FramesPerMillisecond, "and the timeline stays where it is heard");
        Check(uneven.highestPace - uneven.lowestPace < 200e-6, "the pace keeps within a ten-thousandth of the device's clock (a sixth of a cent)");
    }

    [[nodiscard]] std::string Ppm(const double partsPerMillion)
    {
        return " (" + std::to_string(static_cast<int>(partsPerMillion)) + " ppm)";
    }

    void TestShiftOnAMatchedDevice()
    {
        // In the middle of a stream whose clock is being matched the device does not take 10 ms of frames: made up for at
        // once by a cut, and what was learned of the clock stays.
        constexpr std::int64_t TenMilliseconds = TicksPerSecond / 100;
        PacedTimeline timeline(100.0 / 1e6);
        const double reference = timeline.Adopt();
        static_cast<void>(timeline.Play(60, reference));
        const double learned = timeline.pace;
        const double mixed = timeline.mixed;
        static_cast<void>(timeline.Play(1, reference, [](int) { return TenMilliseconds; }));
        Check(timeline.shifts == 1 && timeline.skipped > 470 && timeline.skipped < 490,
              "10 ms that the device did not take are answered by one cut (" + std::to_string(timeline.skipped) + " frames skipped)");
        Check(std::abs(timeline.pace - learned) < 20e-6, "and the pace is what it was (" + std::to_string(PartsPerMillion(timeline.pace)) + " ppm)");
        static_cast<void>(timeline.Play(60, reference, [](int) { return TenMilliseconds; }));
        Check(std::abs(timeline.mixed - mixed) < 0.3 * FramesPerMillisecond && timeline.shifts == 1, "the timeline is mixed when it was before");

        // The device takes 13.7 ms longer or shorter again and again, half of the times with 5.8 ms it did not take: the
        // latency is taken as it is, the timeline is mixed when it was, and neither the pace nor the correction of the
        // drift brings the latency back.
        constexpr std::uint32_t Longer = 657;
        constexpr std::int64_t NotTaken = 58 * TicksPerSecond / 10000;
        for (const double partsPerMillion : {0.0, 100.0, -100.0, 950.0, -950.0})
            for (const bool loses : {false, true})
                for (const bool corrects : {false, true})
                {
                    PacedTimeline changing(partsPerMillion / 1e6);
                    changing.handover.CorrectDrift(corrects);
                    static_cast<void>(changing.Play(60, 0.0));
                    const double before = changing.mixed;
                    const double pace = changing.pace;
                    const int shifts = changing.shifts;
                    double furthest = 0.0;
                    for (int change = 0; change < 60; ++change)
                    {
                        const bool longer = change % 2 == 0;
                        for (int block = 0; block < 8 * BlocksPerSecond; ++block)
                        {
                            changing.Step(longer && loses ? NotTaken : 0, longer ? Longer : 0);
                            // A change is found within three quarters of a second.
                            if (block > BlocksPerSecond * 3 / 4)
                                furthest = std::max(furthest, std::abs(changing.mixed - before));
                        }
                        Check(std::abs(changing.latencyMoved - (longer ? Longer : 0)) <= 24, "every change of the latency is noted" + Ppm(partsPerMillion));
                    }
                    const std::string name = Ppm(partsPerMillion) + (loses ? " with frames not taken" : "") + (corrects ? ", corrected" : "");
                    std::cout << "13.7 ms longer and back, 60 times" << name << ": mixed within " << furthest / FramesPerMillisecond
                              << " ms of its time, " << changing.shifts - shifts << " cuts, pace " << PartsPerMillion(changing.pace) << " ppm\n";
                    Check(furthest < 0.5 * FramesPerMillisecond, "however often the latency changes the timeline is mixed when it was" + name);
                    Check(changing.shifts - shifts == (loses ? 60 : 0), "only frames that were not taken are cut for" + name);
                    Check(std::abs(changing.pace - pace) < 60e-6 && changing.slips == 0, "and the pace stays the device's clock" + name);
                }
    }

    void TestClocksBeyondTheLimit()
    {
        // A little beyond (1100 ppm): the pace goes to its limit and the line follows the rest, 100 ppm, as it does
        // on a stream that is not matched. Until the loop knows the clock, a few cuts.
        PacedTimeline beyond(ClockPaceLoop::Limit + 100e-6);
        const double reference = beyond.Adopt();
        static_cast<void>(beyond.Play(60, reference));
        const int atFirst = beyond.shifts;
        const double afterAMinute = beyond.line;
        static_cast<void>(beyond.Play(60, reference));
        const double followed = (beyond.line - afterAMinute) / FramesPerMillisecond;
        std::cout << "a device clock 1100 ppm off: " << atFirst << " cuts in the first minute, " << beyond.shifts - atFirst
                  << " in the second, in which the line followed by " << followed << " ms; pace " << PartsPerMillion(beyond.pace) << " ppm\n";
        Check(beyond.lowestPace >= 1.0 - ClockPaceLoop::Limit && beyond.highestPace <= 1.0 + ClockPaceLoop::Limit, "the pace never leaves its limit");
        Check(beyond.pace == 1.0 - ClockPaceLoop::Limit, "a clock beyond the limit is matched by the limit");
        Check(atFirst <= 12 && beyond.shifts == atFirst, "and is not cut once that is known");
        Check(std::abs(followed) > 4.0 && std::abs(followed) < 8.0, "the line follows the rest: 6 ms a minute for 100 ppm");

        // Just within (990 ppm): however the loop got there, the stream is matched and not followed.
        PacedTimeline within(ClockPaceLoop::Limit - 10e-6);
        static_cast<void>(within.Play(60, 0.0));
        const int withinAtFirst = within.shifts;
        const double withinAfterAMinute = within.line;
        const double withinOff = within.Play(60, withinAfterAMinute) / FramesPerMillisecond;
        std::cout << "a device clock 990 ppm off: " << withinAtFirst << " cuts in the first minute, " << within.shifts - withinAtFirst
                  << " in the second, in which the timeline stayed within " << withinOff << " ms; pace " << PartsPerMillion(within.pace) << " ppm\n";
        Check(within.shifts == withinAtFirst && withinOff < 0.05, "a clock just within the limit is matched: the timeline stays where it is heard");

        // Far beyond (0.4 %): the line cannot follow that either. After a few cuts the stream is left alone, as a
        // device that keeps moving is.
        PacedTimeline far(-0.004);
        static_cast<void>(far.Play(60, 0.0));
        const int farAtFirst = far.shifts;
        static_cast<void>(far.Play(60, 0.0));
        std::cout << "a device clock 4000 ppm off: " << farAtFirst << " cuts in the first minute, " << far.shifts - farAtFirst << " in the second\n";
        Check(farAtFirst <= 12 && far.shifts == farAtFirst, "a clock far beyond the limit is not cut again and again");
        Check(far.highestPace <= 1.0 + ClockPaceLoop::Limit, "and its pace stays at the limit");
    }

    // Blocks asked for up to a millisecond late, unevenly.
    struct UnevenBlocks
    {
        std::uint32_t random{1};
        std::int64_t operator()(int) noexcept
        {
            random = random * 1664525U + 1013904223U;
            return static_cast<std::int64_t>((random >> 8) % 10001U);
        }
    };

    void TestCorrectedDrift()
    {
        // A clock the pace matches plays the same either way, to the frame, block by block: also one that stands at
        // the limit while it is learned.
        for (const double partsPerMillion : {0.0, 13.0, -13.0, 100.0, -100.0, 200.0, -200.0, 500.0, -500.0, 900.0, -900.0, 990.0, -990.0, 1000.0, -1000.0})
            for (const bool uneven : {false, true})
            {
                PacedTimeline whole(partsPerMillion / 1e6), corrected(partsPerMillion / 1e6);
                corrected.handover.CorrectDrift(true);
                UnevenBlocks late;
                bool same = true;
                for (int block = 0; block < 180 * BlocksPerSecond; ++block)
                {
                    const std::int64_t ticks = uneven ? late(block) : 0;
                    whole.Step(ticks);
                    corrected.Step(ticks);
                    same = same && whole.played == corrected.played && whole.pace == corrected.pace;
                }
                Check(same && corrected.slips == 0, "a device within the pace sounds the same whether drift is corrected or not" + Ppm(partsPerMillion));
            }

        // A clock beyond it: left whole the sound parts by the rest; corrected it is moved back at every half a
        // millisecond and stays at its time.
        for (const double partsPerMillion : {1100.0, -1100.0, 1500.0, -1500.0, 3000.0, -3000.0})
        {
            PacedTimeline whole(partsPerMillion / 1e6), corrected(partsPerMillion / 1e6);
            corrected.handover.CorrectDrift(true);
            static_cast<void>(whole.Play(60, 0.0));
            static_cast<void>(corrected.Play(60, 0.0));
            const double wholeBefore = whole.line, before = corrected.line;
            const int slipsBefore = corrected.slips, shiftsBefore = corrected.shifts;
            static_cast<void>(whole.Play(540, 0.0));
            double lowest = before, highest = before;
            for (int block = 0; block < 540 * BlocksPerSecond; ++block)
            {
                corrected.Step();
                lowest = std::min(lowest, corrected.line);
                highest = std::max(highest, corrected.line);
            }
            const double every = 540.0 / std::max(corrected.slips - slipsBefore, 1);
            std::cout << "a device clock " << partsPerMillion << " ppm off, the last 9 of 10 minutes: left whole the sound parted by "
                      << (whole.line - wholeBefore) / FramesPerMillisecond << " ms; corrected it kept within "
                      << (highest - lowest) / FramesPerMillisecond << " ms, moved every " << every << " s by "
                      << corrected.smallestSlip / FramesPerMillisecond << " to " << corrected.largestSlip / FramesPerMillisecond
                      << " ms, first after " << corrected.firstSlip << " s\n";
            Check(whole.slips == 0 && std::abs(whole.line - wholeBefore) > 30.0 * FramesPerMillisecond, "left whole the sound parts from its time" + Ppm(partsPerMillion));
            Check(highest - lowest < 0.6 * FramesPerMillisecond, "corrected it stays at its time however long it plays" + Ppm(partsPerMillion));
            Check(corrected.shifts == shiftsBefore, "and is not cut for it" + Ppm(partsPerMillion));
            const double rest = std::abs(partsPerMillion) / 1000.0 - 1.0;
            Check(std::abs(every * rest - 0.5) < 0.1, "it is moved as often as the rest takes to make half a millisecond" + Ppm(partsPerMillion));
            Check(corrected.smallestSlip >= 24 && corrected.largestSlip <= 29, "each time by about half a millisecond" + Ppm(partsPerMillion));
            Check(std::abs(std::abs(PartsPerMillion(corrected.pace)) - 1000.0) < 1e-6, "while the pace stays at its limit" + Ppm(partsPerMillion));
        }

        // The latency changes on the way, by little or much: taken as it is, and the sound is mixed at its time again.
        for (const std::uint32_t longer : {48U, 90U, 379U, 657U})
            for (const double partsPerMillion : {1500.0, -1500.0})
            {
                PacedTimeline changing(partsPerMillion / 1e6);
                changing.handover.CorrectDrift(true);
                static_cast<void>(changing.Play(60, 0.0));
                const double before = changing.mixed;
                double furthest = 0.0;
                for (int block = 0; block < 600 * BlocksPerSecond; ++block)
                {
                    const int second = block / BlocksPerSecond;
                    changing.Step(0, second / 10 % 2 == 0 ? longer : 0);
                    if (second % 10 != 0)
                        furthest = std::max(furthest, std::abs(changing.mixed - before));
                }
                std::cout << "corrected at " << partsPerMillion << " ppm, " << longer << " frames longer and back, 60 times: mixed within "
                          << furthest / FramesPerMillisecond << " ms of its time, " << changing.shifts << " cuts\n";
                Check(furthest < 1.5 * FramesPerMillisecond, "a latency that changes does not lead a corrected sound away" + Ppm(partsPerMillion));
            }

        // Unevenly timed blocks: moved less often and by more, and still nothing adds up.
        PacedTimeline uneven(3000.0 / 1e6);
        uneven.handover.CorrectDrift(true);
        UnevenBlocks blocks;
        const auto late = [&blocks](const int block) { return blocks(block); };
        static_cast<void>(uneven.Play(60, 0.0, late));
        const double unevenAt = uneven.line;
        const double unevenOff = uneven.Play(840, unevenAt, late) / FramesPerMillisecond;
        std::cout << "3000 ppm off with blocks up to 1 ms late, 14 minutes: within " << unevenOff << " ms\n";
        Check(unevenOff < 1.5, "unevenly timed blocks do not lead the sound away");
    }

    void TestCorrectionTurnedOnAndOff()
    {
        // Turned on while it plays: the sound stays where it is heard then. Turned off: it parts again from there.
        PacedTimeline timeline(1500.0 / 1e6);
        static_cast<void>(timeline.Play(60, 0.0));
        double at = timeline.line;
        timeline.handover.CorrectDrift(true);
        timeline.Step();
        Check(std::abs(timeline.line - at) < 1.0, "turning the correction on moves nothing by itself");
        Check(timeline.Play(120, at) < 0.6 * FramesPerMillisecond && timeline.slips > 100, "from then on the sound stays at its time");
        const int slips = timeline.slips;
        at = timeline.line;
        timeline.handover.CorrectDrift(false);
        static_cast<void>(timeline.Play(120, at));
        Check(timeline.slips == slips && std::abs(timeline.line - at) > 40.0 * FramesPerMillisecond, "turned off it is left whole again");

        // Over and over: no move but the ones the drift asks for.
        PacedTimeline flicked(1500.0 / 1e6);
        static_cast<void>(flicked.Play(60, 0.0));
        for (int turn = 0; turn < 2000; ++turn)
        {
            flicked.handover.CorrectDrift(turn % 2 == 0);
            flicked.Step();
        }
        Check(flicked.slips == 0, "turned on and off at every block the sound is never moved");

        // Another device takes over: on its time at once, and matched or corrected by its own clock.
        PacedTimeline changed(3000.0 / 1e6);
        changed.handover.CorrectDrift(true);
        static_cast<void>(changed.Play(60, 0.0));
        const double before = changed.line;
        for (const double partsPerMillion : {100.0, -1500.0, 50.0, 3000.0})
        {
            // The new device's frames go on from where the system clock is.
            const double now = changed.device.SystemFrames(static_cast<double>(changed.deviceFrames));
            changed.device.off = partsPerMillion / 1e6;
            changed.deviceFrames = static_cast<std::uint64_t>(std::ceil(now * (1.0 + changed.device.off)));
            changed.handover.Begin(Rate, TicksPerSecond, true, true, BlockFrames, BlockFrames);
            static_cast<void>(changed.Play(60, before));
            const int slipsBefore = changed.slips;
            const double off = changed.Play(60, before) / FramesPerMillisecond;
            std::cout << "then a device " << partsPerMillion << " ppm off: within " << off << " ms of the first one's time in its second minute, "
                      << changed.slips - slipsBefore << " moves\n";
            // What it parted by while the new clock was learned stays: a quarter of a minute at the most.
            Check(off < 10.0, "the new device plays near the first one's time" + Ppm(partsPerMillion));
            Check((changed.slips == slipsBefore) == (std::abs(partsPerMillion) <= 1000.0), "only a clock beyond the pace is corrected" + Ppm(partsPerMillion));
        }
    }

    // ---- A source read at a pace ----

    // Frame k is a sine of `hertz` on the left and k / RampFrames on the right.
    class ProbeSource final : public IAudioOutputSource
    {
    public:
        explicit ProbeSource(const double hertz) : hertz_(hertz) {}

        void Render(const AudioOutputBlock& block) noexcept override
        {
            ++asks;
            skipped += block.skippedFrames;
            given += block.skippedFrames;
            for (std::uint32_t frame = 0; frame < block.frames; ++frame)
            {
                block.samples[static_cast<std::size_t>(frame) * 2] = Left(static_cast<double>(given + frame));
                block.samples[static_cast<std::size_t>(frame) * 2 + 1] = static_cast<float>(static_cast<double>(given + frame) / RampFrames);
            }
            given += block.frames;
        }
        [[nodiscard]] float Left(const double frame) const noexcept
        {
            return static_cast<float>(0.5 * std::sin(2.0 * std::numbers::pi * hertz_ * frame / Rate));
        }

        static constexpr double RampFrames = 1 << 20;
        std::uint64_t given{};
        std::uint64_t skipped{};
        int asks{};

    private:
        double hertz_;
    };

    // Renders `blocks` blocks of BlockFrames at `pace` into `out` (appended).
    void RenderPaced(PacedSource& paced, ProbeSource& source, const int blocks, const double pace, std::vector<float>& out)
    {
        const std::size_t before = out.size();
        out.resize(before + static_cast<std::size_t>(blocks) * BlockFrames * 2);
        for (int block = 0; block < blocks; ++block)
        {
            AudioOutputBlock asked;
            asked.frames = BlockFrames;
            asked.samples = std::span<float>(out).subspan(before + static_cast<std::size_t>(block) * BlockFrames * 2, BlockFrames * 2);
            paced.Render(source, asked, pace);
        }
    }

    void TestPacedSource()
    {
        // At a pace of 1 the source comes out as it is, later by what is read ahead.
        {
            PacedSource paced;
            paced.Begin(BlockFrames, Rate);
            ProbeSource source(1000.0);
            const double behind = paced.Behind();
            std::vector<float> out;
            RenderPaced(paced, source, 10, 1.0, out);
            const auto delay = static_cast<std::size_t>(behind);
            bool same = behind == static_cast<double>(delay);
            for (std::size_t frame = delay; frame < out.size() / 2; ++frame)
                same = same && std::abs(out[frame * 2] - source.Left(static_cast<double>(frame - delay))) < 1e-5F;
            bool silent = true;
            for (std::size_t frame = 0; frame < delay; ++frame)
                silent = silent && std::abs(out[frame * 2]) < 1e-5F;
            Check(same && silent, "at a pace of 1 the source is given unchanged, " + std::to_string(behind) + " frames later");
            Check(source.given + 1 >= 10ULL * BlockFrames && source.given <= 10ULL * BlockFrames, "and asked for as many frames as were given");
        }

        // Off 1: every frame given lies where the pace says, between the source's frames.
        for (const double pace : {1.0 + 100e-6, 1.0 - 100e-6, 1.0 + ClockPaceLoop::Limit, 1.0 - ClockPaceLoop::Limit})
        {
            PacedSource paced;
            paced.Begin(BlockFrames, Rate);
            ProbeSource source(1000.0);
            const double first = -paced.Behind();
            std::vector<float> out;
            RenderPaced(paced, source, 2 * BlocksPerSecond, pace, out);
            double furthest = 0.0, loudest = 0.0;
            for (std::size_t frame = 64; frame < out.size() / 2; ++frame)
            {
                const double place = first + static_cast<double>(frame) * pace;
                furthest = std::max(furthest, std::abs(static_cast<double>(out[frame * 2 + 1]) * ProbeSource::RampFrames - place));
                loudest = std::max(loudest, std::abs(static_cast<double>(out[frame * 2]) - static_cast<double>(source.Left(place))));
            }
            const std::string name = " (pace " + std::to_string(PartsPerMillion(pace)) + " ppm)";
            Check(furthest < 0.05, "a frame given is the source at its place, within a twentieth of a frame" + name + ": " + std::to_string(furthest));
            Check(loudest < 1e-3, "and a 1 kHz tone comes out as it went in" + name + ": " + std::to_string(loudest));
            const double taken = static_cast<double>(out.size() / 2) * pace;
            Check(std::abs(static_cast<double>(source.given) - paced.Behind() - (first + taken)) < 1e-6,
                  "what was asked of the source, less what is read ahead, is what was given" + name);
            Check(std::abs(static_cast<double>(source.given) - taken) < 16.0, "the source moves at the pace" + name);
        }

        // How loud a tone comes out by its pitch: the kernel lets go of the very top of the band only.
        for (const double hertz : {1000.0, 10000.0, 15000.0, 18000.0, 20000.0})
        {
            PacedSource paced;
            paced.Begin(BlockFrames, Rate);
            ProbeSource source(hertz);
            std::vector<float> out;
            RenderPaced(paced, source, BlocksPerSecond, 1.0 + 100e-6, out);
            double sum = 0.0;
            for (std::size_t frame = 4800; frame < out.size() / 2; ++frame)
                sum += static_cast<double>(out[frame * 2]) * out[frame * 2];
            const double level = 20.0 * std::log10(std::sqrt(sum / static_cast<double>(out.size() / 2 - 4800)) / (0.5 / std::numbers::sqrt2));
            std::cout << "a " << hertz << " Hz tone read at a pace comes out at " << level << " dB\n";
            Check(std::abs(level) < 0.1, "a tone up to 20 kHz keeps its level (" + std::to_string(level) + " dB at " + std::to_string(hertz) + " Hz)");
        }

        // Skipped frames are the source's to take, once, also in a block longer than was told and in one of no frames.
        PacedSource paced;
        paced.Begin(64, Rate);
        ProbeSource source(1000.0);
        std::vector<float> out(static_cast<std::size_t>(BlockFrames) * 2);
        AudioOutputBlock asked;
        asked.frames = BlockFrames;
        asked.samples = out;
        asked.skippedFrames = 1000;
        paced.Render(source, asked, 1.0);
        Check(source.skipped == 1000 && source.given + 1 >= 1000ULL + BlockFrames && source.given <= 1000ULL + BlockFrames,
              "a long block is given in parts and its skipped frames are told once");
        asked.frames = 0;
        asked.samples = {};
        asked.skippedFrames = 7;
        const int asks = source.asks;
        paced.Render(source, asked, 1.0);
        Check(source.skipped == 1007 && source.asks == asks + 1, "a block of no frames still tells the source what was skipped");

        // The thread that renders asks nothing of the heap.
        asked.frames = BlockFrames;
        asked.samples = out;
        asked.skippedFrames = 0;
        std::size_t asksOfTheHeap = 0;
        {
            const AllocationWatch watch;
            for (int block = 0; block < 100; ++block)
                paced.Render(source, asked, 1.0 + 300e-6);
            asksOfTheHeap = watch.Count();
        }
        Check(asksOfTheHeap == 0, "reading at a pace asks nothing of the heap");
    }

    // How rough a line of samples is at its roughest: its fourth difference, which a tone of the low and middle band
    // hardly has and a jump has in full.
    [[nodiscard]] double Roughest(const std::vector<float>& stereo, const std::size_t first, const std::size_t last)
    {
        double roughest = 0.0;
        for (std::size_t frame = first; frame + 4 < last; ++frame)
        {
            const auto at = [&](const std::size_t offset) { return static_cast<double>(stereo[(frame + offset) * 2]); };
            roughest = std::max(roughest, std::abs(at(0) - 4.0 * at(1) + 6.0 * at(2) - 4.0 * at(3) + at(4)));
        }
        return roughest;
    }

    void TestMovingThePlace()
    {
        // The place moves by the frames asked for, forward and back, in blocks shorter and longer than the fade, and
        // the sound goes over from the one place to the other without a jump.
        constexpr double Pace = 1.0 + ClockPaceLoop::Limit;
        constexpr int FadeFrames = static_cast<int>(PacedSource::FadeSeconds * Rate + 0.5);
        for (const std::uint32_t blockFrames : {32U, 128U, 480U, 1000U})
            for (const std::int32_t slip : {24, -24, 96, -96})
            {
                PacedSource paced;
                paced.Begin(blockFrames, Rate);
                ProbeSource source(440.0);
                const double first = -paced.Behind();
                const auto blocks = static_cast<int>(9600 / blockFrames);
                const int moved = blocks / 2;
                std::vector<float> out(static_cast<std::size_t>(blocks) * blockFrames * 2);
                bool accounted = true;
                for (int block = 0; block < blocks; ++block)
                {
                    AudioOutputBlock asked;
                    asked.frames = blockFrames;
                    asked.samples = std::span<float>(out).subspan(static_cast<std::size_t>(block) * blockFrames * 2, static_cast<std::size_t>(blockFrames) * 2);
                    paced.Render(source, asked, Pace, block == moved ? slip : 0);
                    const double given = first + static_cast<double>(block + 1) * blockFrames * Pace + (block >= moved ? slip : 0);
                    accounted = accounted && std::abs(static_cast<double>(source.given) - paced.Behind() - given) < 1e-6;
                }
                const std::size_t at = static_cast<std::size_t>(moved) * blockFrames;
                double furthest = 0.0, between = 0.0;
                for (std::size_t frame = 256; frame < out.size() / 2; ++frame)
                {
                    const double old = first + static_cast<double>(frame) * Pace;
                    const double place = static_cast<double>(out[frame * 2 + 1]) * ProbeSource::RampFrames;
                    if (frame < at)
                        furthest = std::max(furthest, std::abs(place - old));
                    else if (frame >= at + FadeFrames)
                        furthest = std::max(furthest, std::abs(place - old - slip));
                    else
                        between = std::max({between, std::min(old, old + slip) - place, place - std::max(old, old + slip)});
                }
                const std::string name = " (" + std::to_string(slip) + " frames, blocks of " + std::to_string(blockFrames) + ")";
                Check(furthest < 0.05 && accounted, "the place is moved by the frames asked for" + name + ": " + std::to_string(furthest));
                Check(between < 0.05, "and the sound lies between the two places on the way" + name);
                const double calm = Roughest(out, 1000, 3000), rough = Roughest(out, at - 64, at + FadeFrames + 64);
                Check(rough < calm + 0.01, "nothing in the sound jumps" + name + ": " + std::to_string(rough) + " beside " + std::to_string(calm));
            }

        // What the fade spares: the same move as a cut.
        ProbeSource tone(440.0);
        std::vector<float> cut(4000);
        for (std::size_t frame = 0; frame < cut.size() / 2; ++frame)
            cut[frame * 2] = tone.Left(static_cast<double>(frame < 1000 ? frame : frame + 24));
        Check(Roughest(cut, 900, 1100) > 0.05, "a cut without a fade does jump: " + std::to_string(Roughest(cut, 900, 1100)));

        // A move longer than the longest is cut to it, and moves one after another ask nothing of the heap.
        PacedSource paced;
        paced.Begin(BlockFrames, Rate);
        ProbeSource source(440.0);
        std::vector<float> out(static_cast<std::size_t>(BlockFrames) * 2);
        AudioOutputBlock asked;
        asked.frames = BlockFrames;
        asked.samples = out;
        std::size_t asksOfTheHeap = 0;
        {
            const AllocationWatch watch;
            for (int block = 0; block < 1000; ++block)
                paced.Render(source, asked, Pace, block % 2 == 0 ? 24 : -24);
            asksOfTheHeap = watch.Count();
        }
        Check(asksOfTheHeap == 0, "moving the place asks nothing of the heap");
        const double before = static_cast<double>(source.given) - paced.Behind();
        paced.Render(source, asked, 1.0, 100000);
        const double after = static_cast<double>(source.given) - paced.Behind();
        Check(std::abs(after - before - BlockFrames - PacedSource::LongestSlipSeconds * Rate) < 1e-6, "a longer move than the longest is cut to it");
    }

    // ---- A System on a device ten minutes long ----

    // A saw that never ends: frame f is (f mod Period) / Period on the left. Where a frame of it is heard tells which
    // frame it is, to a fraction, anywhere but next to the saw's edges.
    class SawSource final : public IMixerSource
    {
    public:
        static constexpr std::uint64_t Period = 4096;
        static constexpr std::uint64_t Edge = 64;

        [[nodiscard]] std::uint32_t Channels() const noexcept override { return 2; }
        [[nodiscard]] std::uint32_t SampleRate() const noexcept override { return Rate; }
        [[nodiscard]] std::uint64_t Frames() const noexcept override { return std::uint64_t{1} << 40; }
        [[nodiscard]] std::span<const float> Read(const std::uint64_t frame, const std::size_t frames, const std::span<float> scratch) noexcept override
        {
            for (std::size_t index = 0; index < frames; ++index)
            {
                const float value = static_cast<float>((frame + index) % Period) / static_cast<float>(Period);
                scratch[index * 2] = value;
                scratch[index * 2 + 1] = value;
            }
            return scratch.first(frames * 2);
        }
    };

    // What the test's device heard: where the timeline's clock 0 is heard, in frames of system time, block by block.
    struct Listening
    {
        DeviceClock device;
        // The clock at which the saw's frame 0 plays.
        std::uint64_t sawStartClock{};
        std::vector<double> lines;
        // Whether the device's stream says that it plays by a clock of its own.
        bool ownClock{true};
        // How far from a whole frame of the saw a heard sample was at the most.
        double betweenFrames{};
        // Blocks the device asks for in one Update.
        int blocksPerUpdate{BlocksPerSecond};
        // When set: every sample the device was given, and the pace of every block.
        std::vector<float>* heard{}; // style-allow(raw-pointer-member): the test's, outlives the device
        std::vector<double>* paces{}; // style-allow(raw-pointer-member): the test's, outlives the device
        const SystemCore* core{}; // style-allow(raw-pointer-member): the test's, set before the first block
    };

    // An output that stands for a device with a clock of its own and plays as fast as Update is called: a second of
    // its blocks per Update, each with the time at which the device would have asked for it.
    class FastDeviceOutput final : public IAudioOutput
    {
    public:
        explicit FastDeviceOutput(Listening& listening) : listening_(listening) {}

        [[nodiscard]] OutputKind Kind() const noexcept override { return OutputKind::Wasapi; }
        [[nodiscard]] std::variant<std::vector<AudioDeviceInfo>, std::string> Devices() override
        {
            return std::vector<AudioDeviceInfo>{
                AudioDeviceInfo{.backend = OutputKind::Wasapi, .driverIndex = 0, .name = "A device with its own clock", .sampleRate = Rate, .speakerChannels = 2}};
        }
        [[nodiscard]] std::variant<AudioOutputStream, std::string> Open(const AudioOutputRequest&) override
        {
            samples_.assign(static_cast<std::size_t>(BlockFrames) * 2, 0.0F);
            return AudioOutputStream{.sampleRate = Rate, .blockFrames = BlockFrames, .bufferFrames = DeviceLatency, .deviceIndex = 0, .realTime = true,
                                     .ownClock = listening_.ownClock};
        }
        [[nodiscard]] std::optional<std::string> Start(IAudioOutputSource& source) override
        {
            source_ = &source;
            return std::nullopt;
        }
        [[nodiscard]] AudioOutputChanges Update() override
        {
            for (int block = 0; source_ != nullptr && block < listening_.blocksPerUpdate; ++block)
                RenderBlock();
            return AudioOutputChanges{};
        }
        void Stop() noexcept override { source_ = nullptr; }
        void Close() noexcept override { source_ = nullptr; }

    private:
        void RenderBlock()
        {
            AudioOutputBlock block;
            block.samples = samples_;
            block.frames = BlockFrames;
            block.performanceCounterTicks = listening_.device.TicksAt(frames_);
            block.latencyFrames = DeviceLatency;
            source_->Render(block);
            if (listening_.heard != nullptr)
            {
                listening_.heard->insert(listening_.heard->end(), samples_.begin(), samples_.end());
                listening_.paces->push_back(listening_.core->ClockPace());
            }
            else
            {
                Listen();
            }
            frames_ += BlockFrames;
        }

        // The saw's place at one frame of the block, away from its edges, says which clock value that frame plays.
        void Listen()
        {
            for (const std::uint32_t frame : {0U, BlockFrames / 2})
            {
                // About which frame of the saw this is: by the frame heard before and the frames since, and at first
                // by the device's own count, which the clock has not parted from yet. Next to the saw's edge what is
                // read between its frames is neither side's.
                const double deviceFrame = static_cast<double>(frames_ + frame);
                const double guess = known_ ? lastSawFrame_ + (deviceFrame - lastDeviceFrame_)
                                            : deviceFrame - static_cast<double>(listening_.sawStartClock);
                const double turn = std::fmod(guess, static_cast<double>(SawSource::Period));
                if (guess < SawSource::Edge || turn < SawSource::Edge || turn > SawSource::Period - SawSource::Edge)
                    continue;
                const double value = static_cast<double>(samples_[static_cast<std::size_t>(frame) * 2]) * SawSource::Period;
                const double sawFrame = value + std::round((guess - value) / SawSource::Period) * SawSource::Period;
                listening_.betweenFrames = std::max(listening_.betweenFrames, std::abs(value - std::round(value)));
                known_ = true;
                lastSawFrame_ = sawFrame;
                lastDeviceFrame_ = deviceFrame;
                listening_.lines.push_back(listening_.device.SystemFrames(deviceFrame + DeviceLatency) -
                                           (static_cast<double>(listening_.sawStartClock) + sawFrame));
                return;
            }
        }

        // The test's; it outlives the core.
        Listening& listening_;
        IAudioOutputSource* source_{}; // style-allow(raw-pointer-member): borrowed from Start until Stop
        std::vector<float> samples_;
        std::uint64_t frames_{};
        bool known_{};
        double lastSawFrame_{};
        double lastDeviceFrame_{};
    };

    struct Played
    {
        double pace{1.0};
        std::uint64_t clock{};
        std::vector<std::string> records;
    };

    // A System plays the saw by its start clock on the test's device for `seconds`.
    [[nodiscard]] Played PlayOnTheDevice(Listening& listening, const int seconds, const bool correctsDrift = false)
    {
        listening.lines.reserve(static_cast<std::size_t>(seconds) * BlocksPerSecond);
        SystemCore core([&listening](const OutputKind kind) -> std::unique_ptr<IAudioOutput> {
            if (kind == OutputKind::Wasapi)
                return std::make_unique<FastDeviceOutput>(listening);
            return CreateAudioOutput(kind);
        });
        SystemSettings settings;
        settings.blockFrames = BlockFrames;
        settings.correctsDrift = correctsDrift;
        settings.limits.voices = 4;
        listening.core = &core;
        Check(!core.Start(settings).has_value() && core.CorrectsDrift() == correctsDrift, "a System starts on the device");
        const std::variant<SoundId, std::string> sound = core.CreateSound(std::make_shared<SawSource>());
        MixerVoiceStart start;
        start.startClock = listening.sawStartClock;
        const bool plays = std::holds_alternative<SoundId>(sound) && std::holds_alternative<VoiceId>(core.Play(std::get<SoundId>(sound), start));
        Check(plays, "the saw plays by its start clock");
        for (int second = 0; second < seconds; ++second)
            core.Update();
        const Played played{.pace = core.ClockPace(), .clock = core.Clock(), .records = core.TakeRecords()};
        core.Shutdown();
        return played;
    }

    void TestTenMinutesOnADevice()
    {
        constexpr int Seconds = 600;
        for (const double partsPerMillion : {100.0, -100.0})
        {
            Listening listening{.device = DeviceClock{partsPerMillion / 1e6}, .sawStartClock = Rate / 10, .lines = {}};
            const Played played = PlayOnTheDevice(listening, Seconds);
            const double pace = played.pace;
            const std::uint64_t clock = played.clock;

            const std::string name = " (" + std::to_string(partsPerMillion) + " ppm)";
            Check(listening.lines.size() > static_cast<std::size_t>(Seconds - 2) * BlocksPerSecond, "the saw is heard in every block" + name);
            if (listening.lines.size() < 60U * BlocksPerSecond)
                continue;
            // Where the first stream said the line is: the mean of what was heard from an eighth to a quarter of a
            // second, and the saw is heard from a tenth on.
            double sum = 0.0;
            for (std::size_t index = 3; index < 16; ++index)
                sum += listening.lines[index];
            const double reference = sum / 13.0;
            double onTheWay = 0.0, settled = 0.0;
            for (std::size_t index = 0; index < listening.lines.size(); ++index)
            {
                double& furthest = index < 60U * BlocksPerSecond ? onTheWay : settled;
                furthest = std::max(furthest, std::abs(listening.lines[index] - reference));
            }
            const double atTheEnd = listening.lines.back() - reference;
            std::cout << "a System on a device " << partsPerMillion << " ppm off, 10 minutes: clock value C was heard "
                      << onTheWay / FramesPerMillisecond << " ms from its time at the most in the first minute, "
                      << settled / FramesPerMillisecond << " ms after it, " << atTheEnd / FramesPerMillisecond << " ms at the end; pace "
                      << PartsPerMillion(pace) << " ppm\n";
            Check(onTheWay < 0.45 * FramesPerMillisecond, "a sound scheduled by the clock is heard within half a millisecond of its time from the start" + name);
            Check(settled < 0.05 * FramesPerMillisecond, "and at its time for as long as the stream plays: nothing adds up" + name);
            Check(std::abs(PartsPerMillion(pace) + partsPerMillion) < 3.0, "the System's pace is the device's clock, the other way" + name);
            // The clock went with the system clock, not with the device's frames.
            const double systemFrames = listening.device.SystemFrames(static_cast<double>(Seconds) * Rate);
            Check(std::abs(static_cast<double>(clock) - systemFrames) < 0.5 * FramesPerMillisecond + 16.0,
                  "the clock counted the system clock's frames" + name + ": " + std::to_string(clock) + " for " + std::to_string(systemFrames));
            Check(listening.betweenFrames > 0.01, "what is heard there is read between the timeline's frames" + name);
        }
    }

    void TestASystemThatCorrectsDrift()
    {
        // Ten minutes on a device 1500 ppm off: a sound scheduled by the clock is heard at its time.
        constexpr int Seconds = 600;
        for (const double partsPerMillion : {1500.0, -1500.0})
        {
            Listening listening{.device = DeviceClock{partsPerMillion / 1e6}, .sawStartClock = Rate / 10, .lines = {}};
            const Played played = PlayOnTheDevice(listening, Seconds, true);
            constexpr std::size_t FirstMinute = 60U * BlocksPerSecond;
            Check(listening.lines.size() > 2 * FirstMinute, "the saw is heard" + Ppm(partsPerMillion));
            if (listening.lines.size() <= 2 * FirstMinute)
                continue;
            const auto [lowest, highest] = std::minmax_element(listening.lines.begin() + FirstMinute, listening.lines.end());
            std::cout << "a System that corrects drift on a device " << partsPerMillion << " ppm off: after a minute the sound kept within "
                      << (*highest - *lowest) / FramesPerMillisecond << " ms for nine more\n";
            Check(*highest - *lowest < 0.7 * FramesPerMillisecond, "a sound scheduled by the clock is heard at its time" + Ppm(partsPerMillion));
            const auto told = std::ranges::count_if(played.records, [](const std::string& record) { return record.find("moved back to its time") != std::string::npos; });
            Check(told == 1, "the records tell of it, and not at every move: " + std::to_string(told));
        }

        // On usual devices the program's choice changes no sample.
        for (const double partsPerMillion : {13.0, 200.0, -950.0})
        {
            std::vector<float> heard[2];
            std::vector<double> paces[2];
            for (const bool corrects : {false, true})
            {
                Listening listening{.device = DeviceClock{partsPerMillion / 1e6}, .sawStartClock = Rate / 10, .lines = {}};
                listening.heard = &heard[corrects ? 1 : 0];
                listening.paces = &paces[corrects ? 1 : 0];
                static_cast<void>(PlayOnTheDevice(listening, 60, corrects));
            }
            Check(!heard[0].empty() && heard[0] == heard[1] && paces[0] == paces[1], "a device within the pace plays the same samples either way" + Ppm(partsPerMillion));
        }
    }

    // A stream that does not say it plays by a device's clock is mixed as it was: every sample is the timeline's.
    void TestAStreamWithoutItsOwnClock()
    {
        constexpr int Seconds = 60;
        Listening listening{.device = DeviceClock{100.0 / 1e6}, .sawStartClock = Rate / 10, .lines = {}, .ownClock = false};
        const Played played = PlayOnTheDevice(listening, Seconds);
        Check(played.pace == 1.0, "a stream without a clock of its own is not paced");
        Check(played.clock == static_cast<std::uint64_t>(Seconds) * Rate, "its clock counts the frames it was asked for");
        Check(listening.lines.size() > static_cast<std::size_t>(Seconds - 2) * BlocksPerSecond && listening.betweenFrames == 0.0,
              "and what it plays is the timeline's samples, none between two frames");
    }

    // ---- A stream and a reverb under a pace that changes ----

    // The program's side of a streamed sound: bursts of a tone, a quarter of every second, so that a room rings on
    // in between.
    struct ToneStream
    {
        static constexpr std::uint64_t Frames = 40ULL * Rate;

        static Readiness Prepare(void*, std::uint64_t) noexcept { return Readiness::Ready; }
        static std::uint32_t Read(void* const owner, const std::uint64_t frame, float* const samples, const std::uint32_t frames) noexcept
        {
            const auto given = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, Frames - std::min(frame, Frames)));
            for (std::uint32_t index = 0; index < given; ++index)
            {
                const std::uint64_t at = frame + index;
                const bool sounds = at % Rate < Rate / 4;
                const auto value = sounds ? static_cast<float>(0.5 * std::sin(2.0 * std::numbers::pi * 440.0 * static_cast<double>(at % Rate) / Rate)) : 0.0F;
                samples[static_cast<std::size_t>(index) * 2] = value;
                samples[static_cast<std::size_t>(index) * 2 + 1] = value;
            }
            auto& self = *static_cast<ToneStream*>(owner);
            std::uint64_t before = self.readTo.load(std::memory_order_relaxed);
            while (before < frame + given && !self.readTo.compare_exchange_weak(before, frame + given, std::memory_order_relaxed)) {}
            return given;
        }
        [[nodiscard]] PcmStream Stream() noexcept
        {
            return PcmStream{.frames = Frames, .channels = 2, .sampleRate = Rate, .prepare = &Prepare, .read = &Read, .release = nullptr, .owner = this};
        }
        // Whether the stream was read up to `frame`, within five seconds.
        [[nodiscard]] bool WaitUntilReadTo(const std::uint64_t frame) const
        {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (readTo.load(std::memory_order_relaxed) < std::min(frame, Frames))
            {
                if (std::chrono::steady_clock::now() > until)
                    return false;
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            return true;
        }

        // The furthest frame the library has asked for.
        std::atomic<std::uint64_t> readTo{};
    };

    struct RoomMix
    {
        std::vector<float> heard;
        std::vector<double> paces;
    };

    // A System plays the streamed tone into a bus with a reverb on the test's device, and the device keeps all it gets.
    [[nodiscard]] RoomMix MixAStreamInARoom(const double partsPerMillion, const bool ownClock, const int seconds)
    {
        constexpr int BlocksPerUpdate = 10;
        RoomMix mix;
        mix.heard.reserve(static_cast<std::size_t>(seconds) * Rate * 2);
        mix.paces.reserve(static_cast<std::size_t>(seconds) * BlocksPerSecond);
        Listening listening{.device = DeviceClock{partsPerMillion / 1e6}, .sawStartClock = 0, .lines = {}, .ownClock = ownClock};
        listening.blocksPerUpdate = BlocksPerUpdate;
        listening.heard = &mix.heard;
        listening.paces = &mix.paces;
        ToneStream tone;
        SystemCore core([&listening](const OutputKind kind) -> std::unique_ptr<IAudioOutput> {
            if (kind == OutputKind::Wasapi)
                return std::make_unique<FastDeviceOutput>(listening);
            return CreateAudioOutput(kind);
        });
        listening.core = &core;
        SystemSettings settings;
        settings.blockFrames = BlockFrames;
        settings.limits.voices = 4;
        Check(!core.Start(settings).has_value(), "a System starts on the device");
        AudioMixer& mixer = *core.Mixer();
        const std::variant<BusId, std::string> bus = mixer.CreateBus(BusId{});
        Check(std::holds_alternative<BusId>(bus), "a bus is made");
        const std::variant<EffectId, std::string> room = mixer.AddEffect(std::get<BusId>(bus), EffectKind::Reverb);
        const bool rings = std::holds_alternative<EffectId>(room) &&
                           !mixer.SetEffectParameter(std::get<EffectId>(room), EffectParameter::WetDecibels, -6.0F).has_value();
        Check(rings, "the bus gets a reverb");
        const std::variant<SoundId, std::string> sound = core.CreateStream(tone.Stream());
        // The window holds the sound's start before the voice is started: the start is the clock's, not the supply's.
        Check(std::holds_alternative<SoundId>(sound) && tone.WaitUntilReadTo(Rate / 2), "the stream's start is read");
        MixerVoiceStart start;
        start.bus = std::get<BusId>(bus);
        start.startClock = Rate / 10;
        const std::variant<VoiceId, std::string> voice = core.Play(std::get<SoundId>(sound), start);
        Check(std::holds_alternative<VoiceId>(voice) && core.VoiceReadiness(std::get<VoiceId>(voice)) == Readiness::Ready,
              "the streamed voice starts by its start clock");
        bool supplied = true;
        for (int update = 0; update < seconds * BlocksPerSecond / BlocksPerUpdate; ++update)
        {
            // No block is mixed before its samples are in the window: the device plays as fast as it is updated.
            supplied = supplied && tone.WaitUntilReadTo(core.Clock() + Rate / 4);
            core.Update();
        }
        Check(supplied, "the supply keeps ahead of the device");
        // The device asks for nothing more; letting go of the sound tells whether it ever ran out.
        listening.blocksPerUpdate = 0;
        core.ReleaseSound(std::get<SoundId>(sound));
        core.Update();
        for (const std::string& record : core.TakeRecords())
            Check(record.find("ran out") == std::string::npos, "the stream never runs out: " + record);
        core.Shutdown();
        return mix;
    }

    // Gives recorded frames one after the other, as a mixer gives its timeline.
    class RecordedSource final : public IAudioOutputSource
    {
    public:
        explicit RecordedSource(const std::vector<float>& samples) : samples_(samples) {}

        void Render(const AudioOutputBlock& block) noexcept override
        {
            for (std::size_t sample = 0; sample < static_cast<std::size_t>(block.frames) * 2; ++sample)
                block.samples[sample] = at_ + sample < samples_.size() ? samples_[at_ + sample] : 0.0F;
            at_ += static_cast<std::size_t>(block.frames) * 2;
        }

    private:
        // The test's; it outlives this.
        const std::vector<float>& samples_;
        std::size_t at_{};
    };

    // The mixer does not know of the pace: a paced stream asks it for a frame more or less now and then, and what
    // it mixes (a stream's window, a reverb's tail) must be the timeline it mixes for any other stream. So what a
    // paced device hears is what a stream without a pace heard, read at the paced device's paces.
    void TestStreamAndReverbUnderAPace()
    {
        constexpr int Seconds = 30;
        const RoomMix plain = MixAStreamInARoom(0.0, false, Seconds);
        const RoomMix paced = MixAStreamInARoom(100.0, true, Seconds);
        const std::size_t blocks = static_cast<std::size_t>(Seconds) * BlocksPerSecond;
        const bool whole = plain.heard.size() == blocks * BlockFrames * 2 && paced.heard.size() == plain.heard.size() && paced.paces.size() == blocks;
        Check(whole, "both devices were given every block");
        if (!whole)
            return;
        Check(std::ranges::all_of(plain.paces, [](const double pace) { return pace == 1.0; }), "the stream without a clock of its own has no pace");
        const auto [slowest, fastest] = std::ranges::minmax_element(paced.paces);
        Check(*slowest < 1.0 - 50e-6 && *fastest <= 1.0, "the paced stream's pace changes while the clock is learned");

        // The tone and its room are there: sound in the bursts, and a tail in the silence after them.
        double burst = 0.0, tail = 0.0;
        for (std::size_t frame = 0; frame < static_cast<std::size_t>(Rate); ++frame)
        {
            const double value = plain.heard[(static_cast<std::size_t>(Rate) * 5 + Rate / 10 + frame) * 2];
            (frame < static_cast<std::size_t>(Rate) / 4 ? burst : tail) += value * value;
        }
        Check(burst > 100.0 && tail > burst * 1e-4, "the stream is heard and its room rings on after it");

        RecordedSource timeline(plain.heard);
        PacedSource reader;
        reader.Begin(BlockFrames, Rate);
        std::vector<float> expected(static_cast<std::size_t>(BlockFrames) * 2);
        double furthest = 0.0;
        std::size_t differing = 0;
        for (std::size_t block = 0; block < blocks; ++block)
        {
            AudioOutputBlock asked;
            asked.samples = expected;
            asked.frames = BlockFrames;
            reader.Render(timeline, asked, paced.paces[block]);
            for (std::size_t sample = 0; sample < expected.size(); ++sample)
            {
                const double off = std::abs(static_cast<double>(expected[sample]) - paced.heard[block * expected.size() + sample]);
                furthest = std::max(furthest, off);
                differing += off != 0.0 ? 1 : 0;
            }
        }
        std::cout << "a streamed tone in a reverb, 30 s on a device 100 ppm off (pace " << PartsPerMillion(*slowest) << " to "
                  << PartsPerMillion(*fastest) << " ppm): " << differing << " samples differ from the unpaced timeline read at those paces, by "
                  << furthest << " at the most\n";
        Check(differing == 0, "under a changing pace the stream's window and the reverb's tail give the same timeline, sample for sample");
    }
} // namespace

int TestClockPace()
{
    failureCount = 0;
    TestPaceLoop();
    TestDeviceClocks();
    TestShiftOnAMatchedDevice();
    TestClocksBeyondTheLimit();
    TestCorrectedDrift();
    TestCorrectionTurnedOnAndOff();
    TestPacedSource();
    TestMovingThePlace();
    TestTenMinutesOnADevice();
    TestASystemThatCorrectsDrift();
    TestAStreamWithoutItsOwnClock();
    TestStreamAndReverbUnderAPace();
    return failureCount;
}
