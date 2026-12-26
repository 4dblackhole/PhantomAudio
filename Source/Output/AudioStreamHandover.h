#pragma once
// Audio feature: one timeline heard at the same time, whatever stream plays it and whatever happens to the stream.

#include "Output/AudioOutput.h"
#include "Output/ClockPaceLoop.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>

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
    // Frames by which the device began to take longer (less when negative), found with this block: the sound is heard that
    // much later from then on, and nothing is made up for.
    std::int32_t latencyFrames{};
    // Frames of the clock that one frame of the block is worth: 1 unless the stream plays by a clock of its own,
    // which is then matched to the system's (ClockPaceLoop). Whoever mixes reads its timeline at this pace.
    double pace{1.0};
    // Frames of the clock to move the place the block is read from by: forward when the sound is late, back when it is
    // early. Neither silence nor frames left out: whoever reads the timeline fades from the one place to the other.
    // Only for a clock beyond the pace, and only while drift is corrected (AudioStreamHandover::CorrectDrift).
    std::int32_t slipFrames{};
};

// The clock keeps its place against the system clock by when its frames are mixed, not by when they are heard. What a
// program plays at once goes into the next block, so what was scheduled by the clock (music tied to a chart that runs on
// the system clock) and what is played at once stay together only while the clock is mixed at its time. How long the
// device then takes (its latency) moves both alike and is nobody's to make up for: it is taken as it is.
//
// The place is kept as a line: the system time, in frames, less the clock, on the mean. Two things move the timeline off it:
// - Nothing was mixed for a while: another stream took over (closing a device and opening the next takes time), or the
//   device took fewer frames while it changed its period. An output counts the time that passes between its own blocks
//   (AudioOutputBlock::skippedFrames); the rest is found here.
// - More was mixed at once than before: a stream with a longer buffer fills it first.
// Whoever keeps one timeline (the mixer backend) keeps one of these and asks it about every block. A timeline that is
// off its line is set on it:
// - late: it skips the frames, as an output's own standstill does;
// - early: the block starts with silence and the timeline waits.
//
// How the place is told. A block says when its first frame is heard (performanceCounterTicks and latencyFrames), which
// is exact however late the thread woke, but holds the latency too. When the blocks of an eighth of a second are asked for
// says when the clock is mixed: the time less the clock, on the mean over that spell, which is what a sound that is played
// at a random moment meets. So the latency is what the one says more than the other, and the place is what a block says of
// its being heard, less the latency. A stream's latency is not known before a quarter of a second passed.
// A device wakes its thread evenly. A timer does not, so on a stream that the system clock paces the second word is chance:
// such a stream stays where its first block set it, and what the waits of any thread say counts only as far as it is more
// than chance (MixedWindow::Uncertainty).
//
// When the timeline is set on its line: at the first block of a stream that continues another, by the time that passed
// and what the new stream's buffer takes at first; again a quarter of a second later, by what its blocks say. After that
// whenever a block is further off than the tolerance: by what the blocks say between an eighth and a quarter of a second
// later, when a device that changed has settled and a block that was merely timed badly is forgotten. Then it is told apart
// what is heard at another time because the latency changed, which is taken over at once (the sound is heard that much
// later or earlier from then on, music and what is played at once alike), and what because frames were not mixed.
//
// What is not made up for:
// - A stream found within the tolerance when it was checked from its start stays as it is. What it is off by is
//   remembered, so the next stream is set on the line and not on this one, and nothing adds up over many streams.
// - A stream that plays by the system clock (NoSound) may still part from it slowly, by how its blocks are timed.
//   The line follows what such a stream's blocks say at up to a millisecond a second; nothing is made up for.
// - The tolerance is half a millisecond, or three times how much one block's word differs from the next lately
//   when that is more: a device whose blocks are timed unevenly is not taken to have moved.
// - A device that keeps moving is left alone: a timeline within a stream is set on its line only while there were no
//   more than four such times lately (each counts for about ten seconds, made up for or not). The sound is not cut again
//   and again; the line follows instead, or the pace brings the sound back (below).
//
// A device's clock is not the system's, and over a long stream they part: 13 parts in a million are 4 ms in five
// minutes. On a stream that plays by such a clock (AudioOutputStream::ownClock) the line stays where it is and the
// timeline's pace is matched instead: every block is told how many frames of the clock one of its frames is worth
// (AudioStreamJoin::pace, within a thousandth of 1), by how far the timeline is off the line. So the frame at clock C is
// mixed at the same moment of the system clock however long the stream plays.
// - While a stream is checked the pace is held at what was learned of the device's clock: what it is off by is made up
//   for at once, by a cut, and not slowly.
// - A stream that is left alone is brought back to the line by its pace, at up to a millisecond a second.
// - A device whose clock is further off than the pace may go (a thousandth): the pace stays at its limit and the
//   line follows the rest from a quarter of a millisecond off, as it does on a stream that is not matched. Until the
//   loop has learned that, the rest is found as above (a few cuts in the stream's first seconds).
//   Or, when the program wants the sound kept at its time (CorrectDrift): the pace at its limit brings the sound of a
//   clock within the limit nearer to its time, block by block, and that of a clock beyond it falls ever further away.
//   Once it has fallen further than the tolerance from where it was nearest, it is moved back there at once
//   (AudioStreamJoin::slipFrames). Up to the first move both ways are the same, so a clock the pace matches plays the
//   same samples either way.
//
// Begin and Forget are called while no stream renders; Take on the thread that renders.
class AudioStreamHandover final
{
    // What some blocks in a row say of when the timeline is mixed and when it is heard.
    class MixedWindow final
    {
    public:
        // From `from` to `to` the clock stood at `clock`: the times two blocks in a row were asked for, and the clock as
        // the first left it.
        void Stood(const double from, const double to, const double clock) noexcept
        {
            if (time_ == 0.0 && longest_ == 0.0)
                base_ = from - clock;
            double length = to - from;
            double area = length * ((from + to) / 2.0 - clock - base_);
            if (length > longest_)
            {
                std::swap(length, longest_);
                std::swap(area, longestArea_);
            }
            if (length == 0.0)
                return;
            area_ += area;
            time_ += length;
            squares_ += length * length;
            spread_ += area * area / length;
            ++waits_;
            longestOther_ = std::max(longestOther_, length);
        }
        void Heard(const double said) noexcept
        {
            ++count_;
            heard_ += (said - heard_) / count_;
        }
        // The longest wait is left out of the mean: a thread that is held now and then says nothing of the others. When one
        // more would make up the mean by itself the window goes on.
        [[nodiscard]] bool Tells() const noexcept { return count_ > 0 && longestOther_ * longestOther_ * LeastWaits < squares_; }
        // The system time less the clock, on the mean.
        [[nodiscard]] double Mixed() const noexcept { return base_ + area_ / time_; }
        // How far the mean may be off by chance: the waits of a thread that a device wakes are alike and this is nothing;
        // a timer's are not.
        [[nodiscard]] double Uncertainty() const noexcept
        {
            const double mean = area_ / time_;
            return std::sqrt(std::max(spread_ / time_ - mean * mean, 0.0) / waits_);
        }
        // When the timeline is heard, on the mean of what the blocks said.
        [[nodiscard]] double Heard() const noexcept { return heard_; }

