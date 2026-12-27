#pragma once

// Audio feature: the period a WASAPI exclusive stream opens with, and what happened to its frames once it plays, worked
// out from the times its thread woke. Pure arithmetic on times and frame counts, tested without a device.
//
// A device held exclusively has two buffers of one period each. At every period it begins to play the one that was
// filled, signals the stream's event, and the stream fills the other. A period that begins with nothing new in its
// buffer is a period in which nothing of the stream is heard: everything after it is heard that much later. The
// device does not tell this, so the periods are counted by time.

#include <cstdint>


namespace PhantomAudio
{
// Windows gives periods in units of 100 ns.
inline constexpr std::int64_t PeriodUnitsPerSecond = 10'000'000;

// The frames of a period at a rate, to the nearest frame.
[[nodiscard]] std::uint32_t PeriodFrames(std::int64_t periodUnits, int sampleRate) noexcept;
// The fewest frames whose period, written as AlignedPeriodUnits writes it, is no shorter than `periodUnits`.
[[nodiscard]] std::uint32_t LeastPeriodFrames(std::int64_t periodUnits, int sampleRate) noexcept;
// The period of `frames` at a rate, as Windows wants it written when it names the frames itself
// (AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED): to the nearest unit.
[[nodiscard]] std::int64_t AlignedPeriodUnits(std::uint32_t frames, int sampleRate) noexcept;
// The period to ask an exclusive stream for. `blockFrames` 0 asks for the device's default period; a shorter block
// than the device's least period opens the least, a longer one than its default opens the default.
[[nodiscard]] std::int64_t ExclusivePeriodUnits(std::uint32_t blockFrames, int sampleRate, std::int64_t defaultUnits,
                                                std::int64_t leastUnits) noexcept;

struct ExclusiveBufferClock
{
    // QPC ticks of one second.
    std::int64_t counterFrequency{};
    int sampleRate{};
    // Frames of one period: what the device plays between two events, and what one wake writes.
    std::uint32_t blockFrames{};
};

class ExclusiveBufferTimeline final
{
public:
    explicit ExclusiveBufferTimeline(const ExclusiveBufferClock& clock) noexcept;

    // The stream starts again. What was learned about the device stays.
    void Restart() noexcept;

    // The stream's event woke the thread at `counter`. The frames the device played with nothing new of the stream
    // since the wake before: a whole period for every event that passed unanswered, and for every block that was
    // dropped. The first wake after a start counts nothing.
    [[nodiscard]] std::uint64_t Woke(std::int64_t counter) noexcept;
    // The block of the last wake was not written (the device had no room for it): it counts as a period that went
    // unanswered, with the next wake.
    void Dropped() noexcept;
    // The stream frame the speaker plays at `counter` (IAudioClock), read after a Woke.
    void Played(std::int64_t counter, double frame) noexcept;

    // Frames until the speaker plays the first frame of a block that is written at `counter`: what is left of the
    // period that plays, and what the device adds. Until the device has told its position it adds nothing.
    [[nodiscard]] std::uint32_t LatencyFrames(std::int64_t counter) const noexcept;

private:
    [[nodiscard]] double PeriodTicks() const noexcept;
    [[nodiscard]] double FramesIn(double ticks) const noexcept;

    ExclusiveBufferClock clock_;
    bool started_{};
    // QPC time of the last event counted: never later than the wake that counted it, and close to the event once a
    // few wakes were prompt.
    double lastEvent_{};
    // Events since the start; the first is the start itself.
    std::uint64_t events_{};
    std::uint32_t dropped_{};
    // Frames the device plays behind the periods as the events tell them; what it adds to the period that plays.
    double deviceFrames_{};
    bool deviceKnown_{};
};

} // namespace PhantomAudio
