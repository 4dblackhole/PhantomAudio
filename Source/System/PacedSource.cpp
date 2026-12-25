#include "System/PacedSource.h"

#include <algorithm>
#include <cstring>

namespace PhantomAudio
{
namespace
{
    // Frames the kernel reaches on each side of a position.
    constexpr std::size_t Wing = MixerResampleKernel::ZeroCrossings;
    constexpr std::size_t Channels = AudioOutputChannels;
} // namespace

void PacedSource::Begin(const std::uint32_t blockFrames)
{
    blockFrames_ = std::max<std::uint32_t>(blockFrames, 1);
    // What the kernel reaches back to and ahead of one position, a block at the widest pace, and a frame to spare
    // for each rounding.
    const std::size_t room = 2 * Wing + blockFrames_ + blockFrames_ / 256 + 4;
    window_.assign(room * Channels, 0.0F);
    // Silence behind the first frame, as before a sound's start.
    frames_ = 2 * Wing;
    position_ = static_cast<double>(Wing - 1);
}

void PacedSource::Render(IAudioOutputSource& source, const AudioOutputBlock& block, const double pace) noexcept
{
    const double step = std::clamp(pace, 1.0 - WidestPace, 1.0 + WidestPace);
    AudioOutputBlock part = block;
    std::uint32_t done = 0;
    // Once also for a block of no frames: the source still has its skipped frames to take.
    do
    {
        part.frames = std::min(block.frames - done, blockFrames_);
        part.samples = block.samples.subspan(static_cast<std::size_t>(done) * Channels, static_cast<std::size_t>(part.frames) * Channels);
        RenderPart(source, part, step);
        // The device time that passed unheard is the first part's to tell.
        part.skippedFrames = 0;
        done += part.frames;
    } while (done < block.frames);
}

void PacedSource::RenderPart(IAudioOutputSource& source, const AudioOutputBlock& part, const double pace) noexcept
{
    // The last frame given is read at `last`; the kernel reaches Wing frames past the frame it lies in.
    const double last = position_ + (part.frames == 0 ? 0.0 : static_cast<double>(part.frames - 1) * pace);
    const std::size_t needed = part.frames == 0 ? frames_ : static_cast<std::size_t>(last) + Wing + 1;
    AudioOutputBlock ahead = part;
    ahead.frames = static_cast<std::uint32_t>(needed > frames_ ? needed - frames_ : 0);
    ahead.samples = std::span<float>(window_).subspan(frames_ * Channels, static_cast<std::size_t>(ahead.frames) * Channels);
    source.Render(ahead);
    frames_ += ahead.frames;

    for (std::uint32_t frame = 0; frame < part.frames; ++frame)
    {
        const double place = position_ + static_cast<double>(frame) * pace;
        const auto centre = static_cast<std::size_t>(place);
        kernel_.Interpolate(window_.data() + centre * Channels, AudioOutputChannels, place - static_cast<double>(centre), 1.0,
                            part.samples.data() + static_cast<std::size_t>(frame) * Channels);
    }
    position_ += static_cast<double>(part.frames) * pace;

    // What no later position reaches back to goes.
    const std::size_t gone = static_cast<std::size_t>(position_) - (Wing - 1);
    std::memmove(window_.data(), window_.data() + gone * Channels, (frames_ - gone) * Channels * sizeof(float));
    frames_ -= gone;
    position_ -= static_cast<double>(gone);
}
} // namespace PhantomAudio
