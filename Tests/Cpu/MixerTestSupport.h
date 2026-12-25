#pragma once

// What the mixer tests share: sources in memory, and a mixer that renders into a vector and counts what rendering asks
// of the heap.

#include "Mixer/AudioMixer.h"
#include "TestAllocations.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

// A mixer source over samples in memory. Its frames past LoadedFrames are "not loaded yet".
class MemoryMixerSource final : public PhantomAudio::IMixerSource
{
public:
    MemoryMixerSource(const std::uint32_t channels, const std::uint32_t sampleRate, std::vector<float> samples)
        : channels_(channels), sampleRate_(sampleRate), samples_(std::move(samples)), loaded_(samples_.size() / channels)
    {
    }

    [[nodiscard]] std::uint32_t Channels() const noexcept override { return channels_; }
    [[nodiscard]] std::uint32_t SampleRate() const noexcept override { return sampleRate_; }
    [[nodiscard]] std::uint64_t Frames() const noexcept override { return samples_.size() / channels_; }
    [[nodiscard]] std::span<const float> Read(
        const std::uint64_t frame, const std::size_t frames, std::span<float>) noexcept override
    {
        const std::uint64_t loaded = loaded_.load(std::memory_order_acquire);
        if (frame >= loaded)
            return {};
        const std::size_t given = static_cast<std::size_t>(std::min<std::uint64_t>(frames, loaded - frame));
        return {samples_.data() + static_cast<std::size_t>(frame) * channels_, given * channels_};
    }

    void SetLoadedFrames(const std::uint64_t frames) noexcept { loaded_.store(frames, std::memory_order_release); }
    [[nodiscard]] std::span<const float> Samples() const noexcept { return samples_; }

private:
    std::uint32_t channels_;
    std::uint32_t sampleRate_;
    std::vector<float> samples_;
    std::atomic<std::uint64_t> loaded_;
};

// A mixer with the block it renders into; every Render counts the heap use of the call.
class MixerRig final
{
public:
    explicit MixerRig(const int sampleRate, const PhantomAudio::AudioMixerLimits& limits = {}) : mixer(limits)
    {
        mixer.Configure(sampleRate);
    }

    // Renders one block and gives its interleaved stereo samples (valid until the next Render).
    std::span<const float> Render(const std::uint32_t frames, const std::uint64_t skippedFrames = 0)
    {
        block_.assign(static_cast<std::size_t>(frames) * PhantomAudio::AudioOutputChannels, -1000.0F);
        PhantomAudio::AudioOutputBlock block;
        block.samples = block_;
        block.frames = frames;
        block.skippedFrames = skippedFrames;
        {
            const AllocationWatch watch;
            mixer.Render(block);
            heapUses += watch.Count();
        }
        return block_;
    }

    // Renders `blocks` blocks and gives all their samples.
    std::vector<float> RenderMany(const std::uint32_t frames, const std::size_t blocks)
    {
        std::vector<float> all;
        all.reserve(static_cast<std::size_t>(frames) * PhantomAudio::AudioOutputChannels * blocks);
        for (std::size_t block = 0; block < blocks; ++block)
        {
            const std::span<const float> rendered = Render(frames);
            all.insert(all.end(), rendered.begin(), rendered.end());
        }
        return all;
    }

    PhantomAudio::AudioMixer mixer;
    // What Render calls asked of the heap; 0 is the contract.
    std::size_t heapUses{};

private:
    std::vector<float> block_;
};
