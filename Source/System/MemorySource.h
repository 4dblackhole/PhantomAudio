#pragma once

// A sound that is whole in the program's memory (PcmMemory, PhantomAudio.h).

#include "Mixer/AudioMixer.h"
#include "PhantomAudio.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>

namespace PhantomAudio
{
// Why the System cannot play `pcm`; empty when it can.
[[nodiscard]] inline std::optional<std::string> CheckPcmMemory(const PcmMemory& pcm)
{
    if (pcm.samples == nullptr || pcm.frames == 0)
        return "A sound needs at least one frame.";
    if (pcm.channels == 0 || pcm.channels > IMixerSource::MaxChannels)
        return "A sound has 1.." + std::to_string(IMixerSource::MaxChannels) + " channels.";
    if (pcm.sampleRate == 0)
        return "A sound needs a sample rate.";
    // The samples are one span in memory.
    if (pcm.frames > std::numeric_limits<std::ptrdiff_t>::max() / sizeof(float) / pcm.channels)
        return "The sound is too long.";
    return std::nullopt;
}

// Reads the program's memory in place and tells the program when it is done with it. `pcm` passed CheckPcmMemory.
class MemorySource final : public IMixerSource
{
public:
    explicit MemorySource(const PcmMemory& pcm) noexcept : pcm_(pcm) {}
    ~MemorySource() override
    {
        if (pcm_.release != nullptr)
            pcm_.release(pcm_.owner);
    }
    MemorySource(const MemorySource&) = delete;
    MemorySource& operator=(const MemorySource&) = delete;

    [[nodiscard]] std::uint32_t Channels() const noexcept override { return pcm_.channels; }
    [[nodiscard]] std::uint32_t SampleRate() const noexcept override { return pcm_.sampleRate; }
    [[nodiscard]] std::uint64_t Frames() const noexcept override { return pcm_.frames; }
    [[nodiscard]] std::span<const float> Read(const std::uint64_t frame, const std::size_t frames, std::span<float>) noexcept override
    {
        const std::uint64_t first = std::min(frame, pcm_.frames);
        const std::size_t count = static_cast<std::size_t>(std::min<std::uint64_t>(frames, pcm_.frames - first));
        const std::span<const float> all(pcm_.samples, static_cast<std::size_t>(pcm_.frames) * pcm_.channels);
        return all.subspan(static_cast<std::size_t>(first) * pcm_.channels, count * pcm_.channels);
    }

private:
    PcmMemory pcm_;
};
} // namespace PhantomAudio
