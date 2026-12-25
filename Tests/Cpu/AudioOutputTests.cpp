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
    // How long a device in these tests tells its latency by a guess: a tenth of a second, before the stream is
    // checked from its start.
    constexpr int GuessFrames = HandoverRate / 10;

    // A timeline as the mixer backend keeps it: the handover is asked about every block and the clock moves by what
    // is skipped and mixed.
    struct HandoverTimeline
    {
        // A stream the system clock paces, or one that follows no clock. Streams with a clock of their own:
        // ClockPaceTests.
        void Begin(const bool realTime = true) { handover.Begin(HandoverRate, HandoverTicksPerSecond, realTime, false); }

        // `trueLatency` is what the device really takes when the block only guesses it.
        AudioStreamJoin Step(const std::int64_t ticks, const std::uint32_t frames, const std::uint32_t latencyFrames = 0,
                             const std::uint64_t skippedFrames = 0, const std::optional<std::uint32_t> trueLatency = std::nullopt)
        {
            AudioOutputBlock block;
            block.frames = frames;
            block.performanceCounterTicks = ticks;
            block.latencyFrames = latencyFrames;
            block.skippedFrames = skippedFrames;
            const AudioStreamJoin join = handover.Take(block, clock);
            // Whoever mixes skips before it mixes, so a block that is all silence has nothing to skip with.
            Check(join.heldFrames == 0 || join.skippedFrames == 0, "a block that is held skips nothing");
            clock += join.skippedFrames;
            if (join.heldFrames < frames)
                line = ticks * HandoverRate / HandoverTicksPerSecond + trueLatency.value_or(latencyFrames) + join.heldFrames -
                       static_cast<std::int64_t>(clock);
            clock += frames - join.heldFrames;
            shifts += join.shifted ? 1 : 0;
            return join;
        }

        // Plays on for `blocks` blocks of 480 frames, 10 ms apart, from `ticks`. The device says `latency(block)`
        // and the block comes `late(block)` ticks after its time. Returns what was skipped and held in all.
        template <typename Latency, typename Late>
        AudioStreamJoin Play(const std::int64_t ticks, const int blocks, const Latency& latency, const Late& late)
        {
            AudioStreamJoin all;
            for (int block = 0; block < blocks; ++block)
            {
                const AudioStreamJoin join = Step(ticks + block * 10 * HandoverMillisecond + late(block), 480, latency(block));
                all.skippedFrames += join.skippedFrames;
                all.heldFrames += join.heldFrames;
            }
            return all;
        }

        AudioStreamHandover handover;
        // How often a block made up for a shift within its stream.
        int shifts{};
        std::uint64_t clock{};
        // Where the frame at clock 0 is heard, in frames of system time, by the block mixed last.
        std::int64_t line{};
    };

    void TestStreamHandover()
    {
        constexpr std::int64_t Millisecond = HandoverMillisecond;
        constexpr std::int64_t Start = 123'456'789;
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
              "the next stream's first block skips the frames nobody heard: the time that passed less the block handed last");
        Check(timeline.line == line, "after the skip the timeline is heard when it was before");
        last += 200 * Millisecond;
        join = timeline.Step(last + 10 * Millisecond, 480);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "and only its first block is set on the line");
        last += 10 * Millisecond;

        // What waits in the device's buffer is heard that much later, on either side of the change.
        HandoverTimeline buffered;
        buffered.Begin();
        static_cast<void>(buffered.Step(Start, 480, 960));
        const std::int64_t bufferedLine = buffered.line;
        buffered.Begin();
        join = buffered.Step(Start + 200 * Millisecond, 256, 100);
        Check(join.skippedFrames == 9600 + 100 - (960 + 480), "the frames nobody heard run from where the timeline was due to when the new block is heard");
        Check(buffered.line == bufferedLine, "a stream with another latency is heard on the same line");

        // A stream that takes over while frames mixed ahead were still due: the old buffer (2000 frames and the
        // block) was dropped, so the new stream is early. It plays silence until the next frame is due.
        HandoverTimeline early;
        early.Begin();
        static_cast<void>(early.Step(Start, 480, 2000));
        const std::int64_t earlyLine = early.line;
        const std::uint64_t clockBefore = early.clock;
        early.Begin();
        join = early.Step(Start + Millisecond, 256, 300);
        Check(join.skippedFrames == 0 && join.heldFrames == 256, "a stream that is early starts with silence");
        Check(early.clock == clockBefore, "and the clock stands still while it waits");
        std::uint64_t waited = 256;
        for (int block = 1; block < 12; ++block)
        {
            // The device took the blocks at once: each waits behind the ones before.
            join = early.Step(Start + Millisecond, 256, 300 + 256 * static_cast<std::uint32_t>(block));
            waited += join.heldFrames;
        }
        Check(waited == 2000 + 480 - 48 - 300, "the wait is what was mixed ahead less the time that passed and the new latency");
        Check(early.line == earlyLine, "after the wait the timeline is heard when it was before");

        // Device time that passes during the wait ends it sooner; nothing is skipped and waited for at once.
        HandoverTimeline stalled;
        stalled.Begin();
        static_cast<void>(stalled.Step(Start, 480, 2000));
        stalled.Begin();
        join = stalled.Step(Start + Millisecond, 256, 0);
        Check(join.heldFrames == 256, "the wait begins");
        join = stalled.Step(Start + 2 * Millisecond, 256, 0, 5000);
        Check(join.heldFrames == 0 && join.skippedFrames == 5000 - (2000 + 480 - 48 - 256),
              "a standstill longer than the wait ends it and skips the rest");

        // An output that counts the time before its first block as a standstill (a buffer that started empty), on a
        // stream that is early: the two undo each other.
        HandoverTimeline counted;
        counted.Begin();
        static_cast<void>(counted.Step(Start, 480, 2000));
        const std::int64_t countedLine = counted.line;
        counted.Begin();
        join = counted.Step(Start + 15 * Millisecond, 256, 0, 720);
        Check(join.skippedFrames == 0 && join.heldFrames == 256, "a first block that is early waits, whatever the output skipped before it");
        waited = 256;
        for (int block = 1; block < 12; ++block)
        {
            join = counted.Step(Start + 15 * Millisecond, 256, 256 * static_cast<std::uint32_t>(block));
            waited += join.heldFrames;
        }
        Check(waited == 2000 + 480 - 720, "the wait is what is left of what was mixed ahead");
        Check(counted.line == countedLine, "and the timeline is heard when it was before");
        counted.Begin();
        join = counted.Step(Start + 115 * Millisecond, 256, 0, 720);
        Check(join.heldFrames == 0 && join.skippedFrames == 4800 - (256 * 11 + 256),
              "a first block that is late skips what nobody heard, the output's own count included");
        Check(counted.line == countedLine, "and is heard on the line");

        // A device that guesses its latency at first: the stream is set on the line again once it settled.
        HandoverTimeline guessed;
        guessed.Begin();
        static_cast<void>(guessed.Step(Start, 480, 960));
        const std::int64_t trueLine = guessed.line;
        for (int change = 0; change < 5; ++change)
        {
            const std::int64_t opened = Start + (change + 1) * 1000 * Millisecond;
            guessed.Begin();
            // The device really takes 1080 frames and says 960 for the first quarter of a second.
            std::uint64_t corrected = 0;
            for (int block = 0; block < 60; ++block)
            {
                const bool settled = block * 480 >= GuessFrames;
                join = guessed.Step(opened + block * 10 * Millisecond, 480, settled ? 1080 : 960, 0, 1080);
                corrected += block > 0 ? join.skippedFrames : 0;
            }
            Check(corrected == 120, "the guess is made up for once the stream tells its latency");
            Check(guessed.line == trueLine, "and the timeline is heard when it was, however often the stream changes");
        }

        // A stream that is off by less than half a millisecond once it settled is left so, and the next one is set
        // on the line, not on that stream: 50 such streams are off by 20 frames, not by 1000.
        HandoverTimeline near;
        near.Begin();
        static_cast<void>(near.Step(Start, 480, 960));
        const std::int64_t nearLine = near.line;
        for (int change = 0; change < 50; ++change)
        {
            const std::int64_t opened = Start + (change + 1) * 1000 * Millisecond;
            near.Begin();
            for (int block = 0; block < 60; ++block)
            {
                const bool settled = block * 480 >= GuessFrames;
                join = near.Step(opened + block * 10 * Millisecond, 480, settled ? 980 : 960, 0, 980);
                Check(block == 0 || join.skippedFrames + join.heldFrames == 0, "an error this small is not made up for");
            }
            Check(near.line == nearLine + 20, "errors too small to make up for do not add up");
        }

        // Streams that follow each other faster than they play: nothing adds up.
        HandoverTimeline quick;
        quick.Begin();
        static_cast<void>(quick.Step(Start, 480, 960));
        const std::int64_t quickLine = quick.line;
        for (int change = 1; change <= 200; ++change)
        {
            quick.Begin();
            for (int block = 0; block < 3; ++block)
                static_cast<void>(quick.Step(Start + change * 3 * Millisecond, 480, 960 + 480 * static_cast<std::uint32_t>(block)));
        }
        quick.Begin();
        for (int block = 0; block < 40; ++block)
            static_cast<void>(quick.Step(Start + 601 * Millisecond + block * 10 * Millisecond, 480, 960));
        Check(quick.line == quickLine, "200 streams that were closed with sound mixed ahead leave the timeline where it was");

        // A stream that follows no clock neither continues the one before nor is continued.
        timeline.Begin(false);
        join = timeline.Step(last + 300 * Millisecond, 256);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "a stream that follows no clock is not set on the line");
        timeline.Begin();
        join = timeline.Step(last + 900 * Millisecond, 256);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "nor is the stream after it");
        last += 900 * Millisecond;

        // A timeline that starts over continues nothing.
        timeline.handover.Forget();
        timeline.Begin();
        join = timeline.Step(last + 300 * Millisecond, 256);
        Check(join.skippedFrames == 0 && join.heldFrames == 0, "a timeline that started over continues nothing");
        last += 300 * Millisecond;

        // Hours between the streams neither overflow nor drift.
        constexpr std::int64_t Hours = 100;
        timeline.Begin();
        join = timeline.Step(last + HandoverTicksPerSecond * 3600 * Hours, 256);
        Check(join.skippedFrames == static_cast<std::uint64_t>(HandoverRate) * 3600 * Hours - 256,
              "the time between streams is counted exactly over hours");
    }

    // A device that changes how long it takes while its stream plays, as when another program makes the audio
    // engine run at another period: only the latency of its blocks says so.
    void TestShiftsWithinAStream()
    {
        constexpr std::int64_t Start = 987'654'321;
        constexpr std::int64_t Second = HandoverTicksPerSecond;
        const auto onTime = [](int) { return std::int64_t{0}; };
        // A device whose latency is `base`, and `base + step` from block `from` on. The clock moves on with what the
        // device is given, so a shorter latency means the sound is heard earlier.
        const auto stepped = [](const std::uint32_t base, const int from, const int step) {
            return [base, from, step](const int block) { return static_cast<std::uint32_t>(static_cast<int>(base) + (block >= from ? step : 0)); };
        };

        // 10 ms earlier after a second: the timeline waits 480 frames, a quarter of a second after.
        HandoverTimeline early;
        early.Begin();
        AudioStreamJoin all = early.Play(Start, 100, stepped(1440, 0, 0), onTime);
        const std::int64_t line = early.line;
        Check(all.skippedFrames + all.heldFrames == 0 && early.shifts == 0, "a stream that stays where it is owes nothing");
        all = early.Play(Start + Second, 24, stepped(1440, 0, -480), onTime);
        Check(all.skippedFrames + all.heldFrames == 0, "a stream that left the line is not set on it before a quarter of a second passed");
        all = early.Play(Start + Second + 240 * HandoverMillisecond, 100, stepped(960, 0, 0), onTime);
        Check(all.heldFrames == 480 && all.skippedFrames == 0 && early.shifts == 1, "a stream that plays earlier waits, once");
        Check(early.line == line, "and the timeline is heard when it was before");

        // 12.5 ms later: the timeline skips 600 frames.
        all = early.Play(Start + 3 * Second, 26, stepped(960, 0, 600), onTime);
        all = early.Play(Start + 3 * Second + 260 * HandoverMillisecond, 100, stepped(1560, 0, 0), onTime);
        Check(early.shifts == 2 && early.line == line, "a stream that plays later skips, and is heard on the line again");

        // The pattern measured on a device: earlier by 6 ms when another stream opens, later by 12.5 ms eleven
        // seconds after, when it has been closed for a while; the next opens two seconds later. The two do not undo
        // each other, and 12 rounds leave the timeline where it was.
        HandoverTimeline rounds;
        rounds.Begin();
        static_cast<void>(rounds.Play(Start, 100, stepped(1440, 0, 0), onTime));
        const std::int64_t roundsLine = rounds.line;
        std::uint32_t latency = 1440;
        std::int64_t now = Start + Second;
        for (int round = 0; round < 12; ++round)
        {
            // What the device says wobbles for 50 ms after it changed.
            const auto wobbling = [&latency](const int change) {
                return [base = latency, change](const int block) {
                    const int wobble = block < 5 ? (block % 2 == 0 ? 200 : -150) : 0;
                    return static_cast<std::uint32_t>(static_cast<int>(base) + change + wobble);
                };
            };
            static_cast<void>(rounds.Play(now, 1100, wobbling(-288), onTime));
            latency -= 288;
            now += 11 * Second;
            static_cast<void>(rounds.Play(now, 200, wobbling(600), onTime));
            latency += 600;
            now += 2 * Second;
        }
        Check(rounds.shifts == 24, "every shift is made up for once (" + std::to_string(rounds.shifts) + " of 24)");
        Check(rounds.line == roundsLine, "12 rounds of shifts leave the timeline where it was, not 78 ms late");

        // One block that is timed badly, 18 ms off, is forgotten.
        HandoverTimeline outlier;
        outlier.Begin();
        static_cast<void>(outlier.Play(Start, 100, stepped(1440, 0, 0), onTime));
        const std::int64_t outlierLine = outlier.line;
        all = outlier.Play(Start + Second, 200, [](const int block) { return block == 3 ? 1440U + 864U : 1440U; }, onTime);
        Check(all.skippedFrames + all.heldFrames == 0 && outlier.shifts == 0, "a single block that is off moves nothing");
        Check(outlier.line == outlierLine, "and the timeline stays where it was");

        // A stream whose blocks part slowly from the system clock, by 4 ms in five minutes (13 parts in a million) or
        // by forty times that, and that has no clock of its own to match: the line follows; nothing is made up for.
        for (const double partsPerMillion : {13.0, 500.0})
        {
            HandoverTimeline drifting;
            drifting.Begin();
            all = drifting.Play(Start, 30000, [](int) { return 1440U; }, [partsPerMillion](const int block) {
                return static_cast<std::int64_t>(block * 10.0 * HandoverMillisecond * partsPerMillion / 1e6);
            });
            Check(all.skippedFrames + all.heldFrames == 0 && drifting.shifts == 0,
                  "a device clock that parts slowly from the system's is followed, never made up for in steps (" + std::to_string(partsPerMillion) + " ppm)");
        }

        // A device whose blocks are timed unevenly, within 5 ms either way, for a minute: left alone. Then it really
        // moves by 20 ms, and that is made up for.
        HandoverTimeline uneven;
        uneven.Begin();
        std::uint32_t random = 2463534242U;
        const auto unevenLatency = [&random](const std::uint32_t base) {
            return [&random, base](int) {
                random = random * 1664525U + 1013904223U;
                return base + (random >> 8) % 481U - 240U;
            };
        };
        all = uneven.Play(Start, 6000, unevenLatency(2400), onTime);
        Check(all.skippedFrames + all.heldFrames == 0 && uneven.shifts == 0, "a device with uneven blocks is not cut again and again");
        all = uneven.Play(Start + 60 * Second, 300, unevenLatency(2400 + 960), onTime);
        Check(uneven.shifts == 1 && all.skippedFrames > 960 - 240 && all.skippedFrames < 960 + 240,
              "a real shift on such a device is still made up for (" + std::to_string(all.skippedFrames) + " frames for 960)");

        // A device that moves 10 ms back and forth twice a second: after a few times it is left alone.
        HandoverTimeline restless;
        restless.Begin();
        static_cast<void>(restless.Play(Start, 100, stepped(2400, 0, 0), onTime));
        static_cast<void>(restless.Play(Start + Second, 6000, [](const int block) { return block / 50 % 2 == 0 ? 2400U + 480U : 2400U; }, onTime));
        const int atFirst = restless.shifts;
        static_cast<void>(restless.Play(Start + 61 * Second, 6000, [](const int block) { return block / 50 % 2 == 0 ? 2400U + 480U : 2400U; }, onTime));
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
