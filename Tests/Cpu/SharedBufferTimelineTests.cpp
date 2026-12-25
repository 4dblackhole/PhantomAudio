#include "SharedBufferTimelineTests.h"
#include "Output/Wasapi/SharedBufferTimeline.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <utility>

using namespace PhantomAudio;

namespace
{
    constexpr std::int64_t CounterFrequency = 10'000'000;
    constexpr double CountersPerMillisecond = 10'000.0;

    int failureCount = 0;

    void Check(const bool condition, const std::string& description)
    {
        if (!condition)
        {
            ++failureCount;
            std::cerr << "FAILED: " << description << '\n';
        }
    }

    struct EngineCase
    {
        std::string_view name;
        int streamRate{};
        int engineRate{};
        std::uint32_t engineFrames{};
        std::uint32_t bufferFrames{};
    };

    // Windows' audio engine and the device behind it, in simulated QPC time: what the timeline has to work out from
    // the outside is known here.
    class SimulatedEngine
    {
    public:
        SimulatedEngine(const EngineCase& engine, const double firstTick)
            : engine_(engine), engineFrames_(engine.engineFrames), nextTick_(firstTick)
        {
        }

        void SetEngineFrames(const std::uint32_t frames) { engineFrames_ = frames; }

        // Runs every tick up to `now`.
        void RunTo(const double now)
        {
            while (nextTick_ <= now)
            {
                const double wanted = static_cast<double>(engineFrames_) * engine_.streamRate / engine_.engineRate;
                const double taken = std::min(wanted, buffered_);
                buffered_ -= taken;
                // The tick's first frame is heard one device period later.
                heardFrame_ = written_ - buffered_ - taken;
                heardTaken_ = taken;
                heardFrom_ = nextTick_ + DeviceDelay;
                if (written_ > 0.0)
                    silence_ += wanted - taken;
                nextTick_ += PeriodCounters();
                ++ticks_;
            }
        }
        void Write(const std::uint32_t frames)
        {
            written_ += frames;
            buffered_ += frames;
        }

        // The buffer only gives whole frames.
        [[nodiscard]] std::uint32_t Buffered() const { return static_cast<std::uint32_t>(std::ceil(buffered_ - 1e-6)); }
        [[nodiscard]] double NextTick() const { return nextTick_; }
        [[nodiscard]] int Ticks() const { return ticks_; }
        [[nodiscard]] double Silence() const { return silence_; }
        [[nodiscard]] double PeriodCounters() const
        {
            return static_cast<double>(engineFrames_) * CounterFrequency / engine_.engineRate * ClockRatio;
        }
        // Frames until a frame written now is heard.
        [[nodiscard]] double Latency(const double now) const
        {
            const double period = static_cast<double>(engineFrames_) * engine_.streamRate / engine_.engineRate;
            const double ticksToWait = std::floor(buffered_ / period + 1e-9);
            const double inTick = buffered_ - ticksToWait * period;
            const double heard = nextTick_ + ticksToWait * PeriodCounters() + DeviceDelay;
            return (heard - now) * engine_.streamRate / CounterFrequency + inTick;
        }
        // The frame the speaker plays now; it stops at the last one played while there is nothing to play.
        [[nodiscard]] double Position(const double now) const
        {
            const double since = std::max(0.0, (now - heardFrom_) * engine_.streamRate / CounterFrequency);
            return heardFrame_ + std::min(since, heardTaken_);
        }

    private:
        // The device's clock against QPC, as far apart as real ones are.
        static constexpr double ClockRatio = 1.00002;
        // No longer than the shortest period, so that one tick is enough to know what is heard.
        static constexpr double DeviceDelay = 0.0;

        EngineCase engine_;
        std::uint32_t engineFrames_{};
        int ticks_{};
        double nextTick_{};
        double written_{};
        double buffered_{};
        double silence_{};
        double heardFrame_{};
        double heardTaken_{};
        double heardFrom_{};
    };

    // The output's thread over that engine: wakes, fills the buffer and stands still when told.
    class SimulatedStream
    {
    public:
        SimulatedStream(const EngineCase& engine, const std::uint32_t seed)
            : engine_(engine), windows_(engine, StartCounter + 3.0 * CountersPerMillisecond),
              timeline_({CounterFrequency, engine.streamRate, engine.engineRate, engine.engineFrames, 32}),
              random_(seed)
        {
            Fill(false);
        }

