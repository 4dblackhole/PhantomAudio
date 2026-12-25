#include "Output/Wasapi/SharedBufferTimeline.h"

#include <algorithm>
#include <cmath>


namespace PhantomAudio
{
namespace
{
    // How far the audio clock may run slower than QPC; the last tick is let slip by this share of a period.
    constexpr double ClockDrift = 0.0001;
    // Wakes in a row that must show another period before it is taken: one late wake can take two periods at once.
    constexpr int PeriodChangeWakes = 4;
    // Without a look at the buffer for this long, the thread has stood still.
    constexpr double StandstillPeriods = 1.5;
    // A write after a gap keeps this far from a tick: what the write may take before it, and after it how late the
    // engine may come for the frames (up to 0.2 ms on a quiet PC, more on a busy one). A short period shrinks both.
    constexpr double SecondsBeforeTick = 0.001;
    constexpr double SecondsAfterTick = 0.001;
    constexpr double LargestShareBeforeTick = 0.25;
    constexpr double LargestShareAfterTick = 0.3;
    // The engine mixes one period ahead of the speaker, and a new frame waits for a tick first.
    constexpr double LeastPeriodsBehindTick = 2.0;
}

SharedBufferTimeline::SharedBufferTimeline(const SharedBufferPeriod& period) noexcept : period_(period)
{
    framesBehindTick_ = LeastPeriodsBehindTick * PeriodFrames();
}

void SharedBufferTimeline::Restart() noexcept
{
    writtenFrames_ = 0;
    bufferedFrames_ = 0;
    writtenBeforeGap_ = 0;
    skippedFrames_ = 0.0;
}

double SharedBufferTimeline::PeriodFrames() const noexcept
{
    return static_cast<double>(period_.engineFrames) * period_.streamRate / period_.engineRate;
}

double SharedBufferTimeline::PeriodTicks() const noexcept
{
    return static_cast<double>(period_.engineFrames) * static_cast<double>(period_.counterFrequency) /
           period_.engineRate;
}

double SharedBufferTimeline::FramesIn(const double ticks) const noexcept
{
    return ticks * period_.streamRate / static_cast<double>(period_.counterFrequency);
}

bool SharedBufferTimeline::MustCountByTime(const double now, const std::uint32_t bufferedFrames,
                                           const bool woken) const noexcept
{
    // A thread that was waiting for the tick wrote before it waited, so what is left tells everything.
    const bool stoodStill = !woken && now - lastObserved_ > StandstillPeriods * PeriodTicks();
    return bufferedFrames == 0 || stoodStill;
}

void SharedBufferTimeline::Observe(const std::int64_t counter, const std::uint32_t bufferedFrames,
                                   const bool woken) noexcept
{
    const auto now = static_cast<double>(counter);
    if (writtenFrames_ == 0)
    {
        // Nothing to run out of yet.
        lastTick_ = now;
        lastObserved_ = now;
        return;
    }
    const double taken = static_cast<double>(bufferedFrames_) - bufferedFrames;
    if (MustCountByTime(now, bufferedFrames, woken))
    {
        const double ticks = std::max(0.0, std::floor((now - lastTick_) / PeriodTicks()));
        lastTick_ += ticks * PeriodTicks();
        const double missing = ticks * PeriodFrames() - taken;
        // The buffer holds something after a gap only when the thread stood still just before a write. Less than two
        // periods may as well be a tick that came late.
        const double least = bufferedFrames == 0 ? 0.0 : 2.0 * PeriodFrames();
        if (missing > least)
        {
            skippedFrames_ += missing;
            writtenBeforeGap_ = writtenFrames_;
        }
    }
    else
    {
        // The engine found all it wanted; what it took says how many ticks there were.
        const bool newPeriod = woken && FollowPeriod(taken);
        const double ticks = std::max(0.0, std::round(taken / PeriodFrames()));
        // Ticks counted by another length say nothing about when the last one was.
        lastTick_ = newPeriod ? now : std::min(now, lastTick_ + ticks * PeriodTicks() * (1.0 + ClockDrift));
    }
    bufferedFrames_ = bufferedFrames;
    lastObserved_ = now;
}

bool SharedBufferTimeline::FollowPeriod(const double takenFrames) noexcept
{
    const double engineFrames = takenFrames * period_.engineRate / period_.streamRate;
    const auto steps = static_cast<std::uint32_t>(std::max(0.0, std::round(engineFrames / period_.engineFrameStep)));
    const std::uint32_t frames = steps * period_.engineFrameStep;
    if (frames == 0 || frames == period_.engineFrames)
    {
        otherEngineFramesSeen_ = 0;
        return false;
    }
    otherEngineFramesSeen_ = frames == otherEngineFrames_ ? otherEngineFramesSeen_ + 1 : 1;
    otherEngineFrames_ = frames;
    if (otherEngineFramesSeen_ < PeriodChangeWakes)
        return false;
    period_.engineFrames = frames;
    otherEngineFramesSeen_ = 0;
    return true;
}

void SharedBufferTimeline::Wrote(const std::uint32_t frames) noexcept
{
    writtenFrames_ += frames;
    bufferedFrames_ += frames;
}

void SharedBufferTimeline::Played(const std::int64_t counter, const double frame) noexcept
{
    const double sinceTick = FramesIn(static_cast<double>(counter) - lastTick_);
    // After the next tick the buffer holds less than what was observed.
    if (frame <= static_cast<double>(writtenBeforeGap_) || sinceTick > PeriodFrames())
        return;
    const double waitingAndBehind = static_cast<double>(writtenFrames_) - frame;
    framesBehindTick_ = waitingAndBehind - bufferedFrames_ + sinceTick;
}

std::int64_t SharedBufferTimeline::ObserveFrom(const std::int64_t counter,
                                               const std::uint32_t bufferedFrames, const bool woken) const noexcept
{
    if (writtenFrames_ == 0 || !MustCountByTime(static_cast<double>(counter), bufferedFrames, woken))
        return counter;
    const double period = PeriodTicks();
    const auto frequency = static_cast<double>(period_.counterFrequency);
    const double before = std::min(SecondsBeforeTick * frequency, LargestShareBeforeTick * period);
    const double after = std::min(SecondsAfterTick * frequency, LargestShareAfterTick * period);
    const double sinceTick = std::fmod(static_cast<double>(counter) - lastTick_, period);
    if (sinceTick < after)
        return counter + static_cast<std::int64_t>(after - sinceTick);
    if (sinceTick > period - before)
        return counter + static_cast<std::int64_t>(period - sinceTick + after);
    return counter;
}

std::uint64_t SharedBufferTimeline::TakeSkippedFrames() noexcept
{
    const double whole = std::floor(skippedFrames_);
    skippedFrames_ -= whole;
    return static_cast<std::uint64_t>(whole);
}

std::uint32_t SharedBufferTimeline::LatencyFrames(const std::int64_t counter) const noexcept
{
    const double sinceTick = FramesIn(static_cast<double>(counter) - lastTick_);
    const double latency = std::max(0.0, bufferedFrames_ + framesBehindTick_ - sinceTick);
    return static_cast<std::uint32_t>(std::lround(latency));
}

} // namespace PhantomAudio
