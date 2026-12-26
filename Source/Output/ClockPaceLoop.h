#pragma once
// Audio feature: how fast a timeline's clock must run against the frames a device takes, so that the timeline stays
// with the system clock on a device whose own clock does not.

#include <algorithm>
#include <cmath>

namespace PhantomAudio
{
// A device plays its frames by its own clock, a few parts in a million off the system's: left alone, a timeline that
// moves one frame of its clock per frame of the device parts from the system clock by milliseconds over a long
// song. This says how many frames of the clock one frame of the device is worth (the pace), from how far the
// timeline is heard off its line. It is a loop of the second order: what it has learned of the device's clock stays
// when the error is gone, so a steady difference between the clocks leaves no error. Its speed is a bargain between
// two things: it must learn a device's clock before the error it meets on the way is worth a cut, and it must not
// follow what one block says of its timing.
//
// Pure arithmetic, tested without a device. The thread that renders.
class ClockPaceLoop final
{
public:
    // Nothing is known of the device's clock: a stream starts.
    void Reset() noexcept
    {
        error_ = 0.0;
        learned_ = 0.0;
    }

    // The timeline was set on its line by a cut. What was learned of the device's clock stays.
    void Settle() noexcept { error_ = 0.0; }

    // The pace by what was learned alone: while nobody can tell where the timeline is (a stream that is being
    // checked for a shift, or that waits).
    [[nodiscard]] double Held() const noexcept { return 1.0 + learned_; }

    // The timeline is heard `behindSeconds` after its line (before it when negative), by a block that lasts
    // `seconds`. Gives the pace for that block.
    [[nodiscard]] double Follow(const double behindSeconds, const double seconds) noexcept
    {
        error_ += (behindSeconds - error_) * std::min(1.0, seconds / SmoothSeconds);
        learned_ = std::clamp(learned_ + Speed * Speed * error_ * seconds, -Limit, Limit);
        return 1.0 + std::clamp(2.0 * Speed * error_ + learned_, -Limit, Limit);
    }

    // What was learned says the device's clock is off by the limit or more: the pace cannot match it.
    [[nodiscard]] bool AtLimit() const noexcept { return std::abs(learned_) >= Limit; }

    // What was learned has come back clearly within the limit: a clock that only stood there while it was learned.
    [[nodiscard]] bool WithinLimit() const noexcept { return std::abs(learned_) < 0.9 * Limit; }

    // The pace is within a thousandth of 1: 1.7 cents of pitch at the most, which nobody hears, and ten times what
    // a device's clock is usually off by. A clock further off is matched by the limit and no further
    // (AudioStreamHandover says what becomes of the rest).
    static constexpr double Limit = 0.001;
    // The loop's natural frequency, in radians a second: it has learned a device's clock in about twenty seconds, and
    // a device 200 parts in a million off is never more than 0.45 ms from its line on the way.
    static constexpr double Speed = 0.2;
    // What the blocks say is taken as its mean over about a second: a block that is timed badly moves the pace by a
    // hundredth of what it would.
    static constexpr double SmoothSeconds = 1.0;

private:
    // How far behind its line the timeline is heard, lately.
    double error_{};
    // What the device's clock is off by, as far as it is known: the pace less 1 while the timeline is on its line.
    double learned_{};
};
} // namespace PhantomAudio
