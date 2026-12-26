#include "AudioOutputTests.h"
#include "MixerTestSupport.h"
#include "Mixer/AudioMixer.h"
#include "Output/AudioOutput.h"
#include "Output/AudioOutputPacer.h"
#include "Output/AudioStreamHandover.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>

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

    // Counts what an output asks of its source.
    class ProbeSource final : public IAudioOutputSource
    {
    public:
        void Render(const AudioOutputBlock& block) noexcept override
        {
            if (blocks.fetch_add(1) == 0)
                firstSkippedFrames.store(block.skippedFrames);
            frames.fetch_add(block.frames);
            skippedFrames.fetch_add(block.skippedFrames);
            wrongSize.fetch_add(block.samples.size() == static_cast<std::size_t>(block.frames) * AudioOutputChannels ? 0 : 1);
            thread.store(std::this_thread::get_id());
        }

        std::atomic<std::uint64_t> blocks{}, frames{}, skippedFrames{}, wrongSize{};
        // What the very first block said was skipped before it.
        std::atomic<std::uint64_t> firstSkippedFrames{};
        std::atomic<std::thread::id> thread{};
    };

    void TestPacer()
    {
        constexpr std::int64_t TicksPerSecond = 10'000'000;
        constexpr std::int64_t Start = 123'456'789;
        AudioOutputPacer pacer;
        pacer.Reset(48000, 480, 4800, Start, TicksPerSecond);
        AudioOutputPacer::Wake wake = pacer.Advance(Start);
        Check(wake.blocks == 10 && wake.skippedFrames == 0, "a pacer first fills its buffer");
        Check(wake.queuedFrames == 0, "nothing waits ahead of the first block of an empty buffer");
        wake = pacer.Advance(Start + TicksPerSecond / 100);
        Check(wake.blocks == 1 && wake.skippedFrames == 0, "a pacer asks for the block that was played");
        Check(wake.queuedFrames == 4800 - 480, "a block waits behind what the buffer still holds");
        wake = pacer.Advance(Start + TicksPerSecond / 100 + TicksPerSecond / 400);
        Check(wake.blocks == 0 && wake.skippedFrames == 0, "a pacer asks for nothing while less than a block was played");
        wake = pacer.Advance(Start + TicksPerSecond * 25 / 1000);
        Check(wake.blocks == 1, "a pacer asks for whole blocks only");
        // The buffer holds 100 ms; a second without a wake leaves it empty for the rest.
        wake = pacer.Advance(Start + TicksPerSecond);
        Check(wake.skippedFrames == 48000 - 12 * 480 && wake.blocks == 10, "a pacer skips what was played from an empty buffer, then fills it");
        wake = pacer.Advance(Start + TicksPerSecond);
        Check(wake.blocks == 0 && wake.skippedFrames == 0, "a pacer asked twice at one time asks for nothing more");
        // Long after the start, the count neither overflows nor drifts.
        constexpr std::int64_t Hours = 100;
        wake = pacer.Advance(Start + TicksPerSecond * 3600 * Hours);
        Check(wake.skippedFrames == static_cast<std::uint64_t>(48000) * 3600 * Hours - 48000 - 4800, "a pacer counts real time exactly over hours");
    }

    constexpr std::int64_t HandoverTicksPerSecond = 10'000'000;
    constexpr std::int64_t HandoverMillisecond = HandoverTicksPerSecond / 1000;
    constexpr int HandoverRate = 48000;
    constexpr std::uint32_t HandoverBlock = 480;

    // A timeline as the mixer backend keeps it: the handover is asked about every block and the clock moves by what
    // is skipped and mixed.
    struct HandoverTimeline
    {
        // A stream a device wakes (its clock runs as the system's; others: ClockPaceTests), or one that follows no clock.
        // `bufferFrames` is what its first wake asks for.
        void Begin(const bool realTime = true, const std::uint32_t bufferFrames = HandoverBlock)
        {
            handover.Begin(HandoverRate, HandoverTicksPerSecond, realTime, realTime, HandoverBlock, bufferFrames);
        }
        // A stream the system clock paces.
        void BeginOnATimer() { handover.Begin(HandoverRate, HandoverTicksPerSecond, true, false, HandoverBlock, HandoverBlock); }

        AudioStreamJoin Step(const std::int64_t ticks, const std::uint32_t frames, const std::uint32_t latencyFrames = 0,
                             const std::uint64_t skippedFrames = 0)
        {
            AudioOutputBlock block;
            block.frames = frames;
            block.performanceCounterTicks = ticks;
            block.latencyFrames = latencyFrames;
            block.skippedFrames = skippedFrames;
            const AudioStreamJoin join = handover.Take(block, clock);
            // Whoever mixes skips before it mixes, so a block that is all silence has nothing to skip with.
            Check(join.heldFrames == 0 || join.skippedFrames == 0, "a block that is held skips nothing");
            clock += join.skippedFrames + frames - join.heldFrames;
            line = ticks * HandoverRate / HandoverTicksPerSecond - static_cast<std::int64_t>(clock);
            shifts += join.shifted ? 1 : 0;
            latencyMoved += join.latencyFrames;
            return join;
        }

        // The first wake of a stream that asks for its whole buffer in blocks of 480 frames, all at `ticks`.
        AudioStreamJoin Fill(const std::int64_t ticks, const std::uint32_t bufferFrames, const std::uint32_t latencyFrames = 0)
        {
            AudioStreamJoin all;
            for (std::uint32_t filled = 0; filled < bufferFrames; filled += HandoverBlock)
                Add(all, Step(ticks, std::min(HandoverBlock, bufferFrames - filled), latencyFrames + filled));
            return all;
        }

        // Plays on for `blocks` blocks of 480 frames, 10 ms apart, from `ticks`. The device says `latency(block)`
        // and the block comes `late(block)` ticks after its time. Returns what was skipped and held in all.
        template <typename Latency, typename Late>
        AudioStreamJoin Play(const std::int64_t ticks, const int blocks, const Latency& latency, const Late& late)
        {
            AudioStreamJoin all;
            for (int block = 0; block < blocks; ++block)
                Add(all, Step(ticks + block * 10 * HandoverMillisecond + late(block), HandoverBlock, latency(block)));
            return all;
        }

        static void Add(AudioStreamJoin& all, const AudioStreamJoin& join)
        {
            all.skippedFrames += join.skippedFrames;
            all.heldFrames += join.heldFrames;
        }

        AudioStreamHandover handover;
        // How often a block made up for a shift within its stream, and by how much the latency was found to change.
        int shifts{};
        std::int64_t latencyMoved{};
        std::uint64_t clock{};
        // The system time, in frames, less the clock as the block mixed last left it: when the timeline is mixed.
        std::int64_t line{};
    };

    void TestStreamHandover()
    {
        constexpr std::int64_t Millisecond = HandoverMillisecond;
        constexpr std::int64_t Start = 123'456'789;
        const auto onTime = [](int) { return std::int64_t{0}; };
        const auto latencyOf = [](const std::uint32_t frames) { return [frames](int) { return frames; }; };
        HandoverTimeline timeline;
        timeline.Begin();
        AudioStreamJoin join = timeline.Step(Start, 480);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "the first stream of a timeline continues nothing");
        const std::int64_t line = timeline.line;
        // The output stood still for 480 frames and says so.
        join = timeline.Step(Start + 20 * Millisecond, 480, 0, 480);
        Check(join.skippedFrames == 480 && join.heldFrames == 0, "what passes between the blocks of one stream is the output's to count");
        std::int64_t last = Start + 20 * Millisecond;

        // The stream stops, and the next one asks for its first block 200 ms after the last block was asked for.
        timeline.Begin();
        join = timeline.Step(last + 200 * Millisecond, 480);
        Check(join.skippedFrames == 9600 - 480 && join.heldFrames == 0,
              "the next stream's first block skips the frames nobody mixed: the time that passed less the block it asks for");
        Check(timeline.line == line, "after the skip the timeline is mixed when it was before");
        last += 200 * Millisecond;
        join = timeline.Step(last + 10 * Millisecond, 480);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "and only its first block is set on the line");
        last += 10 * Millisecond;

        // How long the devices take is not made up for: another latency, however long, changes nothing.
        for (const std::uint32_t latency : {0U, 100U, 4800U, 24000U})
        {
            HandoverTimeline other;
            other.Begin();
            static_cast<void>(other.Play(Start, 100, latencyOf(960), onTime));
            const std::int64_t before = other.line;
            other.Begin();
            AudioStreamJoin all = other.Play(Start + 1190 * Millisecond, 100, latencyOf(latency), onTime);
            Check(all.skippedFrames == 9600 - 480 && all.heldFrames == 0 && other.line == before,
                  "a device that takes " + std::to_string(latency) + " frames is mixed when the one before was");
            Check(other.shifts == 0 && other.latencyMoved == 0, "and its own latency is no change of latency");
        }

        // A stream with a longer buffer mixes that much more at its first wake, and skips that much less.
        for (const std::uint32_t buffer : {480U, 1056U, 4800U})
        {
            HandoverTimeline buffered;
            buffered.Begin();
            static_cast<void>(buffered.Step(Start, 480));
            const std::int64_t bufferedLine = buffered.line;
            buffered.Begin(true, buffer);
            const AudioStreamJoin all = buffered.Fill(Start + 200 * Millisecond, buffer);
            Check(all.skippedFrames == 9600 - buffer && buffered.line == bufferedLine,
                  "a stream that fills " + std::to_string(buffer) + " frames first skips what is left of the time that passed");
        }

        // A stream that takes over sooner than its buffer lasts would be mixed ahead: it plays silence first.
        HandoverTimeline early;
        early.Begin();
        static_cast<void>(early.Step(Start, 480));
        const std::int64_t earlyLine = early.line;
        const std::uint64_t clockBefore = early.clock;
        early.Begin(true, 1056);
        join = early.Step(Start + 5 * Millisecond, 480);
        Check(join.skippedFrames == 0 && join.heldFrames == 480, "a stream that is early starts with silence");
        Check(early.clock == clockBefore, "and the clock stands still while it waits");
        join = early.Step(Start + 5 * Millisecond, 480, 480);
        Check(join.heldFrames == 1056 - 240 - 480, "the wait is what the buffer takes less the time that passed");
        static_cast<void>(early.Step(Start + 5 * Millisecond, 96, 960));
        Check(early.line == earlyLine, "after the wait the timeline is mixed when it was before");

        // Device time that passes during the wait ends it sooner; nothing is skipped and waited for at once.
        HandoverTimeline stalled;
        stalled.Begin();
        static_cast<void>(stalled.Step(Start, 480));
        stalled.Begin(true, 2400);
        join = stalled.Step(Start, 480);
        Check(join.heldFrames == 480, "the wait begins");
        join = stalled.Step(Start + 2 * Millisecond, 480, 0, 5000);
        Check(join.heldFrames == 0 && join.skippedFrames == 5000 - (2400 - 480),
              "a standstill longer than the wait ends it and skips the rest");

        // An output that counts the time before its first block as a standstill: it is counted once.
        HandoverTimeline counted;
        counted.Begin();
        static_cast<void>(counted.Step(Start, 480));
        const std::int64_t countedLine = counted.line;
        counted.Begin();
        join = counted.Step(Start + 100 * Millisecond, 480, 0, 720);
        Check(join.heldFrames == 0 && join.skippedFrames == 4800 - 480, "a first block that is late skips what nobody mixed, the output's own count included");
        counted.Begin();
        join = counted.Step(Start + 105 * Millisecond, 480, 0, 720);
        Check(join.skippedFrames == 0 && join.heldFrames == 240, "a first block that is early waits, whatever the output skipped before it");
        Check(counted.line == countedLine, "and the timeline is mixed when it was before");

        // A device that guesses its latency for its first tenth of a second: nothing comes of it.
        HandoverTimeline guessed;
        guessed.Begin();
        static_cast<void>(guessed.Play(Start, 100, latencyOf(960), onTime));
        const std::int64_t trueLine = guessed.line;
        for (int change = 0; change < 5; ++change)
        {
            guessed.Begin();
            static_cast<void>(guessed.Play(Start + (change + 1) * 2000 * Millisecond, 100, [](const int block) { return block < 10 ? 960U : 1080U; }, onTime));
            Check(guessed.line == trueLine && guessed.latencyMoved == 0 && guessed.shifts == 0, "a latency that is guessed at first moves nothing");
        }

        // A stream that wakes later after its first block than that one said, by 20 frames: left so, as less than half a
        // millisecond, and the next one is set on the line, not on that stream: 50 of them are off by 20 frames, not by
        // 1000. By 240 frames: set on the line again after a quarter of a second.
        for (const int frames : {20, -20, 240, -240})
        {
            HandoverTimeline near;
            near.Begin();
            static_cast<void>(near.Play(Start, 100, latencyOf(960), onTime));
            const std::int64_t nearLine = near.line;
            const bool left = std::abs(frames) < 24;
            const std::int64_t off = static_cast<std::int64_t>(frames) * HandoverTicksPerSecond / HandoverRate;
            for (int change = 0; change < 50; ++change)
            {
                near.Begin();
                static_cast<void>(near.Play(Start + (change + 1) * 2000 * Millisecond, 100, latencyOf(960), [off](const int block) { return block == 0 ? 0 : off; }));
                Check(std::abs(near.line - nearLine - (left ? frames : 0)) <= 1,
                      "a stream that wakes " + std::to_string(frames) + " frames later than its first block said does not add up");
            }
            Check(near.shifts == 0, "and is no shift within a stream");
        }

        // Streams that follow each other faster than they play: nothing adds up.
        HandoverTimeline quick;
        quick.Begin();
        static_cast<void>(quick.Step(Start, 480, 960));
        const std::int64_t quickLine = quick.line;
        for (int change = 1; change <= 200; ++change)
        {
            quick.Begin(true, 1440);
            static_cast<void>(quick.Fill(Start + change * 3 * Millisecond, 1440));
        }
        quick.Begin();
        static_cast<void>(quick.Play(Start + 700 * Millisecond, 40, latencyOf(960), onTime));
        Check(quick.line == quickLine, "200 streams that were closed with sound mixed ahead leave the timeline where it was");

        // A stream that follows no clock neither continues the one before nor is continued.
        timeline.Begin(false);
        join = timeline.Step(last + 300 * Millisecond, 256);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "a stream that follows no clock is not set on the line");
        timeline.Begin();
        join = timeline.Step(last + 900 * Millisecond, 480);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "nor is the stream after it");
        last += 900 * Millisecond;

        // A timeline that starts over continues nothing.
        timeline.handover.Forget();
        timeline.Begin();
        join = timeline.Step(last + 300 * Millisecond, 480);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "a timeline that started over continues nothing");
        last += 300 * Millisecond;

        // Hours between the streams neither overflow nor drift.
        constexpr std::int64_t Hours = 100;
        timeline.Begin();
        join = timeline.Step(last + HandoverTicksPerSecond * 3600 * Hours, 480);
        Check(join.skippedFrames == static_cast<std::uint64_t>(HandoverRate) * 3600 * Hours - 480,
              "the time between streams is counted exactly over hours");
    }

    // A device that changes while its stream plays, as when another program makes the audio engine run at another period:
    // it takes longer or shorter from then on (its blocks say so), and on the way it may take fewer frames than the time
    // that passes (its blocks come later).
    void TestShiftsWithinAStream()
    {
        constexpr std::int64_t Start = 987'654'321;
        constexpr std::int64_t Second = HandoverTicksPerSecond;
        constexpr std::int64_t Frame480 = 10 * HandoverMillisecond;
        const auto onTime = [](int) { return std::int64_t{0}; };
        const auto lateBy = [](const std::int64_t ticks) { return [ticks](int) { return ticks; }; };
        const auto latencyOf = [](const std::uint32_t frames) { return [frames](int) { return frames; }; };

        // Another latency is taken as it is.
        HandoverTimeline latency;
        latency.BeginOnATimer();
        AudioStreamJoin all = latency.Play(Start, 100, latencyOf(1440), onTime);
        const std::int64_t line = latency.line;
        Check(all.skippedFrames + all.heldFrames == 0 && latency.shifts == 0, "a stream that stays where it is owes nothing");
        all = latency.Play(Start + Second, 200, latencyOf(960), onTime);
        Check(all.skippedFrames + all.heldFrames == 0 && latency.shifts == 0, "a device that takes 10 ms less is not waited for");
        Check(latency.latencyMoved == -480 && latency.line == line, "it is noted and the timeline is mixed when it was");
        all = latency.Play(Start + 3 * Second, 200, latencyOf(1560), onTime);
        Check(all.skippedFrames + all.heldFrames == 0 && latency.shifts == 0, "a device that takes 12.5 ms more skips nothing");
        Check(latency.latencyMoved == 120 && latency.line == line, "it is noted as well");

        // Frames the device did not take are skipped, once, a quarter of a second after; frames it took too many of are
        // waited for.
        HandoverTimeline lost;
        lost.BeginOnATimer();
        static_cast<void>(lost.Play(Start, 100, latencyOf(1440), onTime));
        const std::int64_t lostLine = lost.line;
        all = lost.Play(Start + Second, 24, latencyOf(1440), lateBy(Frame480));
        Check(all.skippedFrames + all.heldFrames == 0, "a stream that left the line is not set on it before a quarter of a second passed");
        all = lost.Play(Start + Second + 24 * Frame480, 276, latencyOf(1440), lateBy(Frame480));
        Check(all.skippedFrames == 480 && all.heldFrames == 0 && lost.shifts == 1, "frames that were not taken are skipped, once");
        Check(lost.line == lostLine && lost.latencyMoved == 0, "and the timeline is mixed when it was before");
        all = lost.Play(Start + 4 * Second, 200, latencyOf(1440), onTime);
        Check(all.heldFrames == 480 && all.skippedFrames == 0 && lost.shifts == 2 && lost.line == lostLine, "frames taken too many are waited for");

        // Both at once, as measured on a device: it takes 7.9 ms longer and did not take 5.8 ms of frames on the way.
        // Only those are skipped. And back, 40 times: nothing adds up.
        constexpr std::uint32_t Longer = 379;
        constexpr std::int64_t NotTaken = 58 * HandoverMillisecond / 10;
        constexpr std::int64_t NotTakenFrames = NotTaken * HandoverRate / HandoverTicksPerSecond;
        HandoverTimeline both;
        both.BeginOnATimer();
        static_cast<void>(both.Play(Start, 100, latencyOf(1440), onTime));
        const std::int64_t bothLine = both.line;
        for (int round = 0; round < 40; ++round)
        {
            const std::int64_t at = Start + (1 + round * 16) * Second;
            // What the device says wobbles for 50 ms after it changed.
            const auto wobbling = [](const std::uint32_t base) {
                return [base](const int block) { return base + (block < 5 ? (block % 2 == 0 ? 200U : 50U) : 0U); };
            };
            all = both.Play(at, 800, wobbling(1440 + Longer), lateBy(NotTaken));
            Check(std::abs(static_cast<std::int64_t>(all.skippedFrames) - NotTakenFrames) <= 1 && all.heldFrames == 0, "only what was not taken is skipped");
            Check(std::abs(both.line - bothLine) <= 1, "so the timeline is mixed when it was before");
            all = both.Play(at + 8 * Second, 800, wobbling(1440), onTime);
            Check(std::abs(static_cast<std::int64_t>(all.heldFrames) - NotTakenFrames) <= 1 && all.skippedFrames == 0, "only what was taken too much is waited for");
            Check(std::abs(both.line - bothLine) <= 1, "and the timeline is mixed when it was before that");
        }
        Check(both.shifts == 80, "every shift is made up for once (" + std::to_string(both.shifts) + " of 80)");

        // The period changes and with it how much one wake asks for: 128 frames, then 480. The mean moment between two
        // wakes stays on the line, so a wake that asks for more leaves the clock that much further on.
        HandoverTimeline period;
        period.handover.Begin(HandoverRate, HandoverTicksPerSecond, true, false, HandoverBlock, 1056);
        const auto ticksOf = [](const std::int64_t frames) { return Start + frames * HandoverTicksPerSecond / HandoverRate; };
        std::int64_t taken = 0;
        std::uint64_t made = 0;
        for (int round = 0; round < 6; ++round)
            for (const std::uint32_t frames : {128U, 480U})
                for (const std::int64_t end = taken + 10 * HandoverRate; taken < end; taken += frames)
                {
                    // A wake that asks for 128 frames comes 176 frames sooner after the middle of what it asks for.
                    const AudioStreamJoin join = period.Step(ticksOf(taken + frames / 2), frames, 1440);
                    made += join.skippedFrames + join.heldFrames;
                }
        Check(made == 0 && period.shifts == 0, "another period alone is made up for by nothing (" + std::to_string(made) + " frames)");

        // One block that is timed badly, 18 ms off, is forgotten.
        HandoverTimeline outlier;
        outlier.BeginOnATimer();
        static_cast<void>(outlier.Play(Start, 100, latencyOf(1440), onTime));
        const std::int64_t outlierLine = outlier.line;
        all = outlier.Play(Start + Second, 200, [](const int block) { return block == 3 ? 1440U + 864U : 1440U; }, onTime);
        Check(all.skippedFrames + all.heldFrames == 0 && outlier.shifts == 0, "a single block that is off moves nothing");
        Check(outlier.line == outlierLine && outlier.latencyMoved == 0, "and the timeline stays where it was");

        // A wake that is late, and says so by a shorter latency, moves nothing either, however often it happens.
        HandoverTimeline lateWakes;
        lateWakes.BeginOnATimer();
        std::uint32_t random = 2463534242U;
        const auto next = [&random](const std::uint32_t range) {
            random = random * 1664525U + 1013904223U;
            return (random >> 8) % range;
        };
        made = 0;
        for (int block = 0; block < 6000; ++block)
        {
            const std::uint32_t late = block % 3 == 0 ? next(240) : 0;
            const AudioStreamJoin join = lateWakes.Step(ticksOf(block * 480LL + late), 480, 1440 - late);
            made += join.skippedFrames + join.heldFrames;
        }
        Check(made == 0 && lateWakes.latencyMoved == 0, "wakes that are up to 5 ms late are not taken for another latency");

        // A thread that a coarse timer wakes: whole blocks for what was played since, several at once or none, and now and
        // then held for 40 ms. Nothing changed, so nothing is made up for, and a stream that takes over from another one is
        // mixed when it was.
        for (const std::uint32_t frames : {64U, 256U, 480U})
        {
            HandoverTimeline timer;
            constexpr std::int64_t Buffer = 4800;
            std::int64_t now = 0;
            std::int64_t cut = 0;
            std::int64_t moved = 0;
            constexpr int Streams = 20;
            constexpr std::int64_t StreamFrames = 3LL * HandoverRate;
            std::int64_t reference = 0;
            std::int64_t furthest = 0;
            double first = 0.0;
            double apart = 0.0;
            for (int stream = 0; stream < Streams; ++stream)
            {
                timer.handover.Begin(HandoverRate, HandoverTicksPerSecond, true, false, frames, static_cast<std::uint32_t>(Buffer));
                const std::int64_t opened = now;
                std::int64_t given = 0;
                double area = 0.0;
                double length = 0.0;
                while (now < opened + StreamFrames)
                {
                    const std::int64_t played = now - opened;
                    const bool settled = played > HandoverRate;
                    for (; given + frames <= played + Buffer; given += frames)
                    {
                        const AudioStreamJoin join = timer.Step(ticksOf(now), frames, static_cast<std::uint32_t>(given - played));
                        cut += settled ? static_cast<std::int64_t>(join.skippedFrames + join.heldFrames) : 0;
                    }
                    const bool held = next(40) == 0;
                    const std::int64_t wait = held ? 1920 : 240 + next(512);
                    area += settled && !held ? static_cast<double>(wait) * (static_cast<double>(now - static_cast<std::int64_t>(timer.clock)) + wait / 2.0) : 0.0;
                    length += settled && !held ? static_cast<double>(wait) : 0.0;
                    now += wait;
                }
                // When the stream is heard is exact: what is given and not yet played, against the clock.
                const std::int64_t heard = opened + given - static_cast<std::int64_t>(timer.clock);
                reference = stream == 1 ? heard : reference;
                furthest = std::max(furthest, stream > 1 ? std::abs(heard - reference) : 0);
                first = stream == 0 ? area / length : first;
                apart = std::max(apart, std::abs(area / length - first));
                moved += std::abs(timer.latencyMoved);
            }
            std::cout << "a coarse timer with blocks of " << frames << ": " << Streams << " streams within " << furthest
                      << " frames of each other, mixed within " << apart * 1000.0 / HandoverRate << " ms of the first\n";
            Check(cut == 0 && moved == 0 && timer.shifts == 0, "a coarse timer is no change of the device (" + std::to_string(cut) + " frames)");
            Check(furthest <= 1, "streams on a timer follow each other without parting");
            // The first one says where it is mixed by its waits of 5 to 15 ms, the others by their first block: half a
            // wait and half a block between them.
            Check(apart < 7.5 * HandoverRate / 1000, "and stay near when the first one was mixed");
        }

        // A stream whose blocks part slowly from the system clock, by 4 ms in five minutes (13 parts in a million) or
        // by forty times that, and that has no clock of its own to match: the line follows; nothing is made up for.
        for (const double partsPerMillion : {13.0, 500.0})
        {
            HandoverTimeline drifting;
            drifting.BeginOnATimer();
            all = drifting.Play(Start, 30000, latencyOf(1440), [partsPerMillion](const int block) {
                return static_cast<std::int64_t>(block * 10.0 * HandoverMillisecond * partsPerMillion / 1e6);
            });
            Check(all.skippedFrames + all.heldFrames == 0 && drifting.shifts == 0,
                  "a device clock that parts slowly from the system's is followed, never made up for in steps (" + std::to_string(partsPerMillion) + " ppm)");
        }

        // A device whose blocks are timed unevenly, within 5 ms either way, for a minute: left alone. Then it really
        // misses 20 ms, and that is made up for.
        HandoverTimeline uneven;
        uneven.BeginOnATimer();
        const auto unevenLatency = [&next](int) { return 2400U + next(481) - 240U; };
        all = uneven.Play(Start, 6000, unevenLatency, onTime);
        Check(all.skippedFrames + all.heldFrames == 0 && uneven.shifts == 0, "a device with uneven blocks is not cut again and again");
        all = uneven.Play(Start + 60 * Second, 300, unevenLatency, lateBy(2 * Frame480));
        Check(uneven.shifts == 1 && all.skippedFrames > 960 - 240 && all.skippedFrames < 960 + 240,
              "a real shift on such a device is still made up for (" + std::to_string(all.skippedFrames) + " frames for 960)");

        // A device whose latency goes 10 ms back and forth twice a second: nothing is made up for.
        HandoverTimeline wavering;
        wavering.BeginOnATimer();
        all = wavering.Play(Start, 6000, [](const int block) { return block / 50 % 2 == 0 ? 2400U + 480U : 2400U; }, onTime);
        Check(all.skippedFrames + all.heldFrames == 0 && wavering.shifts == 0, "a latency that goes back and forth is never made up for");

        // One that misses 10 ms and takes them twice a second: after a few times it is left alone.
        HandoverTimeline restless;
        restless.BeginOnATimer();
        const auto backAndForth = [](const int block) { return block / 50 % 2 == 0 ? std::int64_t{Frame480} : std::int64_t{0}; };
        static_cast<void>(restless.Play(Start, 100, latencyOf(2400), onTime));
        static_cast<void>(restless.Play(Start + Second, 6000, latencyOf(2400), backAndForth));
        const int atFirst = restless.shifts;
        static_cast<void>(restless.Play(Start + 61 * Second, 6000, latencyOf(2400), backAndForth));
        std::cout << "a device that moves back and forth twice a second: made up for " << atFirst << " times in the first minute, "
                  << restless.shifts - atFirst << " in the second\n";
        Check(atFirst <= 12 && restless.shifts == atFirst, "a device that keeps moving back and forth is left alone after a few times");
    }

    void TestOffline()
    {
        const std::unique_ptr<IAudioOutput> output = CreateOfflineAudioOutput();
        ProbeSource probe;
        Check(output->Kind() == OutputKind::Offline, "the offline output says what it is");
        Check(output->Start(probe).has_value(), "an output that is not open does not start");
        const auto devices = output->Devices();
        Check(std::holds_alternative<std::vector<AudioDeviceInfo>>(devices) && std::get<std::vector<AudioDeviceInfo>>(devices).empty(),
              "the offline output has no devices");
        const auto opened = output->Open(AudioOutputRequest{std::nullopt, 44100, 128});
        Check(std::holds_alternative<AudioOutputStream>(opened), "the offline output opens");
        if (const AudioOutputStream* const stream = std::get_if<AudioOutputStream>(&opened))
        {
            const bool asAsked = stream->sampleRate == 44100 && stream->blockFrames == 128;
            Check(asAsked && stream->bufferFrames == 0 && !stream->deviceIndex, "the offline output opens what was asked for, without a device");
            Check(!stream->realTime, "the offline output's stream follows no clock");
        }
        static_cast<void>(output->Update());
        Check(probe.blocks == 0, "an output that was not started renders nothing");
        Check(!output->Start(probe).has_value(), "the offline output starts");
        for (int update = 0; update < 3; ++update)
            static_cast<void>(output->Update());
        Check(probe.blocks == 3 && probe.frames == 3 * 128, "the offline output renders one block per Update");
        Check(probe.skippedFrames == 0 && probe.wrongSize == 0, "the offline output never skips");
        Check(probe.thread.load() == std::this_thread::get_id(), "the offline output renders on the thread that updates it");
        output->Stop();
        static_cast<void>(output->Update());
        Check(probe.blocks == 3, "a stopped output renders nothing");

        const auto defaults = CreateOfflineAudioOutput()->Open(AudioOutputRequest{});
        const AudioOutputStream* const stream = std::get_if<AudioOutputStream>(&defaults);
        Check(stream != nullptr && stream->sampleRate == 48000 && stream->blockFrames == 256, "the offline output defaults to 48000 Hz and 256 frames");
        Check(std::holds_alternative<std::string>(CreateOfflineAudioOutput()->Open(AudioOutputRequest{std::nullopt, 0, 0})), "a rate of 0 is refused");
    }

    void TestNoSound()
    {
        const std::unique_ptr<IAudioOutput> output = CreateNoSoundAudioOutput();
        ProbeSource probe;
        const auto opened = output->Open(AudioOutputRequest{});
        const AudioOutputStream* const stream = std::get_if<AudioOutputStream>(&opened);
        Check(stream != nullptr && output->Kind() == OutputKind::NoSound, "the silent output opens");
        if (stream == nullptr)
            return;
        Check(stream->sampleRate == 48000 && stream->blockFrames == 480 && stream->bufferFrames == 4800, "the silent output defaults to 48000 Hz, 10 ms blocks and a 100 ms buffer");
        Check(stream->realTime, "the silent output's stream follows the system clock");
        const auto begin = std::chrono::steady_clock::now();
        Check(!output->Start(probe).has_value(), "the silent output starts");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        output->Stop();
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        const std::uint64_t handed = probe.frames + probe.skippedFrames;
        const auto most = static_cast<std::uint64_t>(seconds * stream->sampleRate) + stream->bufferFrames + stream->blockFrames;
        Check(handed >= 48000 / 4 && handed <= most,
              "the silent output asks for sound at the pace of the clock (" + std::to_string(handed) + " frames in " + std::to_string(seconds) + " s)");
        Check(probe.wrongSize == 0 && probe.thread.load() != std::this_thread::get_id(), "the silent output renders whole blocks on its own thread");
        Check(probe.firstSkippedFrames == 0, "the first block of a stream reports no standstill: the time before it was not the device's");
        const std::uint64_t afterStop = probe.blocks;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Check(probe.blocks == afterStop, "no block is asked for once Stop has returned");
        Check(!output->Start(probe).has_value(), "a stopped output starts again");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        output->Close();
        Check(probe.blocks > afterStop, "an output started again renders again");
        Check(output->Start(probe).has_value(), "a closed output does not start");
    }

    // The mixer behind an output: what the Client starts is rendered by the output's thread.
    void TestMixerBehindOutput()
    {
        AudioMixer mixer{Limits{}};
        const std::unique_ptr<IAudioOutput> output = CreateNoSoundAudioOutput();
        const auto opened = output->Open(AudioOutputRequest{});
        const AudioOutputStream* const stream = std::get_if<AudioOutputStream>(&opened);
        if (stream == nullptr)
            return;
        mixer.Configure(stream->sampleRate);
        MemoryMixerSource source(2, 48000, std::vector<float>(2 * 4800, 0.5F));
        Check(!output->Start(mixer).has_value(), "the silent output starts with the mixer as its source");
        MixerVoiceStart start;
        start.source = &source;
        const auto voice = mixer.StartVoice(start);
        Check(std::holds_alternative<VoiceId>(voice), "a voice starts while the output runs");
        bool ended = false;
        for (int wait = 0; wait < 200 && !ended; ++wait)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            mixer.Collect();
            ended = std::holds_alternative<VoiceId>(voice) && !mixer.IsVoiceLive(std::get<VoiceId>(voice));
        }
        Check(ended, "the output's thread plays a voice to its end");
        // The voice is 4800 frames long, and the output's first wake may have mixed exactly that much.
        Check(mixer.Clock() >= 4800, "the mixer's clock moves with the output");
        output->Close();
    }
}

int TestAudioOutputs()
{
    failureCount = 0;
    TestPacer();
    TestStreamHandover();
    TestShiftsWithinAStream();
    TestOffline();
    TestNoSound();
    TestMixerBehindOutput();
    return failureCount;
}
