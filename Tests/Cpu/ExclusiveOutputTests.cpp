#include "ExclusiveOutputTests.h"
#include "Output/Wasapi/ExclusiveBufferTimeline.h"
#include "Output/Wasapi/ExclusiveFormat.h"
#include "TestTable.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <optional>
#include <random>
#include <string>
#include <vector>

using namespace PhantomAudio;

namespace
{
    constexpr std::int64_t CounterFrequency = 10'000'000;
    constexpr int Rate = 48000;

    // The first candidate a device takes, as the stream asks them in turn.
    template <class Takes>
    [[nodiscard]] std::optional<ExclusiveFormat> FirstTaken(const std::vector<ExclusiveFormat>& candidates, Takes takes)
    {
        const auto found = std::ranges::find_if(candidates, takes);
        return found != candidates.end() ? std::optional<ExclusiveFormat>(*found) : std::nullopt;
    }

    void FormatsAreAskedBestFirst(Checks& check)
    {
        const std::vector<ExclusiveFormat> stereo = ExclusiveFormatCandidates(Rate, 2);
        check(stereo.size() == 5, "a stereo device is asked for five formats");
        check(stereo.front() == ExclusiveFormat{Rate, {DeviceSampleEncoding::Float32, 2}, 32}, "float comes first");
        check(stereo[1] == ExclusiveFormat{Rate, {DeviceSampleEncoding::Int32, 2}, 32} &&
                  stereo[2] == ExclusiveFormat{Rate, {DeviceSampleEncoding::Int32, 2}, 24},
              "then 32 bits, and 24 bits in a 32-bit slot");
        check(stereo[3] == ExclusiveFormat{Rate, {DeviceSampleEncoding::Int24, 2}, 24} &&
                  stereo[4] == ExclusiveFormat{Rate, {DeviceSampleEncoding::Int16, 2}, 16},
              "then packed 24 bits and 16 bits");
        check(std::ranges::all_of(stereo, [](const ExclusiveFormat& format) { return format.sampleRate == Rate; }),
              "every format is at the rate asked for");

        // A device with more channels: its own count first, then stereo, for each kind of sample.
        const std::vector<ExclusiveFormat> surround = ExclusiveFormatCandidates(44100, 6);
        check(surround.size() == 10 && surround[0].samples.channels == 6 && surround[1].samples.channels == 2,
              "a device with six channels is asked for six, then for two");
        check(surround[0].samples.encoding == surround[1].samples.encoding && surround[2].samples.encoding == DeviceSampleEncoding::Int32,
              "both channel counts of one kind of sample come before the next kind");
        check(ExclusiveFormatCandidates(Rate, 1).size() == 10, "a device with one channel is asked for one, then for two");

        // What typical devices take.
        const auto usb = FirstTaken(surround, [](const ExclusiveFormat& format) {
            return format.samples.encoding == DeviceSampleEncoding::Int32 && format.validBits == 24 && format.samples.channels == 2;
        });
        check(usb.has_value() && usb->validBits == 24 && ContainerBits(usb->samples.encoding) == 32,
              "a USB interface that takes 24 bits in 32 is found");
        const auto old = FirstTaken(stereo, [](const ExclusiveFormat& format) { return format.samples.encoding == DeviceSampleEncoding::Int16; });
        check(old.has_value() && old->validBits == 16, "a device that takes 16 bits alone is found last");
        check(!FirstTaken(stereo, [](const ExclusiveFormat&) { return false; }), "a device that takes nothing is told");
        check(ContainerBits(DeviceSampleEncoding::Int24) == 24 && ContainerBits(DeviceSampleEncoding::Int16) == 16 &&
                  ContainerBits(DeviceSampleEncoding::Float32) == 32,
              "a stored sample takes 16, 24 or 32 bits");
    }

