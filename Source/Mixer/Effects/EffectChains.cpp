#include "Mixer/Effects/EffectChains.h"

#include "Output/AudioOutput.h"

#include <algorithm>
#include <cstddef>

namespace PhantomAudio
{
EffectChains::EffectChains(const std::uint32_t effects, const std::uint32_t buses, const std::uint32_t mostFrames)
    : entries_(effects),
      order_(effects),
      counts_(buses),
      before_(static_cast<std::size_t>(mostFrames) * AudioOutputChannels),
      ended_(effects)
{
}

void EffectChains::Reset() noexcept
{
    std::ranges::fill(entries_, Entry{});
    std::ranges::fill(counts_, 0U);
    order_.Clear();
    ended_.Clear();
}

void EffectChains::Settle() noexcept
{
    for (Entry& entry : entries_)
        entry.share.Settle();
}

void EffectChains::Add(const AddEffectCommand& command) noexcept
{
    Entry& entry = entries_[command.slot];
    entry = Entry{};
    entry.active = true;
    entry.bus = command.bus;
    entry.effect = command.effect;
    entry.effect->SetValue(command.value, true);
    entry.share.Aim(command.bypassed ? 0.0F : 1.0F, false);
    order_.PushBack(command.slot);
    ++counts_[command.bus];
}

void EffectChains::Remove(const RemoveEffectCommand& command) noexcept
{
    // It may have ended with its bus.
    Entry& entry = entries_[command.slot];
    if (!entry.active)
        return;
    entry.leaving = true;
    entry.share.Aim(0.0F, false);
}

void EffectChains::SetBypassed(const BypassEffectCommand& command) noexcept
{
    Entry& entry = entries_[command.slot];
    if (!entry.active || entry.leaving)
        return;
    entry.share.Aim(command.bypassed ? 0.0F : 1.0F, false);
}

void EffectChains::SetValue(const EffectValueCommand& command) noexcept
{
    Entry& entry = entries_[command.slot];
    // Nothing of an effect is heard before its share leaves 0, so the value is there from its first frame.
    if (entry.active)
        entry.effect->SetValue(command.value, entry.share.level == 0.0F);
}

void EffectChains::EndBus(const std::uint32_t bus) noexcept
{
    for (std::uint32_t slot = 0; slot < entries_.size(); ++slot)
    {
        if (entries_[slot].active && entries_[slot].bus == bus)
            End(slot);
    }
}

void EffectChains::Run(const std::uint32_t bus, float* const samples, const std::uint32_t frames) noexcept
{
    for (std::size_t index = 0; index < order_.size();)
    {
        const std::uint32_t slot = order_.Items()[index];
        Entry& entry = entries_[slot];
        if (entry.bus == bus)
            RunOne(entry, samples, frames);
        // An effect that ends leaves its place to the next one.
        if (entry.bus == bus && entry.leaving && entry.IsOut())
            End(slot);
        else
            ++index;
    }
}

void EffectChains::RunOne(Entry& entry, float* const samples, const std::uint32_t frames) noexcept
{
    if (entry.IsOut())
        return;
    if (entry.share.remaining == 0)
    {
        entry.effect->Process(samples, frames);
        return;
    }
    const std::size_t count = static_cast<std::size_t>(frames) * AudioOutputChannels;
    std::copy_n(samples, count, before_.data());
    entry.effect->Process(samples, frames);
    for (std::uint32_t frame = 0; frame < frames; ++frame)
    {
        const float share = entry.share.Next();
        for (std::size_t sample = static_cast<std::size_t>(frame) * AudioOutputChannels;
             sample < (static_cast<std::size_t>(frame) + 1) * AudioOutputChannels; ++sample)
            samples[sample] = before_[sample] + share * (samples[sample] - before_[sample]);
    }
    // What it heard until now must not sound when it comes back.
    if (entry.IsOut())
        entry.effect->Clear();
}

void EffectChains::End(const std::uint32_t slot) noexcept
{
    Entry& entry = entries_[slot];
    entry.active = false;
    --counts_[entry.bus];
    order_.EraseIf([slot](const std::uint32_t held) { return held == slot; });
    // The last touch of the effect: the program's thread may delete it once it reads this.
    static_cast<void>(ended_.TryPush(slot));
}
} // namespace PhantomAudio
