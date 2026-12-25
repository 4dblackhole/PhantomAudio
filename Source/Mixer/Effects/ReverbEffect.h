#pragma once

#include "Mixer/Effects/MixerEffect.h"

#include <memory>

namespace PhantomAudio
{
// A room added to the sound, which itself goes on unchanged. The two sides go in together and come back unlike each
// other: from 20 ms on as early reflections, from 70 ms on also as a tail that falls by 60 dB in 1.5 s (in half that
// at 5 kHz). At a wet level of 0 dB the room holds a little more energy than the sound itself.
[[nodiscard]] std::unique_ptr<IMixerEffect> MakeReverbEffect();
} // namespace PhantomAudio