    void ThePeriodFitsTheDevice(Checks& check)
    {
        // A device with a default period of 10 ms and a least one of 3 ms.
        constexpr std::int64_t Default = 100'000, Least = 30'000;
        check(ExclusivePeriodUnits(0, Rate, Default, Least) == Default, "no block asked for opens the default period");
        check(ExclusivePeriodUnits(256, Rate, Default, Least) == 53'333, "a block between the two opens as asked");
        check(ExclusivePeriodUnits(64, Rate, Default, Least) == Least, "a shorter block than the device's least opens the least");
        check(ExclusivePeriodUnits(1024, Rate, Default, Least) == Default, "a longer block than the default opens the default");
        check(ExclusivePeriodUnits(256, Rate, 30'000, 100'000) == 30'000, "a device whose least is longer than its default has the default alone");
        // What Windows asks for once it named the frames itself.
        check(AlignedPeriodUnits(1056, 44100) == 239'456 && AlignedPeriodUnits(480, Rate) == 100'000,
              "the period of aligned frames is written to the nearest unit");
        check(AlignedPeriodUnits(480, 0) == 0, "no rate gives no period");
        check(PeriodFrames(Default, Rate) == 480 && PeriodFrames(Least, Rate) == 144, "a period has its frames at the rate");
        check(PeriodFrames(Least, 44100) == 132 && LeastPeriodFrames(Least, 44100) == 133,
              "the fewest frames of a period are no shorter than it");
        check(AlignedPeriodUnits(LeastPeriodFrames(Least, 44100), 44100) >= Least, "asking for those frames is at least the period");
        // A least period that is a whole number of frames rounded to a unit: 128 frames at 48 kHz are 26666.67 units.
        constexpr std::int64_t Rounded = 26'667;
        check(LeastPeriodFrames(Rounded, Rate) == 128 && LeastPeriodFrames(Rounded - 1, Rate) == 128 &&
                  LeastPeriodFrames(Rounded + 1, Rate) == 129,
              "a least period that was rounded up is no frame longer");
        check(ExclusivePeriodUnits(LeastPeriodFrames(Rounded, Rate), Rate, Default, Rounded) == Rounded,
              "asking for the fewest frames opens the device's least period");
    }

    // Whatever whole number of frames a device can do, its period in units gives those frames back.
    void TheLeastFramesSurviveTheUnits(Checks& check)
    {
        constexpr std::array Rates{44'100, 48'000, 88'200, 96'000, 176'400, 192'000};
        constexpr std::uint32_t MostFrames = 4096;
        bool kept = true, fewest = true;
        for (const int rate : Rates)
            for (std::uint32_t frames = 1; frames <= MostFrames; ++frames)
            {
                const std::int64_t units = AlignedPeriodUnits(frames, rate);
                kept = kept && LeastPeriodFrames(units, rate) == frames;
                fewest = fewest && LeastPeriodFrames(units + 1, rate) == frames + 1;
            }
        check(kept, "the period of 1 to 4096 frames gives the same frames at every rate");
        check(fewest, "a period one unit longer takes one frame more");
    }

    // A device held exclusively, in simulated QPC time: its periods by a clock of its own, a little off QPC, and the
    // thread that wakes for each, promptly or after a standstill.
    struct DeviceCase
    {
        std::uint32_t blockFrames{};
        // Parts in a million the device's periods are longer than their count of ticks.
        double clockPpm{};
    };

    void UnansweredPeriodsAreCounted(Checks& check)
    {
        constexpr std::array Cases{DeviceCase{144, 0.0}, DeviceCase{144, 400.0}, DeviceCase{480, -400.0},
                                   DeviceCase{128, 900.0}, DeviceCase{1024, -900.0}};
        std::mt19937 random(20261226);
        std::uniform_real_distribution<double> prompt(0.0, 0.04);
        std::uniform_real_distribution<double> stallPeriods(1.0, 6.0);
        std::uniform_real_distribution<double> stallShare(0.05, 0.7);
        for (const DeviceCase& device : Cases)
        {
            ExclusiveBufferTimeline timeline({CounterFrequency, Rate, device.blockFrames});
            const double period = static_cast<double>(device.blockFrames) * CounterFrequency / Rate * (1.0 + device.clockPpm / 1e6);
            constexpr int Stalls = 2000, WakesBetween = 40;
            std::uint64_t counted = 0, truth = 0;
            // The event the last wake answered, and the next one.
            std::int64_t answered = 0;
            static_cast<void>(timeline.Woke(0));
            const auto wakeAt = [&](const std::int64_t event, const double latePeriods) {
                truth += static_cast<std::uint64_t>(event - answered - 1) * device.blockFrames;
                answered = event;
                counted += timeline.Woke(static_cast<std::int64_t>((static_cast<double>(event) + latePeriods) * period));
            };
            for (int stall = 0; stall < Stalls; ++stall)
            {
                for (int wake = 0; wake < WakesBetween; ++wake)
                    wakeAt(answered + 1, prompt(random));
                // The thread stands still across some events and wakes somewhere inside a period.
                const double late = std::floor(stallPeriods(random)) + stallShare(random);
                const auto missed = static_cast<std::int64_t>(std::floor(late));
                wakeAt(answered + 1 + missed, late - static_cast<double>(missed));
            }
            check(counted == truth && truth > 0, "a device with blocks of " + std::to_string(device.blockFrames) + " frames and a clock " +
                                                     std::to_string(device.clockPpm) + " ppm off: " + std::to_string(counted) +
                                                     " frames counted, " + std::to_string(truth) + " went unanswered");
        }

        // A block that could not be written counts as one period, once, with the next wake.
        ExclusiveBufferTimeline timeline({CounterFrequency, Rate, 480});
        const std::int64_t period = 480LL * CounterFrequency / Rate;
        check(timeline.Woke(0) == 0, "the first wake after a start counts nothing");
        check(timeline.Woke(period) == 0, "a prompt wake counts nothing");
        timeline.Dropped();
        check(timeline.Woke(period * 2) == 480 && timeline.Woke(period * 3) == 0, "a dropped block counts as one period, once");
        // A second wake inside one period (the event was signalled twice) counts nothing and loses no period after it.
        check(timeline.Woke(period * 3 + period / 3) == 0 && timeline.Woke(period * 4) == 0, "a wake inside a period counts nothing");
        check(timeline.Woke(period * 7) == 960, "three periods later two went unanswered");
        // Started again, the count begins anew.
        timeline.Restart();
        check(timeline.Woke(period * 100) == 0 && timeline.Woke(period * 101) == 0, "a stream that starts again counts from its first wake");
    }

    void TheLatencyIsThePeriodLeftAndTheDevice(Checks& check)
    {
        constexpr std::uint32_t Block = 480;
        ExclusiveBufferTimeline timeline({CounterFrequency, Rate, Block});
        const std::int64_t period = static_cast<std::int64_t>(Block) * CounterFrequency / Rate;
        check(timeline.LatencyFrames(0) == Block, "before the first wake the latency is one period");
        static_cast<void>(timeline.Woke(0));
        check(timeline.LatencyFrames(0) == Block, "a block written at an event is heard a period later");
        check(timeline.LatencyFrames(period / 4) == Block * 3 / 4, "later in the period, as much sooner");
        check(timeline.LatencyFrames(period * 2) == 0, "past the period it is never negative");
        // The device plays 96 frames (2 ms) behind the events.
        for (int event = 1; event <= 50; ++event)
        {
            static_cast<void>(timeline.Woke(period * event));
            timeline.Played(period * event, static_cast<double>(Block) * event - 96.0);
        }
        check(timeline.LatencyFrames(period * 50) == Block + 96, "what the device plays behind the events is added");
        // One reading that is off moves it little.
        timeline.Played(period * 50, static_cast<double>(Block) * 50 - 96.0 - 40.0);
        check(timeline.LatencyFrames(period * 50) == Block + 96 + 5, "a single reading moves the device's delay by an eighth");
        // A position ahead of the events (a device that tells its buffer, not its speaker) adds nothing.
        ExclusiveBufferTimeline ahead({CounterFrequency, Rate, Block});
        static_cast<void>(ahead.Woke(0));
        ahead.Played(0, 240.0);
        check(ahead.LatencyFrames(0) == Block, "a position ahead of the events adds nothing");
    }
} // namespace

int TestExclusiveOutput()
{
    Checks check;
    FormatsAreAskedBestFirst(check);
    ThePeriodFitsTheDevice(check);
    TheLeastFramesSurviveTheUnits(check);
    UnansweredPeriodsAreCounted(check);
    TheLatencyIsThePeriodLeftAndTheDevice(check);
    return check.Failures();
}
