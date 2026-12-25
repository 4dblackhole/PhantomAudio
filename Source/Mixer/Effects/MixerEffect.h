#pragma once

// Audio feature: what an effect on a bus is to the mixer, and the kinds there are.

#include "PhantomAudio.h"

#include <cstdint>
#include <memory>

namespace PhantomAudio
{
// Changes a bus's stereo frames in place. Made and configured on the program's thread; the rest runs on the mixer's
// thread, so it must not lock, allocate or wait. Configure comes first.
class IMixerEffect
{
public:
    virtual ~IMixerEffect() = default;
    // The rate of the frames to come. Allocates what they need and forgets what was heard. Only while the mixer does
    // not have the effect, or no output renders. A value is set after it.
    virtual void Configure(int sampleRate) = 0;
    // The effect's one parameter (MixerEffectKind::parameter), inside its range: over MixerRampFrames, or at once.
    virtual void SetValue(float value, bool atOnce) noexcept = 0;
    // `samples` holds `frames` interleaved stereo frames.
    virtual void Process(float* samples, std::uint32_t frames) noexcept = 0;
    // Forgets what was heard: the frames to come sound as if none had been before.
    virtual void Clear() noexcept = 0;
};

struct MixerEffectKind
{
    EffectKind kind{};
    EffectParameter parameter{};
    // The parameter's range. A value outside it is taken as the nearest end.
    float lowest{}, highest{};
    // The value an effect starts with, at which nothing is heard of it.
    float unheard{};
    std::unique_ptr<IMixerEffect> (*make)(){};
};

// Null for a value that names no kind.
[[nodiscard]] const MixerEffectKind* FindMixerEffectKind(EffectKind kind) noexcept;
} // namespace PhantomAudio
