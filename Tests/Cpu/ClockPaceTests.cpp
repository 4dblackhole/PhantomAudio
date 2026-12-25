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
            handover.Begin(Rate, TicksPerSecond, true, ownClock);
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
            skipped += join.skippedFrames;
            held += join.heldFrames;
            shifts += join.shifted ? 1 : 0;
            pace = join.pace;
            lowestPace = std::min(lowestPace, pace);
            highestPace = std::max(highestPace, pace);
            // Where the timeline's frame 0 is heard, in frames of system time, by this block.
            line = device.SystemFrames(static_cast<double>(deviceFrames + DeviceLatency + moreLatency + join.heldFrames)) - played;
            played += static_cast<double>(BlockFrames - join.heldFrames) * join.pace;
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
        double pace{1.0};
        double lowestPace{1.0};
        double highestPace{1.0};
        std::uint64_t skipped{};
        std::uint64_t held{};
        int shifts{};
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

    void TestShiftOnAMatchedDevice()
    {
        // The device takes 10 ms longer in the middle of a stream whose clock is being matched: that is a shift, made
        // up for at once by a cut, and what was learned of the clock stays.
        PacedTimeline timeline(100.0 / 1e6);
        const double reference = timeline.Adopt();
        static_cast<void>(timeline.Play(60, reference));
        const double learned = timeline.pace;
        for (int block = 0; block < BlocksPerSecond; ++block)
            timeline.Step(0, 480);
        Check(timeline.shifts == 1 && timeline.skipped > 440 && timeline.skipped < 520,
              "a device that moves by 10 ms is answered by one cut (" + std::to_string(timeline.skipped) + " frames skipped)");
        Check(std::abs(timeline.pace - learned) < 20e-6, "and the pace is what it was (" + std::to_string(PartsPerMillion(timeline.pace)) + " ppm)");
        double furthest = 0.0;
        for (int block = 0; block < 60 * BlocksPerSecond; ++block)
        {
            timeline.Step(0, 480);
            furthest = std::max(furthest, std::abs(timeline.line - reference));
        }
        Check(furthest < 0.3 * FramesPerMillisecond && timeline.shifts == 1,
              "the timeline is heard where it was heard before the device moved (" + std::to_string(furthest / FramesPerMillisecond) + " ms)");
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
            paced.Begin(BlockFrames);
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
            paced.Begin(BlockFrames);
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
            paced.Begin(BlockFrames);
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
        paced.Begin(64);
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
    };

    // A System plays the saw by its start clock on the test's device for `seconds`.
    [[nodiscard]] Played PlayOnTheDevice(Listening& listening, const int seconds)
    {
        listening.lines.reserve(static_cast<std::size_t>(seconds) * BlocksPerSecond);
        SystemCore core([&listening](const OutputKind kind) -> std::unique_ptr<IAudioOutput> {
            if (kind == OutputKind::Wasapi)
                return std::make_unique<FastDeviceOutput>(listening);
            return CreateAudioOutput(kind);
        });
        SystemSettings settings;
        settings.blockFrames = BlockFrames;
        settings.limits.voices = 4;
        Check(!core.Start(settings).has_value(), "a System starts on the device");
        const std::variant<SoundId, std::string> sound = core.CreateSound(std::make_shared<SawSource>());
        MixerVoiceStart start;
        start.startClock = listening.sawStartClock;
        const bool plays = std::holds_alternative<SoundId>(sound) && std::holds_alternative<VoiceId>(core.Play(std::get<SoundId>(sound), start));
        Check(plays, "the saw plays by its start clock");
        for (int second = 0; second < seconds; ++second)
            core.Update();
        const Played played{.pace = core.ClockPace(), .clock = core.Clock()};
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
        reader.Begin(BlockFrames);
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
    TestPacedSource();
    TestTenMinutesOnADevice();
    TestAStreamWithoutItsOwnClock();
    TestStreamAndReverbUnderAPace();
    return failureCount;
}
