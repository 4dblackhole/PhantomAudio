#pragma once

#include <cstdint>

namespace PhantomAudio
{
// For an output that plays to a clock instead of a device: each time it wakes, what a device with a buffer would
// have it do. The device plays in real time from the buffer; the output fills the buffer again in whole blocks, and
// what the device found empty in between is skipped.
class AudioOutputPacer final
{
public:
    struct Wake
    {
        // Frames of real time that went by with the buffer empty since the wake before.
        std::uint64_t skippedFrames{};
        // Whole blocks to render now; the skipped frames belong to the first.
        std::uint32_t blocks{};
        // Frames the buffer holds ahead of the first of those blocks: how long it waits to be played. Each further
        // block waits a block longer.
        std::uint32_t queuedFrames{};
    };

    // Starts with an empty buffer at `ticks`. bufferFrames is at least blockFrames.
    void Reset(const int sampleRate, const std::uint32_t blockFrames, const std::uint32_t bufferFrames, const std::int64_t ticks,
               const std::int64_t ticksPerSecond) noexcept
    {
        sampleRate_ = sampleRate;
        blockFrames_ = blockFrames;
        bufferFrames_ = bufferFrames;
        startTicks_ = ticks;
        ticksPerSecond_ = ticksPerSecond;
        handedFrames_ = 0;
    }

    [[nodiscard]] Wake Advance(const std::int64_t ticks) noexcept
    {
        const std::uint64_t played = PlayedFrames(ticks);
        Wake wake;
        if (played > handedFrames_)
        {
            wake.skippedFrames = played - handedFrames_;
            handedFrames_ = played;
        }
        wake.queuedFrames = static_cast<std::uint32_t>(handedFrames_ - played);
        wake.blocks = static_cast<std::uint32_t>((played + bufferFrames_ - handedFrames_) / blockFrames_);
        handedFrames_ += static_cast<std::uint64_t>(wake.blocks) * blockFrames_;
        return wake;
    }

private:
    // Frames the device has played by `ticks`, had its buffer never been empty.
    [[nodiscard]] std::uint64_t PlayedFrames(const std::int64_t ticks) const noexcept
    {
        const std::int64_t elapsed = ticks > startTicks_ ? ticks - startTicks_ : 0;
        const std::int64_t seconds = elapsed / ticksPerSecond_;
        const std::int64_t rest = elapsed % ticksPerSecond_;
        return static_cast<std::uint64_t>(seconds * sampleRate_ + rest * sampleRate_ / ticksPerSecond_);
    }

    int sampleRate_{1};
    std::uint32_t blockFrames_{1};
    std::uint32_t bufferFrames_{1};
    std::int64_t startTicks_{};
    std::int64_t ticksPerSecond_{1};
    // Frames handed to the device or skipped so far.
    std::uint64_t handedFrames_{};
};

} // namespace PhantomAudio
