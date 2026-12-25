#pragma once

// Audio feature: the effects of every bus as the mixer's thread keeps them. The program's thread owns the effects
// (AudioMixer) and sends the commands below through the mixer's queue; an effect that has ended goes back to it
// through TakeEnded.

#include "Mixer/Effects/MixerEffect.h"
#include "Mixer/FixedStorage.h"
#include "Mixer/GainRamp.h"
#include "Mixer/SpscQueue.h"

#include <cstdint>
#include <optional>

namespace PhantomAudio
{
struct AddEffectCommand
{
    std::uint32_t slot{}, bus{};
    // Borrowed until TakeEnded gives the slot. Configured.
    IMixerEffect* effect{}; // style-allow(raw-pointer-member): crosses to the mixer's thread, which takes no lock
    float value{};
    bool bypassed{};
};
struct RemoveEffectCommand
{
    std::uint32_t slot{};
};
struct BypassEffectCommand
{
    std::uint32_t slot{};
    bool bypassed{};
};
struct EffectValueCommand
{
    std::uint32_t slot{};
    float value{};
};

class EffectChains final
{
public:
    // Room for `effects` effects on `buses` buses, for up to `mostFrames` frames at a time.
    EffectChains(std::uint32_t effects, std::uint32_t buses, std::uint32_t mostFrames);

    // ---- Either thread, while the other one is not running ----

    // Forgets every effect, without a report.
    void Reset() noexcept;
    // Everything on its way is there: the bypasses are as they were asked for.
    void Settle() noexcept;

    // ---- Mixer thread ----

    // The effect goes behind those its bus has. It comes in over MixerRampFrames.
    void Add(const AddEffectCommand& command) noexcept;
    // The effect goes out over MixerRampFrames and then ends.
    void Remove(const RemoveEffectCommand& command) noexcept;
    void SetBypassed(const BypassEffectCommand& command) noexcept;
    void SetValue(const EffectValueCommand& command) noexcept;
    // Ends the bus's effects at once.
    void EndBus(std::uint32_t bus) noexcept;
    [[nodiscard]] bool Has(std::uint32_t bus) const noexcept { return counts_[bus] != 0; }
    // Puts the bus's stereo frames through its effects, in the order they were added.
    void Run(std::uint32_t bus, float* samples, std::uint32_t frames) noexcept;

    // ---- The program's thread ----

    // The slot of an effect the mixer's thread is through with; empty when none is left to tell of.
    [[nodiscard]] std::optional<std::uint32_t> TakeEnded() noexcept { return ended_.TryPop(); }

private:
    struct Entry
    {
        bool active{};
        std::uint32_t bus{};
        // Borrowed until the slot is in ended_.
        IMixerEffect* effect{}; // style-allow(raw-pointer-member): the mixer's thread takes no borrow lock
        // How much of the bus goes through the effect; the rest passes it by.
        GainRamp share{0.0F, 0.0F, 0};
        bool leaving{};

        [[nodiscard]] bool IsOut() const noexcept { return share.level == 0.0F && share.remaining == 0; }
    };

    void RunOne(Entry& entry, float* samples, std::uint32_t frames) noexcept;
    void End(std::uint32_t slot) noexcept;

    FixedArray<Entry> entries_;
    // The slots in use, in the order their effects were added.
    FixedList<std::uint32_t> order_;
    // Effects by bus.
    FixedArray<std::uint32_t> counts_;
    // The frames before an effect, while it comes in or goes out.
    FixedArray<float> before_;
    // At most one per slot waits: a slot is used again only after its report was taken.
    SpscQueue<std::uint32_t> ended_;
};
} // namespace PhantomAudio