    private:
        // As many waits alike tell the mean.
        static constexpr double LeastWaits = 4.0;

        double base_{};
        double area_{};
        double time_{};
        double squares_{};
        double spread_{};
        int waits_{};
        double longestOther_{};
        double longest_{};
        double longestArea_{};
        double heard_{};
        int count_{};
    };

public:
    // The timeline starts over (the mixer was configured anew): the next stream continues nothing.
    void Forget() noexcept
    {
        hasLine_ = false;
        joins_ = false;
        adopts_ = false;
        checking_ = false;
        settling_ = false;
        hold_ = 0;
    }

    // A stream is about to start. `realTime` is AudioOutputStream::realTime: a stream that follows no clock neither
    // continues the one before nor is continued by the next.
    // `ownClock` is AudioOutputStream::ownClock: the stream's pace is matched to the system clock.
    // `blockFrames` and `bufferFrames` are the stream's: what one wake asks for, and what the first one does.
    void Begin(const int sampleRate, const std::int64_t ticksPerSecond, const bool realTime, const bool ownClock,
               const std::uint32_t blockFrames, const std::uint32_t bufferFrames) noexcept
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
        checkAt_ = 0;
        settling_ = realTime;
        blockFrames_ = blockFrames;
        bufferFrames_ = std::max(blockFrames, bufferFrames);
        told_ = false;
        window_ = MixedWindow{};
        latency_ = 0.0;
        streamFrames_ = 0;
        hold_ = 0;
        off_ = 0;
        uneven_ = 0.0;
        observedSeconds_ = 0.0;
        recentShifts_ = 0.0;
        sinceShiftSeconds_ = 0.0;
        drifts_ = false;
        waits_ = false;
        quietUntil_ = 0;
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
            return AudioStreamJoin{.skippedFrames = block.skippedFrames, .heldFrames = 0, .shifted = false, .latencyFrames = 0, .pace = 1.0, .slipFrames = 0};
        behind_ = behindFrames;
        // The clock stands where the block before left it.
        const double asked = Asked(block);
        if (told_ && asked > asked_)
            window_.Stood(asked_, asked, static_cast<double>(clock) - behindFrames);
        std::uint64_t skipped = block.skippedFrames;
        EndWaitBy(skipped);

