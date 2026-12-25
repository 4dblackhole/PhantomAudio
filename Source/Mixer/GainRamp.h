#pragma once

#include <cstdint>

namespace PhantomAudio
{
// Frames a volume change, a pause, a resume, a stop, a mute and a change of an effect take, so none of them clicks; a
// bus fade point asked for with a ramp arrives over the same length.
inline constexpr std::uint32_t MixerRampFrames = 64;

// A gain that reaches its target over MixerRampFrames.
struct GainRamp
{
    float level{1.0F}, target{1.0F};
    std::uint32_t remaining{};

    void Aim(const float value, const bool atOnce) noexcept
    {
        target = value;
        remaining = atOnce || level == value ? 0 : MixerRampFrames;
        if (remaining == 0)
            level = value;
    }
    void Settle() noexcept
    {
        level = target;
        remaining = 0;
    }
    // The gain of the next frame.
    [[nodiscard]] float Next() noexcept
    {
        if (remaining == 0)
            return level;
        --remaining;
        // The last step lands on the target itself, not a rounding away from it.
        level = remaining == 0 ? target : level + (target - level) / static_cast<float>(remaining + 1);
        return level;
    }
};
} // namespace PhantomAudio