        // Waits for the stream's event and fills the buffer. A tick since the last wait has signalled it already.
        void Wake()
        {
            windows_.RunTo(now_);
            if (std::exchange(ticksSeen_, windows_.Ticks()) != windows_.Ticks())
            {
                Fill(false);
                return;
            }
            now_ = windows_.NextTick();
            // Most wakes are prompt; some come late.
            now_ += (Chance() < 0.05 ? 3.0 * Chance() : 0.1 * Chance()) * CountersPerMillisecond;
            windows_.RunTo(now_);
            ticksSeen_ = windows_.Ticks();
            Fill(true);
        }
        void StandStill(const double milliseconds)
        {
            now_ += milliseconds * CountersPerMillisecond;
            Fill(false);
        }
        // The thread stands still while the source mixes the next block.
        void StandStillInRender(const double milliseconds) { renderStall_ = milliseconds * CountersPerMillisecond; }

        // The thread stands still between its last look at the buffer and the next write.
        void StandStillBeforeWrite(const double milliseconds) { writeStall_ = milliseconds * CountersPerMillisecond; }

        [[nodiscard]] SimulatedEngine& Windows() { return windows_; }
        [[nodiscard]] double Skipped() const { return skipped_; }
        [[nodiscard]] double LatencyError() const { return latencyError_; }

    private:
        static constexpr double StartCounter = 5e9;

        double Chance() { return std::uniform_real_distribution<double>(0.0, 1.0)(random_); }

        std::uint32_t Observe(const bool woken)
        {
            windows_.RunTo(now_);
            std::uint32_t buffered = windows_.Buffered();
            const auto counter = static_cast<std::int64_t>(now_);
            if (const std::int64_t from = timeline_.ObserveFrom(counter, buffered, woken); from > counter)
            {
                now_ = static_cast<double>(from);
                windows_.RunTo(now_);
                buffered = windows_.Buffered();
            }
            timeline_.Observe(static_cast<std::int64_t>(now_), buffered, woken);
            return buffered;
        }

        void Fill(const bool woken)
        {
            const std::uint32_t buffered = Observe(woken);
            timeline_.Played(static_cast<std::int64_t>(now_), windows_.Position(now_));
            for (std::uint32_t room = engine_.bufferFrames - buffered; room > 0;)
            {
                const std::uint32_t frames = std::min(room, 480U);
                skipped_ += static_cast<double>(timeline_.TakeSkippedFrames());
                latencyError_ = timeline_.LatencyFrames(static_cast<std::int64_t>(now_)) - windows_.Latency(now_);
                now_ += (0.05 + 0.2 * Chance()) * CountersPerMillisecond + std::exchange(renderStall_, 0.0);
                static_cast<void>(Observe(false));
                now_ += std::exchange(writeStall_, 0.0);
                windows_.RunTo(now_);
                windows_.Write(frames);
                timeline_.Wrote(frames);
                room -= frames;
            }
        }

        EngineCase engine_;
        SimulatedEngine windows_;
        SharedBufferTimeline timeline_;
        std::mt19937 random_;
        int ticksSeen_{};
        double now_{StartCounter};
        double renderStall_{};
        double writeStall_{};
        double skipped_{};
        double latencyError_{};
    };

    // Plays, stands still again and again, and compares the skipped frames with the silence after every one.
    void TestStandstills(const EngineCase& engine)
    {
        const std::string name(engine.name);
        const double period = static_cast<double>(engine.engineFrames) * engine.streamRate / engine.engineRate;
        // Converted streams move by a frame around the exact amount.
        const double tolerance = engine.streamRate == engine.engineRate ? 1.0 : 0.02 * period;
        SimulatedStream stream(engine, 17);
        std::mt19937 random(23);
        std::uniform_real_distribution<double> length(0.2, 260.0);
        // Before a write, a gap of up to two periods and the buffer goes unseen (the timeline says why).
        const double seen = (2.0 * period + engine.bufferFrames) * 1000.0 / engine.streamRate;
        std::uniform_real_distribution<double> longEnough(seen + 2000.0 * period / engine.streamRate, 260.0);
        std::uniform_int_distribution<int> wakes(1, 40);
        double worst = 0.0;
        double worstLatency = 0.0;
        for (int wake = 0; wake < 50; ++wake)
            stream.Wake();
        Check(stream.Skipped() == 0.0, name + ": nothing is skipped while the stream plays");
        for (int round = 0; round < 2000; ++round)
        {
            const double before = stream.Windows().Silence() - stream.Skipped();
            if (round % 3 == 0)
                stream.StandStill(length(random));
            else if (round % 3 == 1)
                stream.StandStillInRender(length(random));
            else
                stream.StandStillBeforeWrite(longEnough(random));
            for (int wake = 6 + wakes(random); wake > 0; --wake)
                stream.Wake();
            worst = std::max(worst, std::abs(stream.Windows().Silence() - stream.Skipped() - before));
            worstLatency = std::max(worstLatency, std::abs(stream.LatencyError()));
        }
        const double millisecond = engine.streamRate / 1000.0;
        std::cout << name << ": skipped frames off by at most " << worst << ", latency by " << worstLatency << '\n';
        Check(worst <= tolerance, name + ": the skipped frames are the silence the device played");
        Check(worstLatency <= millisecond, name + ": the latency is right within a millisecond");
    }