        bool shifted = false;
        slip_ = 0;
        movedBy_ = 0;
        double pace = pace_.Held();
        if (joins_)
        {
            joins_ = false;
            // Once the buffer is full the timeline stands as far ahead as a buffer less half of what one wake asks for.
            const double filled = Asked(block) - static_cast<double>(clock + skipped) - bufferFrames_ + blockFrames_ / 2.0;
            Owe(std::llround(filled - line_), skipped);
        }
        else if (hold_ == 0)
        {
            shifted = settling_ ? Settle(block, clock, skipped) : Observe(block, clock, skipped, pace);
        }
        asked_ = Asked(block);
        told_ = hold_ == 0;

        const std::uint32_t held = static_cast<std::uint32_t>(std::min<std::uint64_t>(hold_, block.frames));
        hold_ -= held;
        streamFrames_ += block.frames;
        return AudioStreamJoin{.skippedFrames = skipped, .heldFrames = held, .shifted = shifted, .latencyFrames = movedBy_, .pace = pace, .slipFrames = slip_};
    }

    // A stream is checked by what its blocks say from an eighth of a second after it went off the line...
    static constexpr int WindowDivisor = 8;
    // ...to a quarter of a second after: by then a device that changed has settled.
    static constexpr int CheckDivisor = 4;
    // Half a millisecond: a stream this near the line is left as it is.
    static constexpr int ToleranceDivisor = 2000;
    // What the waits of a thread say is taken to differ only when it does by this many times what chance makes of them.
    static constexpr double ChanceFactor = 3.0;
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
    // A block that says this many tolerances more or less than the one before did not drift there...
    static constexpr double JumpFactor = 1.5;
    // ...and within half a second it was checked.
    static constexpr int QuietDivisor = 2;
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
        GoOnFrom(static_cast<double>(late));
        window_ = MixedWindow{};
        told_ = false;
        hold_ = late < 0 ? std::min(static_cast<std::uint64_t>(-late), LongestWaitSeconds * static_cast<std::uint64_t>(sampleRate_)) : 0;
        pace_.Settle();
        // `late` counted on the block's own skipped frames; a wait takes them back first.
        EndWaitBy(skipped);
    }

    // From here the stream is checked against the line as it is now.
    void Check() noexcept
    {
        checking_ = true;
        checkedLine_ = line_;
        windowAt_ = streamFrames_ + static_cast<std::uint64_t>(sampleRate_ / WindowDivisor);
        checkAt_ = streamFrames_ + static_cast<std::uint64_t>(sampleRate_ / CheckDivisor);
    }

    // A block of a stream whose latency is not known yet. After a quarter of a second it is, by the second eighth, and
    // the timeline is set on its line; the first stream of a timeline says where the line is. Never a shift.
    [[nodiscard]] bool Settle(const AudioOutputBlock& block, const std::uint64_t clock, std::uint64_t& skipped) noexcept
    {
        const double said = Said(block, clock + skipped);
        Listen(said, block.frames);
        if (checkAt_ == 0)
        {
            // Timed from the first block that says where it is: a stream may begin with a long wait.
            windowAt_ = streamFrames_ + static_cast<std::uint64_t>(sampleRate_ / WindowDivisor);
            checkAt_ = streamFrames_ + static_cast<std::uint64_t>(sampleRate_ / CheckDivisor);
        }
        if (adopts_)
        {
            // Until then as the first blocks have it, for a stream that ends sooner.
            const double now = Asked(block) - static_cast<double>(clock + skipped) - block.frames + blockFrames_ / 2.0;
            line_ = hasLine_ ? std::min(line_, now) : now;
            hasLine_ = true;
        }
        if (streamFrames_ < windowAt_)
        {
            window_ = MixedWindow{};
            return false;
        }
        window_.Heard(said);
        if (streamFrames_ < checkAt_ || !window_.Tells())
            return false;
        settling_ = false;
        if (!paced_ && !adopts_)
        {
            // Its first block set it where it belongs: the system clock paces the stream, and the rest follows exactly.
            // When a timer happens to wake its thread is chance, and says nothing better.
            latency_ = window_.Heard() - line_;
            window_ = MixedWindow{};
            return false;
        }
        latency_ = window_.Heard() - window_.Mixed();
        const double mixed = window_.Mixed();
        const double least = std::max(Tolerance(), ChanceFactor * window_.Uncertainty());
        window_ = MixedWindow{};
        if (adopts_)
        {
            adopts_ = false;
            line_ = mixed;
            return false;
        }
        const std::int64_t late = std::llround(mixed - line_);
        if (static_cast<double>(std::abs(late)) > least)
            Owe(late, skipped);
        else
            off_ += late;
        return false;
    }

    // How unevenly the blocks are timed: a running mean at first, then of about the last two seconds.
    void Listen(const double said, const std::uint32_t frames) noexcept
    {
        const double seconds = static_cast<double>(frames) / sampleRate_;
        if (observedSeconds_ > 0.0)
            uneven_ += (std::abs(said - lastSaid_) - uneven_) * std::min(1.0, seconds / std::min(UnevenSeconds, observedSeconds_));
        lastSaid_ = said;
        observedSeconds_ += seconds;
        sinceShiftSeconds_ += seconds;
    }

    [[nodiscard]] double Tolerance() const noexcept
    {
        return std::max(static_cast<double>(sampleRate_) / ToleranceDivisor, UnevenFactor * uneven_);
    }

    // A block of a stream that is on its way: follows the line or keeps the stream's pace, notices that the stream
    // left the line, and sets the stream on it again when the check is due. True when this block makes up for a
    // shift within the stream. `pace` is set when the block's is not what was learned alone.
    [[nodiscard]] bool Observe(const AudioOutputBlock& block, const std::uint64_t clock, std::uint64_t& skipped, double& pace) noexcept
    {
        const double heard = Said(block, clock + skipped);
        const double seconds = static_cast<double>(block.frames) / sampleRate_;
        Listen(heard, block.frames);
        // Where the timeline is mixed: when it is heard, less the latency.
        const double said = heard - latency_;
        const double tolerance = Tolerance();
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
            Check();
        if (!checking_ || streamFrames_ < windowAt_)
            window_ = MixedWindow{};
        else
            window_.Heard(said);
        if (checking_ && streamFrames_ >= checkAt_ && window_.Tells())
            return Conclude(shift, skipped);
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
        FollowLine(said, block.frames);
        return false;
    }

    // The blocks say `frames` less from the next one on, and why is known: the correction of the drift goes on from there.
    void GoOnFrom(const double frames) noexcept
    {
        lastDrift_ -= frames;
        quietUntil_ = 0;
        waits_ = true;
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
        if (!drifting)
        {
            drifts_ = false;
            return false;
        }
        // No clock parts by that much from one block to the next: the device changed. The sound is not moved until it is
        // told how. Where a sound that was moved to its time belongs stays known.
        if (drifts_ && std::abs(said - lastDrift_) > JumpFactor * tolerance)
        {
            quietUntil_ = streamFrames_ + static_cast<std::uint64_t>(sampleRate_ / QuietDivisor);
            if (moved_ && !checking_)
                Check();
        }
        lastDrift_ = said;
        if (!drifts_ || waits_)
            heard_ = said;
        waits_ = (checking_ && !alone_) || streamFrames_ < quietUntil_;
        if (waits_)
        {
            drifts_ = drifts_ && moved_;
            return false;
        }
        if (!drifts_)
        {
            drifts_ = true;
            moved_ = false;
            nearest_ = said;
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
        lastDrift_ -= slip_;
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

    // The check is due: what of its being heard at another time is another latency is taken over, and what is not is made up
    // for when it is more than `least` frames. True when this block makes up for a shift within the stream.
    [[nodiscard]] bool Conclude(const double least, std::uint64_t& skipped) noexcept
    {
        checking_ = false;
        const double heard = window_.Heard() - checkedLine_;
        double late = window_.Mixed() - checkedLine_;
        double longer = heard - late;
        const double told = ChanceFactor * window_.Uncertainty();
        window_ = MixedWindow{};
        // What either is within the tolerance is how the blocks are timed: then it was all the other. A sound that is moved
        // back again and again may be off by more on the way (`least`), which is not the latency's.
        const double tolerance = Tolerance();
        if (std::abs(heard) <= tolerance)
        {
            alone_ = false;
            return false;
        }
        if (std::abs(longer) <= std::max(tolerance, told))
        {
            longer = 0.0;
            late = heard;
        }
        if (std::abs(late) <= std::max(least, told))
        {
            longer = longer != 0.0 && least <= tolerance ? heard : longer;
            late = 0.0;
        }
        if (longer != 0.0)
        {
            line_ = checkedLine_;
            TakeLatency(longer);
        }
        if (late == 0.0)
        {
            alone_ = false;
            return false;
        }
        recentShifts_ = recentShifts_ * std::exp(-sinceShiftSeconds_ / RecentShiftSeconds) + 1.0;
        sinceShiftSeconds_ = 0.0;
        alone_ = recentShifts_ > RecentShiftLimit;
        if (alone_)
            return false;
        // What the line followed of the shift meanwhile is taken back.
        line_ = checkedLine_;
        Owe(std::llround(late), skipped);
        return true;
    }

    // The device takes `frames` longer from now on (less when negative).
    void TakeLatency(const double frames) noexcept
    {
        movedBy_ = static_cast<std::int32_t>(std::lround(frames));
        latency_ += frames;
        GoOnFrom(frames);
        pace_.Settle();
    }

    // When the block was asked for, in frames of system time.
    [[nodiscard]] double Asked(const AudioOutputBlock& block) const noexcept
    {
        const std::int64_t rate = sampleRate_;
        const std::int64_t seconds = block.performanceCounterTicks / ticksPerSecond_;
        const std::int64_t rest = block.performanceCounterTicks % ticksPerSecond_;
        return static_cast<double>(seconds * rate + rest * rate / ticksPerSecond_ - off_);
    }

    // Where the block says the timeline is heard: when its first frame is heard, in frames of system time, less
    // the clock of that frame and what this stream is known to be off by.
    [[nodiscard]] double Said(const AudioOutputBlock& block, const std::uint64_t clock) const noexcept
    {
        return Asked(block) + block.latencyFrames - static_cast<double>(clock) + behind_;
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
    // The stream's latency is not known yet.
    bool settling_{};
    // What one wake of the stream asks for, and what its first one does.
    std::uint32_t blockFrames_{};
    std::uint32_t bufferFrames_{};
    // When the block before was asked for, while the timeline was not waiting.
    bool told_{};
    double asked_{};
    // What the blocks of the second eighth of a check say.
    MixedWindow window_;
    // From being mixed, on the mean, to being heard.
    double latency_{};
    // What the latency changed by, found with the block being taken.
    std::int32_t movedBy_{};
    // Frames of system time at which the timeline's clock 0 is mixed, on the mean.
    double line_{};
    // Frames by which this stream is mixed after the line, left as they are because they are too few to make up for.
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
    // What the block before said, while the sound drifts.
    double lastDrift_{};
    // The sound is not moved, and what follows of it starts from the next word: a check is going on, or the device
    // changed, for which it waits up to quietUntil_ (in frames of the stream).
    bool waits_{};
    std::uint64_t quietUntil_{};
    int slipBlocks_{};
    // What the block being taken moves the sound by.
    std::int32_t slip_{};
    // Shifts found within this stream lately, each fading over about ten seconds, and the time since the last.
    double recentShifts_{};
    double sinceShiftSeconds_{};

    // The stream is being checked: against the line as it was when the check began, by the mean of what the blocks
    // from windowAt_ to checkAt_ (in frames of the stream) say.
    bool checking_{};
    double checkedLine_{};
    std::uint64_t windowAt_{};
    std::uint64_t checkAt_{};
};
} // namespace PhantomAudio
