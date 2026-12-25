#include "Mixer/Effects/MixerEffect.h"

#include "Mixer/Effects/CutoffEffects.h"
#include "Mixer/Effects/ReverbEffect.h"

#include <algorithm>
#include <array>

namespace PhantomAudio
{
namespace
{
    // The ends of hearing, a little wide.
    constexpr float LowestCutoffHz = 10.0F, HighestCutoffHz = 22'000.0F;
    constexpr float HighestWetDecibels = 20.0F;

    constexpr std::array Kinds{
        MixerEffectKind{EffectKind::LowPass, EffectParameter::CutoffHz, LowestCutoffHz, HighestCutoffHz,
                        HighestCutoffHz, &MakeLowPassEffect},
        MixerEffectKind{EffectKind::HighPass, EffectParameter::CutoffHz, LowestCutoffHz, HighestCutoffHz,
                        LowestCutoffHz, &MakeHighPassEffect},
        MixerEffectKind{EffectKind::Reverb, EffectParameter::WetDecibels, SilentWetDecibels, HighestWetDecibels,
                        SilentWetDecibels, &MakeReverbEffect},
    };
}

const MixerEffectKind* FindMixerEffectKind(const EffectKind kind) noexcept
{
    const auto found = std::ranges::find(Kinds, kind, &MixerEffectKind::kind);
    return found != Kinds.end() ? &*found : nullptr;
}
} // namespace PhantomAudio
