#pragma once

// Audio feature: what happened to the frames of a WASAPI shared stream, worked out from what the stream says about its
// buffer. Pure arithmetic on times and frame counts, tested without a device.
//
// Windows' audio engine takes one period of frames out of the stream's buffer at every tick, a fixed time apart, and
// signals the stream's event. A tick that finds the buffer short plays silence in place of what is missing: that is
// how much later everything after it is heard. The stream's own position stops while it has nothing to play, so the
// length of a gap comes from counting ticks.

#include <cstdint>


namespace PhantomAudio
{
struct SharedBufferPeriod
{
    // QPC ticks of one second.
    std::int64_t counterFrequency{};
    // The stream's rate, and the rate the engine mixes at (they differ when Windows converts the stream).
    int streamRate{};
    int engineRate{};
    // Frames the engine takes at one tick, at its own rate, and the step it changes that length in. Any program on the
    // device can change it while the stream plays; the timeline follows.
    std::uint32_t engineFrames{};
    std::uint32_t engineFrameStep{1};
};

class SharedBufferTimeline final
{
public:
    explicit SharedBufferTimeline(const SharedBufferPeriod& period) noexcept;

    // The stream starts again with an empty buffer. What was learned about the device stays.
    void Restart() noexcept;

    // The frames still in the buffer at `counter`. Call it after each wake and right before each write, at a time
    // ObserveFrom lets through. `woken` tells that the stream's event was waited for and has just been signalled.
    void Observe(std::int64_t counter, std::uint32_t bufferedFrames, bool woken) noexcept;
    // `frames` went into the buffer after the last Observe.
    void Wrote(std::uint32_t frames) noexcept;
    // The stream frame the speaker plays at `counter` (IAudioClock), read right after an Observe.
    void Played(std::int64_t counter, double frame) noexcept;

    // The time from which the buffer can be observed and written. It is `counter` itself unless the ticks have to be
    // counted by time (the buffer ran out, or the thread stood still) and one is so near that nobody can tell on which
    // side of it the write falls: then it is just past that tick, and the buffer is read again.
    [[nodiscard]] std::int64_t ObserveFrom(std::int64_t counter, std::uint32_t bufferedFrames,
                                           bool woken) const noexcept;

    // Frames of silence the device played since the last call because the buffer was short.
    [[nodiscard]] std::uint64_t TakeSkippedFrames() noexcept;
    // Frames until the speaker plays a frame written at `counter`. Until the first sound is heard: two periods, which
    // is the least a shared stream takes.
    [[nodiscard]] std::uint32_t LatencyFrames(std::int64_t counter) const noexcept;

private:
    [[nodiscard]] double PeriodFrames() const noexcept;
    [[nodiscard]] double PeriodTicks() const noexcept;
    [[nodiscard]] double FramesIn(double ticks) const noexcept;
    // Whether what is left in the buffer does not tell how many ticks there were since the last Observe.
    [[nodiscard]] bool MustCountByTime(double now, std::uint32_t bufferedFrames, bool woken) const noexcept;
    // What one tick took; true when it shows a new period, which is taken over.
    [[nodiscard]] bool FollowPeriod(double takenFrames) noexcept;

    SharedBufferPeriod period_;
    // A period length seen at wakes that is not period_.engineFrames, and how many times in a row.
    std::uint32_t otherEngineFrames_{};
    int otherEngineFramesSeen_{};

    // QPC time of the last tick counted: never earlier than the tick itself, and close to it once a few wakes were
    // prompt.
    double lastTick_{};
    double lastObserved_{};
    std::uint64_t writtenFrames_{};
    std::uint32_t bufferedFrames_{};
    // Frames written before the buffer last ran out. The position says something about the frames after them only once
    // it has passed them.
    std::uint64_t writtenBeforeGap_{};
    double skippedFrames_{};
    // Frames from a tick until the speaker plays the first frame that tick leaves in the buffer; what the device adds
    // to the frames that are waiting. Empty buffers wait for the next tick, which this includes.
    double framesBehindTick_{};
};

} // namespace PhantomAudio
