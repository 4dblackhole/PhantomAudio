#pragma once

#include "Mixer/Effects/MixerEffect.h"

#include <memory>

namespace PhantomAudio
{
// Lets pass what lies below the cutoff: flat, 3 dB down at the cutoff, 24 dB less for every octave above it
// (Butterworth, 4th order).
[[nodiscard]] std::unique_ptr<IMixerEffect> MakeLowPassEffect();
// Lets pass what lies above the cutoff: unchanged at the cutoff, a little over 1 dB up just above it, 12 dB less for
// every octave below it (2nd order, Q 1).
[[nodiscard]] std::unique_ptr<IMixerEffect> MakeHighPassEffect();
} // namespace PhantomAudio