    // Another program opens a small buffer on the device, and closes it.
    void TestPeriodChange()
    {
        const EngineCase engine{"period change", 48'000, 48'000, 480, 1056};
        SimulatedStream stream(engine, 5);
        for (const std::uint32_t frames : {256U, 480U, 128U, 480U})
        {
            stream.Windows().SetEngineFrames(frames);
            for (int wake = 0; wake < 40; ++wake)
                stream.Wake();
            const double before = stream.Windows().Silence() - stream.Skipped();
            stream.StandStill(171.3);
            for (int wake = 0; wake < 10; ++wake)
                stream.Wake();
            const double error = std::abs(stream.Windows().Silence() - stream.Skipped() - before);
            Check(error <= 1.0, "a gap after the engine's period became " + std::to_string(frames) + " frames");
        }
    }

    // The timeline by itself, with the numbers of a real 48 kHz device: 1056 frames of buffer, 480 a tick.
    void TestKnownGap()
    {
        constexpr std::int64_t Tick = 100'000;
        SharedBufferTimeline timeline({CounterFrequency, 48'000, 48'000, 480, 32});
        timeline.Observe(0, 0, false);
        Check(timeline.LatencyFrames(0) == 960, "before anything is heard the latency is two periods");
        timeline.Wrote(1056);
        timeline.Observe(Tick, 576, true);
        timeline.Wrote(480);
        timeline.Observe(2 * Tick, 576, true);
        timeline.Played(2 * Tick, 1.0);
        Check(timeline.LatencyFrames(2 * Tick) == 1535, "the latency is what was written and not yet played");
        timeline.Played(4 * Tick, 1.0);
        Check(timeline.LatencyFrames(2 * Tick) == 1535, "a position read after the next tick says nothing");
        timeline.Wrote(480);
        Check(timeline.TakeSkippedFrames() == 0, "a prompt wake skips nothing");
        // Seventeen ticks and a half later the buffer has long run out.
        const std::int64_t late = 2 * Tick + 17 * Tick + Tick / 2;
        Check(timeline.ObserveFrom(late, 0, false) == late, "between two ticks a write into an empty buffer waits for nothing");
        timeline.Observe(late, 0, false);
        Check(timeline.TakeSkippedFrames() == 17 * 480 - 1056, "seventeen ticks less the buffer were silent");
        Check(timeline.TakeSkippedFrames() == 0, "the skipped frames are told once");
        Check(timeline.LatencyFrames(late) == 719, "half a period after a tick an empty buffer is heard sooner");

        const std::int64_t nextTick = 2 * Tick + 18 * Tick;
        const std::int64_t before = timeline.ObserveFrom(nextTick - 1000, 0, false);
        Check(before > nextTick, "a write just before a tick waits until it has passed");
        const std::int64_t after = timeline.ObserveFrom(nextTick + 1000, 0, false);
        Check(after == before, "a write just after a tick waits as long");
        Check(timeline.ObserveFrom(nextTick - 1000, 96, false) == nextTick - 1000, "a buffer that holds something never waits");

        timeline.Restart();
        timeline.Observe(late + 50 * Tick, 0, false);
        Check(timeline.TakeSkippedFrames() == 0, "a stream that starts again skips nothing");
    }
}

int TestSharedBufferTimeline()
{
    failureCount = 0;
    TestKnownGap();
    TestStandstills({"48 kHz, 10 ms period", 48'000, 48'000, 480, 1056});
    TestStandstills({"48 kHz, buffer of two whole periods", 48'000, 48'000, 480, 960});
    TestStandstills({"48 kHz, small buffer", 48'000, 48'000, 128, 280});
    TestStandstills({"44.1 kHz converted to 48 kHz", 44'100, 48'000, 480, 1036});
    TestStandstills({"44.1 kHz converted, 5.3 ms period", 44'100, 48'000, 256, 1036});
    TestStandstills({"192 kHz converted to 48 kHz", 192'000, 48'000, 480, 4224});
    TestPeriodChange();
    if (failureCount == 0)
        std::cout << "Shared buffer timeline: passed.\n";
    return failureCount == 0 ? 0 : 1;
}
