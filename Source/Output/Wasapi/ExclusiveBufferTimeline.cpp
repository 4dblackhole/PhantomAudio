#include "Output/Wasapi/ExclusiveBufferTimeline.h"

#include <algorithm>
#include <cmath>


namespace PhantomAudio
{
namespace
{
    // A wake this share of a period before the next event is counted as that event: the last one is known only as
    // closely as the thread woke for it.
    constexpr double EarlyShare = 0.125;
    // How much of a wake's lateness the last event's time follows. The device's clock is not QPC: its periods are a
    // little longer or shorter than their count of ticks says.
    constexpr double FollowShare = 0.0625;
    // How much of a new reading of the device's delay is taken: single readings differ by a few frames.
    constexpr double DelayShare = 0.125;
}

std::uint32_t PeriodFrames(const std::int64_t periodUnits, const int sampleRate) noexcept
{
    const double frames = static_cast<double>(periodUnits) * sampleRate / static_cast<double>(PeriodUnitsPerSecond);
    return static_cast<std::uint32_t>(std::max(0.0, std::round(frames)));
}

std::uint32_t LeastPeriodFrames(const std::int64_t periodUnits, const int sampleRate) noexcept
{
    // A device writes its period in whole units, rounded: the period of 128 frames at 48 kHz is 26667 units, a little
    // over 128 frames. So the frames are held against the period as it is asked for, not against the exact one.
    const std::uint32_t nearest = PeriodFrames(periodUnits, sampleRate);
    return AlignedPeriodUnits(nearest, sampleRate) >= periodUnits ? nearest : nearest + 1;
}

std::int64_t AlignedPeriodUnits(const std::uint32_t frames, const int sampleRate) noexcept
{
    if (sampleRate <= 0)
        return 0;
    const double units = static_cast<double>(PeriodUnitsPerSecond) * frames / sampleRate;
    return static_cast<std::int64_t>(std::round(units));
}

std::int64_t ExclusivePeriodUnits(const std::uint32_t blockFrames, const int sampleRate, const std::int64_t defaultUnits,
                                  const std::int64_t leastUnits) noexcept
{
    if (blockFrames == 0)
        return defaultUnits;
    // A device whose least period is longer than its default has the default alone.
    const std::int64_t least = std::min(leastUnits, defaultUnits);
    return std::clamp(AlignedPeriodUnits(blockFrames, sampleRate), least, defaultUnits);
}

ExclusiveBufferTimeline::ExclusiveBufferTimeline(const ExclusiveBufferClock& clock) noexcept : clock_(clock)
{
}

void ExclusiveBufferTimeline::Restart() noexcept
{
    started_ = false;
    events_ = 0;
    dropped_ = 0;
}

double ExclusiveBufferTimeline::PeriodTicks() const noexcept
{
    return static_cast<double>(clock_.blockFrames) * static_cast<double>(clock_.counterFrequency) / clock_.sampleRate;
}

double ExclusiveBufferTimeline::FramesIn(const double ticks) const noexcept
{
    return ticks * clock_.sampleRate / static_cast<double>(clock_.counterFrequency);
}

std::uint64_t ExclusiveBufferTimeline::Woke(const std::int64_t counter) noexcept
{
    const double now = static_cast<double>(counter);
    const std::uint64_t dropped = dropped_;
    dropped_ = 0;
    if (!started_)
    {
        started_ = true;
        lastEvent_ = now;
        events_ = 0;
        return 0;
    }
    const double periods = (now - lastEvent_) / PeriodTicks();
    const auto passed = static_cast<std::uint64_t>(std::max(1.0, std::floor(periods + EarlyShare)));
    lastEvent_ += static_cast<double>(passed) * PeriodTicks();
    events_ += passed;
    // An event is never later than the wake for it. A wake that is late says little: the time follows it slowly.
    const double lateness = now - lastEvent_;
    lastEvent_ = lateness < 0.0 ? now : lastEvent_ + lateness * FollowShare;
    return (passed - 1 + dropped) * clock_.blockFrames;
}

void ExclusiveBufferTimeline::Dropped() noexcept
{
    ++dropped_;
}

void ExclusiveBufferTimeline::Played(const std::int64_t counter, const double frame) noexcept
{
    if (!started_)
        return;
    // The frames that began to play by the events' word: a period for every event, and what passed of the one that plays.
    const double begun = static_cast<double>(events_) * clock_.blockFrames + FramesIn(static_cast<double>(counter) - lastEvent_);
    const double behind = std::clamp(begun - frame, 0.0, static_cast<double>(clock_.sampleRate));
    deviceFrames_ = deviceKnown_ ? deviceFrames_ + (behind - deviceFrames_) * DelayShare : behind;
    deviceKnown_ = true;
}

std::uint32_t ExclusiveBufferTimeline::LatencyFrames(const std::int64_t counter) const noexcept
{
    if (!started_)
        return clock_.blockFrames + static_cast<std::uint32_t>(std::llround(deviceFrames_));
    const double left = FramesIn(lastEvent_ + PeriodTicks() - static_cast<double>(counter));
    return static_cast<std::uint32_t>(std::llround(std::max(0.0, left) + deviceFrames_));
}

} // namespace PhantomAudio
