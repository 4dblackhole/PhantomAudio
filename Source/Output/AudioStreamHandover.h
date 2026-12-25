#pragma once
// Audio feature: one timeline heard at the same time, whatever stream plays it and whatever happens to the stream.

#include "Output/AudioOutput.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace PhantomAudio
{
// What a block owes the timeline before and while it is mixed. A block that is held skips nothing: frames to skip
// and frames to wait undo each other first.
struct AudioStreamJoin
{
    // Frames to move the timeline on before the block is mixed, in place of the block's own skippedFrames: those,
    // and the frames by which the sound would be late.
    std::uint64_t skippedFrames{};
    // Frames of silence at the head of the block, during which the timeline stands still: the stream would play
    // them before their time.
    std::uint32_t heldFrames{};
    // What this block skips or begins to wait answers a shift within the stream, not a change of stream.
    bool shifted{};
};

// The frame at clock C of a timeline is heard at one moment of the system clock, and that must not change: whatever
// was scheduled by the clock (a chart that runs on the system clock) stays with the sound. A block is heard its
// latencyFrames after it was asked for (performanceCounterTicks), so every block says where the timeline is heard:
// that is the line kept here, in frames of system time less the clock.
//
// Two things move a stream off the line:
// - Another stream takes over. An output counts the device time that passes between its own blocks
//   (AudioOutputBlock::skippedFrames), but a stream that starts after another stopped cannot know where that one
//   was: closing a device and opening the next takes time, a lost device was silent before anyone noticed, and what
//   a stream had mixed ahead into its buffer when it was closed was never heard.
// - The device changes how long it takes while the stream plays (another program makes the audio engine run at
//   another period), and says so only through the latency of its blocks.
// Whoever keeps one timeline (the mixer backend) keeps one of these and asks it about every block. A block that is
// off the line is set on it:
// - late: the timeline skips the frames, as an output's own standstill does;
// - early: the block starts with silence and the timeline waits, so the frames that follow are heard when due.
//
// When: the first block of a stream that continues another, at once. After that a stream is checked whenever a block
// is further off than the tolerance: by the mean of what its blocks say between an eighth and a quarter of a second
// later, when a device that changed has settled and a block that was merely timed badly is forgotten. A stream that
// continues another is checked that way from its start, since its first blocks may tell their latency by a guess.
//
// What is not made up for:
// - A stream found within the tolerance when it was checked from its start stays as it is. What it is off by is
//   remembered, so the next stream is set on the line and not on this one, and nothing adds up over many streams.
// - A device's clock is not the system's, and over a long stream they part. The line follows what the blocks say at
//   up to a millisecond a second, so that slow parting is followed and never made up for in steps.
// - The tolerance is half a millisecond, or three times how much one block's word differs from the next lately
//   when that is more: a device whose blocks are timed unevenly is not taken to have moved.
// - A device that keeps moving is left alone: a shift within a stream is made up for only while there were no more
//   than four of them lately (each counts for about ten seconds, made up for or not). The sound is not cut again
//   and again; the line follows instead.
//
// Begin and Forget are called while no stream renders; Take on the thread that renders.
class AudioStreamHandover final
{
public:
    // The timeline starts over (the mixer was configured anew): the next stream continues nothing.
    void Forget() noexcept
    {
        hasLine_ = false;
        joins_ = false;
        adopts_ = false;
        checking_ = false;
        hold_ = 0;
    }

    // A stream is about to start. `realTime` is AudioOutputStream::realTime: a stream that follows no clock neither
    // continues the one before nor is continued by the next.
    void Begin(const int sampleRate, const std::int64_t ticksPerSecond, const bool realTime) noexcept
    {
        sampleRate_ = sampleRate;
        ticksPerSecond_ = ticksPerSecond;
        realTime_ = realTime;
        hasLine_ = hasLine_ && realTime;
        joins_ = hasLine_;
        adopts_ = realTime && !hasLine_;
        checking_ = false;
        fromStart_ = false;
        streamFrames_ = 0;
        hold_ = 0;
        off_ = 0;
        uneven_ = 0.0;
        observedSeconds_ = 0.0;
        recentShifts_ = 0.0;
        sinceShiftSeconds_ = 0.0;
    }

    // What the block owes. `clock` is the timeline's clock before the block is mixed.
    [[nodiscard]] AudioStreamJoin Take(const AudioOutputBlock& block, const std::uint64_t clock) noexcept
    {
        if (!realTime_ || ticksPerSecond_ <= 0)
            return AudioStreamJoin{.skippedFrames = block.skippedFrames, .heldFrames = 0, .shifted = false};
        std::uint64_t skipped = block.skippedFrames;
        EndWaitBy(skipped);

        bool shifted = false;
        if (joins_)
        {
            joins_ = false;
            Owe(std::llround(Said(block, clock + skipped) - line_), skipped);
            Check(true);
        }
        else if (hold_ == 0)
        {
            shifted = Observe(block, clock, skipped);
        }

        const std::uint32_t held = static_cast<std::uint32_t>(std::min<std::uint64_t>(hold_, block.frames));
        hold_ -= held;
        streamFrames_ += block.frames;
        return AudioStreamJoin{.skippedFrames = skipped, .heldFrames = held, .shifted = shifted};
    }

    // A stream is checked by what its blocks say from an eighth of a second after it went off the line...
    static constexpr int WindowDivisor = 8;
    // ...to a quarter of a second after: by then a device that changed has settled.
    static constexpr int CheckDivisor = 4;
    // Half a millisecond: a stream this near the line is left as it is.
    static constexpr int ToleranceDivisor = 2000;
    // The tolerance is at least this many times the mean difference between one block's word and the next...
    static constexpr double UnevenFactor = 3.0;
    // ...over about the last two seconds.
    static constexpr double UnevenSeconds = 2.0;
    // A shift within a stream is made up for while no more than this many were found lately...
    static constexpr double RecentShiftLimit = 4.0;
    // ...where each one counts for about ten seconds.
    static constexpr double RecentShiftSeconds = 10.0;
    // The line follows the blocks by up to a millisecond a second.
    static constexpr double FollowPerFrame = 0.001;
    // No stream mixes further ahead than this; a wait that came out longer would be a broken clock.
    static constexpr std::uint64_t LongestWaitSeconds = 2;

private:
    // Device time that passed unheard and a wait that is owed undo each other: skipping the one while holding the
    // other would move the timeline twice.
    void EndWaitBy(std::uint64_t& skipped) noexcept
    {
        const std::uint64_t both = std::min(skipped, hold_);
        skipped -= both;
        hold_ -= both;
    }

    // The block is `late` frames behind the line (before it when negative): skip them or wait for them.
    void Owe(const std::int64_t late, std::uint64_t& skipped) noexcept
    {
        skipped += late > 0 ? static_cast<std::uint64_t>(late) : 0;
        hold_ = late < 0 ? std::min(static_cast<std::uint64_t>(-late), LongestWaitSeconds * static_cast<std::uint64_t>(sampleRate_)) : 0;
        // `late` counted on the block's own skipped frames; a wait takes them back first.
        EndWaitBy(skipped);
    }

    // From here the stream is checked against the line as it is now. The check is timed from the next block that
    // says where it is: a stream that begins with a long wait is not checked by the one block after it.
    void Check(const bool fromStart) noexcept
    {
        checking_ = true;
        timed_ = false;
        fromStart_ = fromStart;
        checkedLine_ = line_;
        sum_ = 0.0;
        count_ = 0;
    }

    // A block of a stream that is on its way: follows the line, notices that the stream left it, and sets the
    // stream on it again when the check is due. True when this block makes up for a shift within the stream.
    [[nodiscard]] bool Observe(const AudioOutputBlock& block, const std::uint64_t clock, std::uint64_t& skipped) noexcept
    {
        const double said = Said(block, clock + skipped);
        const double seconds = static_cast<double>(block.frames) / sampleRate_;
        // How unevenly the blocks are timed: a running mean at first, then of about the last two seconds.
        if (observedSeconds_ > 0.0)
            uneven_ += (std::abs(said - lastSaid_) - uneven_) * std::min(1.0, seconds / std::min(UnevenSeconds, observedSeconds_));
        lastSaid_ = said;
        observedSeconds_ += seconds;
        sinceShiftSeconds_ += seconds;
        if (adopts_)
        {
            Adopt(said, block.frames);
            return false;
        }

        const double off = said - (checking_ ? checkedLine_ : line_);
        const double tolerance = std::max(static_cast<double>(sampleRate_) / ToleranceDivisor, UnevenFactor * uneven_);
        if (!checking_ && std::abs(off) > tolerance)
            Check(false);
        if (checking_ && !timed_)
        {
            timed_ = true;
            windowAt_ = streamFrames_ + static_cast<std::uint64_t>(sampleRate_ / WindowDivisor);
            checkAt_ = streamFrames_ + static_cast<std::uint64_t>(sampleRate_ / CheckDivisor);
        }
        if (checking_ && streamFrames_ >= windowAt_)
        {
            sum_ += off;
            ++count_;
        }
        if (checking_ && streamFrames_ >= checkAt_)
            return Conclude(std::llround(sum_ / std::max(count_, 1)), tolerance, skipped);
        // A stream checked from its start has no say about the line yet.
        if (!checking_ || !fromStart_)
        {
            const double step = block.frames * FollowPerFrame;
            line_ += std::clamp(said - line_, -step, step);
        }
        return false;
    }

    // The first stream of a timeline says where the line is: by its latest block while its latency may be a guess,
    // then by the mean of its blocks up to a quarter of a second.
    void Adopt(const double said, const std::uint32_t frames) noexcept
    {
        if (!hasLine_)
        {
            hasLine_ = true;
            checkedLine_ = said;
            sum_ = 0.0;
            count_ = 0;
        }
        line_ = said;
        if (streamFrames_ >= static_cast<std::uint64_t>(sampleRate_ / WindowDivisor))
        {
            sum_ += said - checkedLine_;
            ++count_;
            line_ = checkedLine_ + sum_ / count_;
        }
        adopts_ = streamFrames_ + frames < static_cast<std::uint64_t>(sampleRate_ / CheckDivisor);
    }

    // The check is due: the stream is `late` frames behind the line it is checked against. True when this block
    // makes up for a shift within the stream.
    [[nodiscard]] bool Conclude(const std::int64_t late, const double tolerance, std::uint64_t& skipped) noexcept
    {
        checking_ = false;
        const bool found = static_cast<double>(std::abs(late)) > tolerance;
        if (fromStart_)
        {
            // The line is the stream's before; this stream is set on it or remembered to be off it.
            line_ = checkedLine_;
            if (found)
                Owe(late, skipped);
            else
                off_ += late;
            return false;
        }
        if (!found)
            return false;
        recentShifts_ = recentShifts_ * std::exp(-sinceShiftSeconds_ / RecentShiftSeconds) + 1.0;
        sinceShiftSeconds_ = 0.0;
        if (recentShifts_ > RecentShiftLimit)
            return false;
        // What the line followed of the shift meanwhile is taken back.
        line_ = checkedLine_;
        Owe(late, skipped);
        return true;
    }

    // Where the block says the timeline is heard: when its first frame is heard, in frames of system time, less
    // the clock of that frame and what this stream is known to be off by.
    [[nodiscard]] double Said(const AudioOutputBlock& block, const std::uint64_t clock) const noexcept
    {
        const std::int64_t rate = sampleRate_;
        const std::int64_t seconds = block.performanceCounterTicks / ticksPerSecond_;
        const std::int64_t rest = block.performanceCounterTicks % ticksPerSecond_;
        const std::int64_t heard = seconds * rate + rest * rate / ticksPerSecond_ + block.latencyFrames;
        return static_cast<double>(heard - static_cast<std::int64_t>(clock) - off_);
    }

    int sampleRate_{};
    std::int64_t ticksPerSecond_{};
    bool realTime_{};
    // The line is known: a block of a real-time stream was taken since the timeline last broke.
    bool hasLine_{};
    // The next block is the first of a stream that continues another.
    bool joins_{};
    // The stream is the first of its timeline and has not played for a quarter of a second yet.
    bool adopts_{};
    // Frames of system time at which the timeline's clock 0 is heard.
    double line_{};
    // Frames by which this stream is heard after the line, left as they are because they are too few to make up for.
    std::int64_t off_{};
    // Frames this stream was asked for.
    std::uint64_t streamFrames_{};
    // Frames of silence still owed before the timeline goes on.
    std::uint64_t hold_{};
    // The mean difference between one block's word and the next lately, the word before, and for how long the
    // stream has said where it is.
    double uneven_{};
    double lastSaid_{};
    double observedSeconds_{};
    // Shifts found within this stream lately, each fading over about ten seconds, and the time since the last.
    double recentShifts_{};
    double sinceShiftSeconds_{};

    // The stream is being checked: against the line as it was when the check began, by the mean of what the blocks
    // from windowAt_ to checkAt_ (in frames of the stream) say they are off by.
    bool checking_{};
    // The check began with the stream, which continues another.
    bool fromStart_{};
    // The window was set: a block said where it is since the check began.
    bool timed_{};
    double checkedLine_{};
    std::uint64_t windowAt_{};
    std::uint64_t checkAt_{};
    double sum_{};
    int count_{};
};
} // namespace PhantomAudio
