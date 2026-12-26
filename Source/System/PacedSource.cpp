#include "System/PacedSource.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace PhantomAudio
{
namespace
{
    // Frames the kernel reaches on each side of a position.
    constexpr std::size_t Wing = MixerResampleKernel::ZeroCrossings;
    constexpr std::size_t Channels = AudioOutputChannels;
} // namespace

void PacedSource::Begin(const std::uint32_t blockFrames, const int sampleRate)
{
    longestSlip_ = static_cast<std::int32_t>(std::lround(LongestSlipSeconds * sampleRate));
    kept_ = static_cast<std::size_t>(longestSlip_);
    fadeFrames_ = std::max<std::uint32_t>(static_cast<std::uint32_t>(std::lround(FadeSeconds * sampleRate)), 1);
    fadeLeft_ = 0;
    blockFrames_ = std::max<std::uint32_t>(blockFrames, 1);
    // What is kept, what the kernel reaches back to and ahead of one position, the longest move, a block at the widest
    // pace, and a frame to spare for each rounding.
    const std::size_t room = 2 * kept_ + 2 * Wing + blockFrames_ + blockFrames_ / 256 + 4;
    window_.assign(room * Channels, 0.0F);
    // Silence behind the first frame, as before a sound's start.
    frames_ = kept_ + 2 * Wing;
    position_ = static_cast<double>(kept_ + Wing - 1);
}

void PacedSource::Render(IAudioOutputSource& source, const AudioOutputBlock& block, const double pace, const std::int32_t slipFrames) noexcept
{
    if (slipFrames != 0)
    {
        const std::int32_t slip = std::clamp(slipFrames, -longestSlip_, longestSlip_);
        position_ += slip;
        fadeFrom_ = -slip;
        fadeLeft_ = fadeFrames_;
    }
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
    const double furthest = position_ + (fadeLeft_ == 0 ? 0 : std::max(fadeFrom_, 0));
    const double last = furthest + (part.frames == 0 ? 0.0 : static_cast<double>(part.frames - 1) * pace);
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
    Fade(part, pace);
    position_ += static_cast<double>(part.frames) * pace;

    // What no later position reaches back to goes: a fade reads from no further back than a move does.
    const std::size_t reached = static_cast<std::size_t>(position_) - (Wing - 1);
    const std::size_t gone = reached > kept_ ? reached - kept_ : 0;
    std::memmove(window_.data(), window_.data() + gone * Channels, (frames_ - gone) * Channels * sizeof(float));
    frames_ -= gone;
    position_ -= static_cast<double>(gone);
}

void PacedSource::Fade(const AudioOutputBlock& part, const double pace) noexcept
{
    const std::uint32_t frames = std::min(part.frames, fadeLeft_);
    for (std::uint32_t frame = 0; frame < frames; ++frame)
    {
        const double place = position_ + fadeFrom_ + static_cast<double>(frame) * pace;
        const auto centre = static_cast<std::size_t>(place);
        std::array<float, Channels> old{};
        kernel_.Interpolate(window_.data() + centre * Channels, AudioOutputChannels, place - static_cast<double>(centre), 1.0, old.data());
        const float share = static_cast<float>(fadeLeft_ - frame) / static_cast<float>(fadeFrames_ + 1);
        for (std::size_t channel = 0; channel < Channels; ++channel)
        {
            float& sample = part.samples[static_cast<std::size_t>(frame) * Channels + channel];
            sample += (old[channel] - sample) * share;
        }
    }
    fadeLeft_ -= frames;
}
} // namespace PhantomAudio
