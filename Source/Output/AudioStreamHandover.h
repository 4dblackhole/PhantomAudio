#pragma once
// Audio feature: one timeline heard at the same time, whatever stream plays it and whatever happens to the stream.

#include "Output/AudioOutput.h"
#include "Output/ClockPaceLoop.h"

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
    // Frames of the clock that one frame of the block is worth: 1 unless the stream plays by a clock of its own,
    // which is then matched to the system's (ClockPaceLoop). Whoever mixes reads its timeline at this pace.
    double pace{1.0};
    // Frames of the clock to move the place the block is read from by: forward when the sound is late, back when it is
    // early. Neither silence nor frames left out: whoever reads the timeline fades from the one place to the other.
    // Only for a clock beyond the pace, and only while drift is corrected (AudioStreamHandover::CorrectDrift).
    std::int32_t slipFrames{};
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
// - A stream that plays by the system clock (NoSound) may still part from it slowly, by how its blocks are timed.
//   The line follows what such a stream's blocks say at up to a millisecond a second; nothing is made up for.
// - The tolerance is half a millisecond, or three times how much one block's word differs from the next lately
//   when that is more: a device whose blocks are timed unevenly is not taken to have moved.
// - A device that keeps moving is left alone: a shift within a stream is made up for only while there were no more
//   than four of them lately (each counts for about ten seconds, made up for or not). The sound is not cut again
//   and again; the line follows instead, or the pace brings the sound back (below).
//
// A device's clock is not the system's, and over a long stream they part: 13 parts in a million are 4 ms in five
// minutes. On a stream that plays by such a clock (AudioOutputStream::ownClock) the line stays where it is and the
// timeline's pace is matched instead: every block is told how many frames of the clock one of its frames is worth
// (AudioStreamJoin::pace, within a thousandth of 1), by how far the stream is heard off the line. So the frame at
// clock C is heard at the same moment of the system clock however long the stream plays.
// - While a stream is checked for a shift the pace is held at what was learned of the device's clock: a shift is
//   made up for at once, by a cut, and not slowly.
// - A stream that is left alone is brought back to the line by its pace, at up to a millisecond a second.
// - A device whose clock is further off than the pace may go (a thousandth): the pace stays at its limit and the
//   line follows the rest from a quarter of a millisecond off, as it does on a stream that is not matched. Until the
//   loop has learned that, the rest is found as shifts are (a few cuts in the stream's first seconds).
//   Or, when the program wants the sound kept at its time (CorrectDrift): the pace at its limit brings the sound of a
//   clock within the limit nearer to its time, block by block, and that of a clock beyond it falls ever further away.
//   Once it has fallen further than the tolerance from where it was nearest, it is moved back there at once
//   (AudioStreamJoin::slipFrames). Up to the first move both ways are the same, so a clock the pace matches plays the
//   same samples either way.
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
    // `ownClock` is AudioOutputStream::ownClock: the stream's pace is matched to the system clock.
    void Begin(const int sampleRate, const std::int64_t ticksPerSecond, const bool realTime, const bool ownClock) noexcept
    {
        sampleRate_ = sampleRate;
        ticksPerSecond_ = ticksPerSecond;
        realTime_ = realTime;
        paced_ = realTime && ownClock;
        alone_ = false;
        pace_.Reset();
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
        drifts_ = false;
    }

    // Whether the sound is moved back to its time on a device whose clock is beyond the pace, from the next block on. It
    // stays where it is heard when this is turned on: what it parted by before is not made up for. On the thread that
    // renders, or while nothing does; a stream that starts keeps it.
    void CorrectDrift(const bool corrects) noexcept
    {
        if (corrects != corrects_)
            drifts_ = false;
        corrects_ = corrects;
    }

    // What the block owes. `clock` is the timeline's clock before the block is mixed. `behindFrames` is how far the
    // block's first frame plays behind that clock: frames whoever mixes took from the timeline and has not given yet
    // (a timeline read at a pace is read ahead), 0 when a block is the frames from its clock on.
    [[nodiscard]] AudioStreamJoin Take(const AudioOutputBlock& block, const std::uint64_t clock,
                                       const double behindFrames = 0.0) noexcept
    {
        if (!realTime_ || ticksPerSecond_ <= 0)
            return AudioStreamJoin{.skippedFrames = block.skippedFrames, .heldFrames = 0, .shifted = false, .pace = 1.0, .slipFrames = 0};
        behind_ = behindFrames;
        std::uint64_t skipped = block.skippedFrames;
        EndWaitBy(skipped);

        bool shifted = false;
        slip_ = 0;
        double pace = pace_.Held();
        if (joins_)
        {
            joins_ = false;
            Owe(std::llround(Said(block, clock + skipped) - line_), skipped);
            Check(true);
        }
        else if (hold_ == 0)
        {
            shifted = Observe(block, clock, skipped, pace);
        }

        const std::uint32_t held = static_cast<std::uint32_t>(std::min<std::uint64_t>(hold_, block.frames));
        hold_ -= held;
        streamFrames_ += block.frames;
        return AudioStreamJoin{.skippedFrames = skipped, .heldFrames = held, .shifted = shifted, .pace = pace, .slipFrames = slip_};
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
    // The sound is moved back to its time by no more than this at once (two milliseconds); a stream further off is
    // checked as one that shifted.
    static constexpr int LongestSlipDivisor = 500;
    // Blocks in a row that must say that the sound is off its time: one that was timed badly moves nothing.
    static constexpr int SlipBlocks = 2;
    // Unevenly timed blocks are taken by their mean over this long for every tolerance by which one differs from the next.
    static constexpr double DriftSmoothSeconds = 0.25;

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
        drifts_ = false;
        hold_ = late < 0 ? std::min(static_cast<std::uint64_t>(-late), LongestWaitSeconds * static_cast<std::uint64_t>(sampleRate_)) : 0;
        pace_.Settle();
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

    // A block of a stream that is on its way: follows the line or keeps the stream's pace, notices that the stream
    // left the line, and sets the stream on it again when the check is due. True when this block makes up for a
    // shift within the stream. `pace` is set when the block's is not what was learned alone.
    [[nodiscard]] bool Observe(const AudioOutputBlock& block, const std::uint64_t clock, std::uint64_t& skipped, double& pace) noexcept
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

        const double tolerance = std::max(static_cast<double>(sampleRate_) / ToleranceDivisor, UnevenFactor * uneven_);
        if (Slips(said, tolerance, seconds))
        {
            pace = pace_.Held();
            return false;
        }
        const double off = said - (checking_ ? checkedLine_ : line_);
        // A sound that is moved back again and again may be off by more than the tolerance on the way: a shift is then
        // what goes beyond the longest move.
        const double shift = drifts_ && moved_ ? std::max(tolerance, LongestSlipFrames()) : tolerance;
        if (!checking_ && std::abs(off) > shift)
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
        if (paced_)
        {
            // The line stays; the stream is kept on it. A stream that is checked may have shifted, which a cut
            // answers, so the pace waits for the check, unless the stream is one that is no longer cut.
            if (!checking_ || alone_)
                pace = pace_.Follow((said - line_) / sampleRate_, seconds);
            // A clock the pace cannot match: the rest is followed, from a quarter of a millisecond off. The stream
            // stays that far off its line, so a clock that is within the limit after all comes back to the line
            // and is matched again.
            if (pace_.AtLimit())
                FollowLine(said - std::clamp(said - line_, -BeyondFrames(), BeyondFrames()), block.frames);
            return false;
        }
        // A stream checked from its start has no say about the line yet.
        if (!checking_ || !fromStart_)
            FollowLine(said, block.frames);
        return false;
    }

    [[nodiscard]] double LongestSlipFrames() const noexcept { return static_cast<double>(sampleRate_) / LongestSlipDivisor; }

    // Moves the sound back to where it was heard nearest to its time, once the blocks say that it has fallen further
    // than the tolerance from there: a clock beyond the pace, while drift is corrected. True when this block does.
    [[nodiscard]] bool Slips(const double said, const double tolerance, const double seconds) noexcept
    {
        // A stream that is checked for a shift is answered by the check, unless it is one that is no longer cut.
        // Once it drifts, blocks that are timed unevenly may move what the loop has learned a little off its limit.
        const bool beyond = pace_.AtLimit() || (drifts_ && !pace_.WithinLimit());
        const bool drifting = corrects_ && paced_ && beyond;
        if (!drifting || (checking_ && !alone_))
        {
            drifts_ = false;
            return false;
        }
        if (!drifts_)
        {
            drifts_ = true;
            moved_ = false;
            heard_ = nearest_ = said;
            slipBlocks_ = 0;
        }
        const double smooth = DriftSmoothSeconds * uneven_ * ToleranceDivisor / sampleRate_;
        heard_ += (said - heard_) * (smooth > seconds ? seconds / smooth : 1.0);
        // At its fastest the pace works against a sound that is late, at its slowest against one that is early.
        const bool late = pace_.Held() > 1.0;
        // Its time is known once it was moved there. A block that is timed badly must not move it again and again.
        const double nearer = late ? nearest_ - heard_ : heard_ - nearest_;
        if (nearer > (moved_ ? tolerance : 0.0))
            nearest_ = heard_;
        const double away = heard_ - nearest_;
        slipBlocks_ = nearer < -tolerance ? slipBlocks_ + 1 : 0;
        if (slipBlocks_ < SlipBlocks)
            return false;
        slipBlocks_ = 0;
        if (std::abs(away) > LongestSlipFrames())
        {
            // It did not drift that far in two blocks: it was moved, and its time is where it is now.
            nearest_ = heard_;
            return false;
        }
        moved_ = true;
        slip_ = static_cast<std::int32_t>(std::lround(away));
        heard_ -= slip_;
        // The stream is on its line again, and the next word is that much further on, which says nothing of how evenly
        // the blocks are timed.
        line_ = said - slip_;
        lastSaid_ -= slip_;
        checking_ = false;
        return true;
    }

    // How far off its line a stream stays whose clock the pace cannot match: half the tolerance.
    [[nodiscard]] double BeyondFrames() const noexcept { return static_cast<double>(sampleRate_) / (ToleranceDivisor * 2); }

    // The line moves towards where the block says the timeline is heard, by up to a millisecond a second.
    void FollowLine(const double said, const std::uint32_t frames) noexcept
    {
        const double step = frames * FollowPerFrame;
        line_ += std::clamp(said - line_, -step, step);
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
        alone_ = alone_ && found;
        if (!found)
            return false;
        recentShifts_ = recentShifts_ * std::exp(-sinceShiftSeconds_ / RecentShiftSeconds) + 1.0;
        sinceShiftSeconds_ = 0.0;
        alone_ = recentShifts_ > RecentShiftLimit;
        if (alone_)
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
        return static_cast<double>(heard - static_cast<std::int64_t>(clock) - off_) + behind_;
    }

    int sampleRate_{};
    std::int64_t ticksPerSecond_{};
    bool realTime_{};
    // The stream plays by a clock of its own: its pace is matched and the line does not follow it.
    bool paced_{};
    ClockPaceLoop pace_;
    // Frames the block being taken plays behind its clock.
    double behind_{};
    // The last check found a shift that was not made up for: the stream is no longer cut.
    bool alone_{};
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
    // The sound is moved back to its time on a clock beyond the pace.
    bool corrects_{};
    // The pace stands at its limit and what follows is known: where the timeline was heard lately, where it was heard
    // nearest to its time since, and the blocks in a row that said it is further than the tolerance from there.
    bool drifts_{};
    // The sound was moved back since.
    bool moved_{};
    double heard_{};
    double nearest_{};
    int slipBlocks_{};
    // What the block being taken moves the sound by.
    std::int32_t slip_{};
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
