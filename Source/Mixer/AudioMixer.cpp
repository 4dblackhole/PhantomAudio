#include "Mixer/AudioMixer.h"

#include "Mixer/Effects/EffectChains.h"
#include "Mixer/Effects/MixerEffect.h"
#include "Mixer/FixedStorage.h"
#include "Mixer/GainRamp.h"
#include "Mixer/MixerResampler.h"
#include "Mixer/SpscQueue.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

#include <xmmintrin.h>

namespace PhantomAudio
{
namespace
{
    // Frames mixed at once; a longer block is mixed in pieces of this length.
    constexpr std::uint32_t ChunkFrames = 512;
    // Samples of a source read at once: the frames a run of output needs, with the kernel's reach on both sides.
    constexpr std::size_t ScratchSamples = 32768;
    // Source frames per output frame, whatever the rates and pitches multiply to.
    constexpr double SlowestStep = 1.0 / 64.0, FastestStep = 16.0;
    // A mono source goes to both sides at this gain (equal power, as FMOD places a mono sound in a stereo mix).
    constexpr float MonoGain = 0.70710678F;
    // Front left and right take the centre and their surround at this gain when a 5.1 source is folded to stereo.
    constexpr float FoldGain = 0.70710678F;
    constexpr std::uint32_t SurroundChannels = 6;

    constexpr const char* QueueFullMessage = "The mixer command queue is full.";
    constexpr const char* VoiceEndedMessage = "The mixer voice has ended.";
    constexpr const char* BusGoneMessage = "The mixer bus is gone.";
    constexpr const char* EffectGoneMessage = "The mixer effect is gone.";

    struct FadePoint
    {
        std::uint64_t clock{};
        float volume{};
    };

    struct StartVoiceCommand
    {
        std::uint32_t slot{}, generation{};
        // Borrowed from the program's thread's caller until the voice's end is reported.
        IMixerSource* source{}; // style-allow(raw-pointer-member): crosses to the mixer's thread, which takes no lock
        std::uint32_t bus{};
        float volume{}, pitch{};
        bool paused{};
        std::optional<std::uint64_t> startClock, endClock;
        std::uint64_t startFrame{};
    };
    struct StopVoiceCommand
    {
        std::uint32_t slot{}, generation{};
    };
    struct PauseVoiceCommand
    {
        std::uint32_t slot{}, generation{};
        bool paused{};
    };
    struct VoiceVolumeCommand
    {
        std::uint32_t slot{}, generation{};
        float volume{};
    };
    struct VoicePitchCommand
    {
        std::uint32_t slot{}, generation{};
        float pitch{};
    };
    struct VoiceDelayCommand
    {
        std::uint32_t slot{}, generation{};
        std::uint64_t startClock{};
        std::optional<std::uint64_t> endClock;
    };
    struct CreateBusCommand
    {
        std::uint32_t slot{}, parent{}, depth{};
    };
    struct DestroyBusCommand
    {
        std::uint32_t slot{};
    };
    struct BusVolumeCommand
    {
        std::uint32_t slot{};
        float volume{};
    };
    struct BusPitchCommand
    {
        std::uint32_t slot{};
        float pitch{};
    };
    struct BusMuteCommand
    {
        std::uint32_t slot{};
        bool muted{};
    };
    struct BusFadePointCommand
    {
        std::uint32_t slot{};
        FadePoint point;
    };
    struct BusClearFadeCommand
    {
        std::uint32_t slot{};
        std::uint64_t beginClock{}, endClock{};
    };
    using Command = std::variant<StartVoiceCommand, StopVoiceCommand, PauseVoiceCommand, VoiceVolumeCommand,
                                 VoicePitchCommand, VoiceDelayCommand, CreateBusCommand, DestroyBusCommand,
                                 BusVolumeCommand, BusPitchCommand, BusMuteCommand, BusFadePointCommand,
                                 BusClearFadeCommand, AddEffectCommand, RemoveEffectCommand, BypassEffectCommand,
                                 EffectValueCommand>;
    static_assert(std::is_trivially_copyable_v<Command>);

    struct BusGone
    {
        std::uint32_t slot{};
    };

    // The envelope a bus's fade points draw, at a clock: 1 before the first point, the last point's volume after it,
    // a straight line between two.
    [[nodiscard]] float EnvelopeAt(const std::span<const FadePoint> points, const std::uint64_t clock) noexcept
    {
        if (points.empty() || clock < points.front().clock)
            return 1.0F;
        // The first point after the clock; the one before it is at or before the clock.
        const auto after = std::ranges::upper_bound(points, clock, {}, &FadePoint::clock);
        const FadePoint& from = *(after - 1);
        if (after == points.end())
            return from.volume;
        const double share = static_cast<double>(clock - from.clock) / static_cast<double>(after->clock - from.clock);
        return from.volume + static_cast<float>(share) * (after->volume - from.volume);
    }

    // Fade points in clock order, in room for Limits::fadePoints.
    using FadeList = FixedList<FadePoint>;

    // Puts a point in clock order; a point at a clock that has one replaces its volume.
    void InsertPoint(FadeList& points, const FadePoint point) noexcept
    {
        const std::span<FadePoint> items = points.Items();
        const auto place = std::ranges::lower_bound(items, point.clock, {}, &FadePoint::clock);
        if (place != items.end() && place->clock == point.clock)
            place->volume = point.volume;
        else
            points.InsertAt(static_cast<std::size_t>(place - items.begin()), point);
    }

    void ErasePoints(FadeList& points, const std::uint64_t beginClock, const std::uint64_t endClock) noexcept
    {
        points.EraseIf([=](const FadePoint& point) { return point.clock >= beginClock && point.clock < endClock; });
    }

    // Drops the points the envelope no longer needs at `clock`: all before the last one at or before it.
    void DropPassedPoints(FadeList& points, const std::uint64_t clock) noexcept
    {
        const std::span<FadePoint> items = points.Items();
        const auto after = std::ranges::upper_bound(items, clock, {}, &FadePoint::clock);
        if (after - items.begin() > 1)
            points.EraseFront(static_cast<std::size_t>(after - items.begin()) - 1);
    }

    // The gains a source channel goes to the left and the right side with.
    struct SideGains
    {
        float left{}, right{};
    };
    // Mono goes to both sides and stereo to its own. Of 5.1 (front left, front right, centre, low frequency, surround
    // left, surround right) each side takes its front, and the centre and its surround at FoldGain; the low frequency
    // channel is left out. Any other count goes left and right in turn, scaled so that the sides keep their level.
    [[nodiscard]] SideGains GainsOf(const std::uint32_t channels, const std::uint32_t channel) noexcept
    {
        if (channels == 1)
            return {MonoGain, MonoGain};
        if (channels == SurroundChannels)
        {
            constexpr std::array<SideGains, SurroundChannels> Fold{{
                {1.0F, 0.0F}, {0.0F, 1.0F}, {FoldGain, FoldGain}, {0.0F, 0.0F}, {FoldGain, 0.0F}, {0.0F, FoldGain}}};
            return Fold[channel];
        }
        const float share = 1.0F / std::sqrt(static_cast<float>((channels + 1) / 2));
        return channel % 2 == 0 ? SideGains{share, 0.0F} : SideGains{0.0F, share};
    }

    // Folds interleaved frames of any channel count to stereo.
    void FoldToStereo(const float* const in, const std::size_t frames, const std::uint32_t channels, float* const out) noexcept
    {
        if (channels == AudioOutputChannels)
        {
            std::memcpy(out, in, frames * AudioOutputChannels * sizeof(float));
            return;
        }
        std::fill_n(out, frames * AudioOutputChannels, 0.0F);
        for (std::uint32_t channel = 0; channel < channels; ++channel)
        {
            const SideGains gains = GainsOf(channels, channel);
            for (std::size_t frame = 0; frame < frames; ++frame)
            {
                const float sample = in[frame * channels + channel];
                out[frame * 2] += sample * gains.left;
                out[frame * 2 + 1] += sample * gains.right;
            }
        }
    }

    // One voice as the mixer's thread keeps it.
    struct RenderVoice
    {
        bool active{};
        std::uint32_t generation{};
        // Borrowed until this voice's end is reported (MixerVoiceStart::source).
        IMixerSource* source{}; // style-allow(raw-pointer-member): the mixer's thread takes no borrow lock
        std::uint32_t channels{}, rate{};
        std::uint64_t frames{};
        std::uint32_t bus{};
        // The place in the source: a frame and the part of a frame past it.
        std::uint64_t frame{};
        double fraction{};
        float volume{1.0F}, pitch{1.0F};
        bool paused{}, stopping{};
        // Whether it has given frames since its start: only then do pause, resume and stop ramp.
        bool sounded{};
        std::optional<std::uint64_t> startClock, endClock;
        GainRamp gain;
        // The place a pause found a sounding voice at. A resume goes on from there: the frames given while the pause
        // faded out come again, so a pause costs the voice no time.
        std::optional<std::uint64_t> pausedFrame;
        double pausedFraction{};
        // The mixer's clock when a resume woke the voice: frames skipped in that very block lie before the resume.
        std::optional<std::uint64_t> resumedClock;

        void Retarget() noexcept
        {
            gain.Aim(paused || stopping ? 0.0F : volume, !sounded);
        }
        // Paused and faded out: it keeps its place.
        [[nodiscard]] bool IsHeld() const noexcept
        {
            return paused && gain.remaining == 0;
        }
        [[nodiscard]] bool IsStoppedOut() const noexcept
        {
            return stopping && gain.remaining == 0;
        }
        // On its way to silence for a pause or a stop.
        [[nodiscard]] bool IsFadingOut() const noexcept
        {
            return (paused || stopping) && gain.remaining != 0;
        }
    };

    struct RenderBus
    {
        bool active{};
        std::uint32_t parent{}, depth{};
        float volume{1.0F}, pitch{1.0F};
        bool muted{};
        GainRamp gain;
        // This bus's pitch times that of every bus above it.
        float chainPitch{1.0F};
        FadeList fades;

        void Retarget(const bool atOnce) noexcept
        {
            gain.Aim(muted ? 0.0F : volume, atOnce);
        }
    };

    // The program's thread's own record of a voice slot, a bus slot and an effect slot.
    struct ClientVoice
    {
        std::uint32_t generation{};
        bool live{};
        // What the voice reads, to tell a restart with another source apart.
        const IMixerSource* source{}; // style-allow(raw-pointer-member): compared only; the caller owns the source
    };
    struct ClientBus
    {
        std::uint32_t generation{};
        bool live{};
        std::uint32_t parent{}, depth{};
        float volume{1.0F}, pitch{1.0F};
        bool muted{};
        // The points sent and not yet passed, to know the envelope and how many the bus holds.
        FadeList fades;
    };
    struct ClientEffect
    {
        std::uint32_t generation{};
        // False once it was removed or its bus destroyed; `effect` stays until the mixer's thread is through with it.
        bool live{};
        std::uint32_t bus{};
        std::unique_ptr<IMixerEffect> effect;
        EffectParameter parameter{};
        float lowest{}, highest{}, value{};
        bool bypassed{};
    };

    // While it lives, this thread takes numbers too small for a normal float as 0. The end of a filter's or a
    // reverb's tail is made of them, and the processor is many times slower with them.
    class TinyNumbersAreZero final
    {
    public:
        TinyNumbersAreZero() noexcept : before_(_mm_getcsr()) { _mm_setcsr(before_ | FlushToZero | DenormalsAreZero); }
        ~TinyNumbersAreZero() { _mm_setcsr(before_); }
        TinyNumbersAreZero(const TinyNumbersAreZero&) = delete;
        TinyNumbersAreZero& operator=(const TinyNumbersAreZero&) = delete;

    private:
        static constexpr unsigned int FlushToZero = 0x8000, DenormalsAreZero = 0x0040;
        unsigned int before_;
    };

    [[nodiscard]] bool IsUsableGain(const float value) noexcept
    {
        return std::isfinite(value);
    }
    [[nodiscard]] bool IsUsablePitch(const float value) noexcept
    {
        return std::isfinite(value) && value > 0.0F;
    }
}

struct AudioMixer::State
{
    explicit State(const Limits& limits);

    // ---- The program's thread ----
    [[nodiscard]] bool Send(const Command& command);
    void SendLater(const Command& command);
    void FlushDeferred();
    void Collect();
    void CollectEndedVoices();
    [[nodiscard]] std::optional<std::uint32_t> TakeVoiceSlot();
    [[nodiscard]] std::optional<std::uint32_t> TakeBusSlot();
    [[nodiscard]] bool IsVoiceLive(VoiceId voice) const noexcept;
    [[nodiscard]] bool IsBusLive(BusId bus) const noexcept;
    [[nodiscard]] std::optional<std::uint32_t> TakeEffectSlot();
    [[nodiscard]] bool IsEffectLive(EffectId effect) const noexcept;
    void FreeEffect(std::uint32_t slot) noexcept;
    void ForgetEffect(std::uint32_t slot) noexcept;
    void ResetEffects(int rate);
    [[nodiscard]] std::optional<std::string> RefuseStart(const MixerVoiceStart& start) const;
    [[nodiscard]] StartVoiceCommand MakeStart(const MixerVoiceStart& start, VoiceId voice) const noexcept;
    void Reset(int rate);

    // ---- Mixer thread ----
    void ApplyCommands() noexcept;
    void Apply(const StartVoiceCommand& command) noexcept;
    void Apply(const StopVoiceCommand& command) noexcept;
    void Apply(const PauseVoiceCommand& command) noexcept;
    void Apply(const VoiceVolumeCommand& command) noexcept;
    void Apply(const VoicePitchCommand& command) noexcept;
    void Apply(const VoiceDelayCommand& command) noexcept;
    void Apply(const CreateBusCommand& command) noexcept;
    void Apply(const DestroyBusCommand& command) noexcept;
    void Apply(const BusVolumeCommand& command) noexcept;
    void Apply(const BusPitchCommand& command) noexcept;
    void Apply(const BusMuteCommand& command) noexcept;
    void Apply(const BusFadePointCommand& command) noexcept;
    void Apply(const BusClearFadeCommand& command) noexcept;
    void Apply(const AddEffectCommand& command) noexcept { effects.Add(command); }
    void Apply(const RemoveEffectCommand& command) noexcept { effects.Remove(command); }
    void Apply(const BypassEffectCommand& command) noexcept { effects.SetBypassed(command); }
    void Apply(const EffectValueCommand& command) noexcept { effects.SetValue(command); }
    // The voice a command names, while it still plays.
    [[nodiscard]] RenderVoice* Find(std::uint32_t slot, std::uint32_t generation) noexcept;
    void OrderBuses() noexcept;
    void EndVoice(RenderVoice& voice) noexcept;
    void Skip(std::uint64_t frames) noexcept;
    void SkipVoice(RenderVoice& voice, std::uint64_t frames) noexcept;
    void MixChunk(float* out, std::uint32_t frames) noexcept;
    void MixVoice(RenderVoice& voice, std::uint32_t frames) noexcept;
    [[nodiscard]] bool Produce(RenderVoice& voice, float* target, std::uint32_t frames) noexcept;
    [[nodiscard]] std::uint32_t ReadPlain(RenderVoice& voice, std::uint32_t frames) noexcept;
    [[nodiscard]] std::uint32_t ReadResampled(RenderVoice& voice, double step, std::uint32_t frames) noexcept;
    [[nodiscard]] const float* Window(RenderVoice& voice, std::int64_t first, std::size_t frames) noexcept;
    [[nodiscard]] double StepOf(const RenderVoice& voice) const noexcept;
    void MixBus(std::uint32_t slot, float* into, std::uint32_t frames) noexcept;
    void AddShaped(RenderBus& bus, const float* from, float* into, std::uint32_t frames) noexcept;
    [[nodiscard]] float* Buffer(std::uint32_t bus) noexcept;

    const Limits limits;
    // Written by Reset while no output renders; read by both threads.
    int sampleRate{};

    // ---- Between the threads ----
    SpscQueue<Command> commands;
    // The buses the mixer's thread let go of. At most one per slot waits: a slot is used again only after its report
    // was taken.
    SpscQueue<BusGone> busReports;
    // By voice slot: the generation of the last voice that ended there, 0 before any did. The mixer's thread writes
    // it and Collect compares it with the generation the program's thread holds. A slot has one place for it however
    // often its voice was restarted, so no end is lost and nothing here can fill up.
    FixedArray<std::atomic<std::uint32_t>> endedGenerations;
    std::atomic<std::uint64_t> publishedClock{};
    std::atomic<std::uint64_t> skips{}, skippedFrames{}, missingSourceFrames{};

    // ---- The program's thread ----
    std::vector<ClientVoice> clientVoices;
    std::vector<std::uint32_t> freeVoices;
    std::size_t liveVoices{};
    // Slot 0 is the master bus.
    std::vector<ClientBus> clientBuses;
    std::vector<std::uint32_t> freeBuses;
    std::vector<ClientEffect> clientEffects;
    std::vector<std::uint32_t> freeEffects;
    // The slots of the live effects, in the order they were added.
    std::vector<std::uint32_t> effectOrder;
    // Stops and removals that found the queue full; the next Collect or Send sends them.
    std::vector<Command> deferred;

    // ---- Mixer thread ----
    FixedArray<RenderVoice> voices;
    std::size_t activeVoices{};
    // Slot 0 is the master bus.
    FixedArray<RenderBus> buses;
    // The live buses but the master, deepest first: each is mixed into its parent before the parent is.
    FixedList<std::uint32_t> busOrder;
    // ChunkFrames stereo frames per bus slot.
    FixedArray<float> busBuffers;
    EffectChains effects;
    // A bus with effects as its volume left it: ChunkFrames stereo frames.
    FixedArray<float> effectFrames;
    // What a source's frames are read into, the frames a voice gives before they are folded, and after.
    FixedArray<float> scratch, voiceFrames, voiceStereo;
    MixerResampleKernel kernel;
    std::uint64_t clock{};
    // Frames the whole mix still takes to come back after a skip.
    std::uint32_t skipFadeRemaining{};
};

AudioMixer::State::State(const Limits& given)
    : limits(given),
      commands(given.commands),
      busReports(given.buses),
      endedGenerations(given.voices),
      clientVoices(given.voices),
      clientBuses(static_cast<std::size_t>(given.buses) + 1),
      clientEffects(given.effects),
      voices(given.voices),
      buses(static_cast<std::size_t>(given.buses) + 1),
      busOrder(given.buses),
      busBuffers((static_cast<std::size_t>(given.buses) + 1) * ChunkFrames * AudioOutputChannels),
      effects(given.effects, given.buses + 1, ChunkFrames),
      effectFrames(static_cast<std::size_t>(ChunkFrames) * AudioOutputChannels),
      scratch(ScratchSamples),
      voiceFrames(static_cast<std::size_t>(ChunkFrames) * IMixerSource::MaxChannels),
      voiceStereo(static_cast<std::size_t>(ChunkFrames) * AudioOutputChannels)
{
    freeVoices.reserve(given.voices);
    freeBuses.reserve(given.buses);
    freeEffects.reserve(given.effects);
    effectOrder.reserve(given.effects);
    for (RenderBus& bus : buses)
        bus.fades = FadeList(given.fadePoints);
    for (ClientBus& bus : clientBuses)
        bus.fades = FadeList(given.fadePoints);
    Reset(0);
}

// Starts everything anew at a rate: no voice, the buses and effects as the program's thread set them, the clock at 0. Only while
// no output renders, since it writes what the mixer's thread owns.
void AudioMixer::State::Reset(const int rate)
{
    sampleRate = rate;
    commands.Clear();
    busReports.Clear();
    deferred.clear();
    freeVoices.clear();
    for (std::uint32_t slot = limits.voices; slot-- > 0;)
    {
        clientVoices[slot].live = false;
        voices[slot].active = false;
        freeVoices.push_back(slot);
    }
    liveVoices = 0;
    activeVoices = 0;
    freeBuses.clear();
    clientBuses[0].live = true;
    for (std::uint32_t slot = limits.buses + 1; slot-- > 0;)
    {
        ClientBus& from = clientBuses[slot];
        from.fades.Clear();
        RenderBus& bus = buses[slot];
        bus.active = from.live;
        bus.parent = from.parent;
        bus.depth = from.depth;
        bus.volume = from.volume;
        bus.pitch = from.pitch;
        bus.muted = from.muted;
        bus.fades.Clear();
        bus.Retarget(true);
        if (!from.live && slot != 0)
            freeBuses.push_back(slot);
    }
    OrderBuses();
    ResetEffects(rate);
    clock = 0;
    skipFadeRemaining = 0;
    publishedClock.store(0, std::memory_order_release);
}

// The live effects anew, and an end to those the mixer's thread had yet to report.
void AudioMixer::State::ResetEffects(const int rate)
{
    effects.Reset();
    freeEffects.clear();
    for (std::uint32_t slot = limits.effects; slot-- > 0;)
    {
        if (!clientEffects[slot].live)
            FreeEffect(slot);
    }
    for (const std::uint32_t slot : effectOrder)
    {
        const ClientEffect& held = clientEffects[slot];
        held.effect->Configure(rate);
        effects.Add({slot, held.bus, held.effect.get(), held.value, held.bypassed});
    }
    effects.Settle();
}

// ---------------------------------------------------------------------------------------------------------------
// The program's thread
// ---------------------------------------------------------------------------------------------------------------

bool AudioMixer::State::Send(const Command& command)
{
    FlushDeferred();
    return deferred.empty() && commands.TryPush(command);
}

void AudioMixer::State::SendLater(const Command& command)
{
    if (!Send(command))
        deferred.push_back(command);
}

void AudioMixer::State::FlushDeferred()
{
    std::size_t sent = 0;
    while (sent < deferred.size() && commands.TryPush(deferred[sent]))
        ++sent;
    deferred.erase(deferred.begin(), deferred.begin() + static_cast<std::ptrdiff_t>(sent));
}

void AudioMixer::State::Collect()
{
    CollectEndedVoices();
    while (const std::optional<BusGone> gone = busReports.TryPop())
        freeBuses.push_back(gone->slot);
    while (const std::optional<std::uint32_t> ended = effects.TakeEnded())
        FreeEffect(*ended);
    FlushDeferred();
}

// A voice has ended when the mixer's thread wrote the generation the program's thread holds for its slot. An older
// generation there is the end of a voice a restart replaced since.
void AudioMixer::State::CollectEndedVoices()
{
    if (liveVoices == 0)
        return;
    for (std::uint32_t slot = 0; slot < limits.voices; ++slot)
    {
        ClientVoice& voice = clientVoices[slot];
        if (!voice.live || endedGenerations[slot].load(std::memory_order_acquire) != voice.generation)
            continue;
        voice.live = false;
        --liveVoices;
        freeVoices.push_back(slot);
    }
}

std::optional<std::uint32_t> AudioMixer::State::TakeVoiceSlot()
{
    if (freeVoices.empty())
        Collect();
    if (freeVoices.empty())
        return std::nullopt;
    const std::uint32_t slot = freeVoices.back();
    freeVoices.pop_back();
    return slot;
}

std::optional<std::uint32_t> AudioMixer::State::TakeBusSlot()
{
    if (freeBuses.empty())
        Collect();
    if (freeBuses.empty())
        return std::nullopt;
    const std::uint32_t slot = freeBuses.back();
    freeBuses.pop_back();
    return slot;
}

std::optional<std::uint32_t> AudioMixer::State::TakeEffectSlot()
{
    if (freeEffects.empty())
        Collect();
    if (freeEffects.empty())
        return std::nullopt;
    const std::uint32_t slot = freeEffects.back();
    freeEffects.pop_back();
    return slot;
}

bool AudioMixer::State::IsEffectLive(const EffectId effect) const noexcept
{
    if (effect.slot >= clientEffects.size())
        return false;
    const ClientEffect& held = clientEffects[effect.slot];
    return held.live && held.generation == effect.generation;
}

// The mixer's thread is through with the slot: another effect may have it.
void AudioMixer::State::FreeEffect(const std::uint32_t slot) noexcept
{
    clientEffects[slot].effect.reset();
    freeEffects.push_back(slot);
}

// The program's hold ends; the slot is free once the mixer's thread is through with it.
void AudioMixer::State::ForgetEffect(const std::uint32_t slot) noexcept
{
    clientEffects[slot].live = false;
    std::erase(effectOrder, slot);
}

bool AudioMixer::State::IsVoiceLive(const VoiceId voice) const noexcept
{
    if (voice.slot >= clientVoices.size())
        return false;
    const ClientVoice& held = clientVoices[voice.slot];
    return held.live && held.generation == voice.generation;
}

bool AudioMixer::State::IsBusLive(const BusId bus) const noexcept
{
    if (bus.slot >= clientBuses.size())
        return false;
    const ClientBus& held = clientBuses[bus.slot];
    return held.live && held.generation == bus.generation;
}

std::optional<std::string> AudioMixer::State::RefuseStart(const MixerVoiceStart& start) const
{
    if (sampleRate <= 0)
        return "The mixer has no sample rate yet.";
    if (start.source == nullptr)
        return "A mixer voice needs a source.";
    const std::uint32_t channels = start.source->Channels();
    if (channels == 0 || channels > IMixerSource::MaxChannels || start.source->SampleRate() == 0)
        return "The mixer source has an unsupported format.";
    if (start.startFrame >= start.source->Frames())
        return "Source position is past the clip end.";
    if (!IsUsableGain(start.volume) || !IsUsablePitch(start.pitch))
        return "A mixer voice needs a finite volume and a pitch above 0.";
    if (!IsBusLive(start.bus))
        return BusGoneMessage;
    return std::nullopt;
}

StartVoiceCommand AudioMixer::State::MakeStart(const MixerVoiceStart& start, const VoiceId voice) const noexcept
{
    return {voice.slot, voice.generation, start.source, start.bus.slot, start.volume, start.pitch, start.paused,
            start.startClock, start.endClock, start.startFrame};
}

AudioMixer::AudioMixer(const Limits& limits) : state_(std::make_unique<State>(limits)) {}

AudioMixer::~AudioMixer() = default;

void AudioMixer::Configure(const int sampleRate)
{
    state_->Reset(sampleRate);
}

int AudioMixer::SampleRate() const noexcept
{
    return state_->sampleRate;
}

std::variant<VoiceId, std::string> AudioMixer::StartVoice(const MixerVoiceStart& start)
{
    State& state = *state_;
    if (auto refused = state.RefuseStart(start))
        return std::move(*refused);
    const std::optional<std::uint32_t> slot = state.TakeVoiceSlot();
    if (!slot)
        return "All " + std::to_string(state.limits.voices) + " mixer voices are in use.";
    ClientVoice& held = state.clientVoices[*slot];
    const VoiceId voice{*slot, held.generation + 1};
    if (!state.Send(state.MakeStart(start, voice)))
    {
        state.freeVoices.push_back(*slot);
        return QueueFullMessage;
    }
    held.generation = voice.generation;
    held.live = true;
    held.source = start.source;
    ++state.liveVoices;
    return voice;
}

std::variant<VoiceId, std::string> AudioMixer::RestartVoice(const VoiceId voice, const MixerVoiceStart& start)
{
    State& state = *state_;
    if (!state.IsVoiceLive(voice))
        return VoiceEndedMessage;
    if (auto refused = state.RefuseStart(start))
        return std::move(*refused);
    ClientVoice& held = state.clientVoices[voice.slot];
    if (start.source != held.source)
        return "A restart keeps the voice's source.";
    // A new generation: the mixer's thread may have ended the voice by itself a moment ago, and that end, which
    // Collect has not seen yet, must not be taken for the end of what starts here.
    const VoiceId restarted{voice.slot, held.generation + 1};
    if (!state.Send(state.MakeStart(start, restarted)))
        return QueueFullMessage;
    held.generation = restarted.generation;
    return restarted;
}

void AudioMixer::StopVoice(const VoiceId voice)
{
    if (state_->IsVoiceLive(voice))
        state_->SendLater(StopVoiceCommand{voice.slot, voice.generation});
}

std::optional<std::string> AudioMixer::SetVoicePaused(const VoiceId voice, const bool paused)
{
    if (!state_->IsVoiceLive(voice))
        return VoiceEndedMessage;
    return state_->Send(PauseVoiceCommand{voice.slot, voice.generation, paused})
        ? std::nullopt : std::optional<std::string>(QueueFullMessage);
}

std::optional<std::string> AudioMixer::SetVoiceVolume(const VoiceId voice, const float volume)
{
    if (!state_->IsVoiceLive(voice))
        return VoiceEndedMessage;
    if (!IsUsableGain(volume))
        return "A volume must be finite.";
    return state_->Send(VoiceVolumeCommand{voice.slot, voice.generation, volume})
        ? std::nullopt : std::optional<std::string>(QueueFullMessage);
}

std::optional<std::string> AudioMixer::SetVoicePitch(const VoiceId voice, const float pitch)
{
    if (!state_->IsVoiceLive(voice))
        return VoiceEndedMessage;
    if (!IsUsablePitch(pitch))
        return "A pitch must be finite and above 0.";
    return state_->Send(VoicePitchCommand{voice.slot, voice.generation, pitch})
        ? std::nullopt : std::optional<std::string>(QueueFullMessage);
}

std::optional<std::string> AudioMixer::SetVoiceDelay(
    const VoiceId voice, const std::uint64_t startClock, const std::optional<std::uint64_t> endClock)
{
    if (!state_->IsVoiceLive(voice))
        return VoiceEndedMessage;
    return state_->Send(VoiceDelayCommand{voice.slot, voice.generation, startClock, endClock})
        ? std::nullopt : std::optional<std::string>(QueueFullMessage);
}

bool AudioMixer::IsVoiceLive(const VoiceId voice) const noexcept
{
    return state_->IsVoiceLive(voice);
}

std::size_t AudioMixer::LiveVoices() const noexcept
{
    return state_->liveVoices;
}

std::variant<BusId, std::string> AudioMixer::CreateBus(const BusId parent)
{
    State& state = *state_;
    if (!state.IsBusLive(parent))
        return BusGoneMessage;
    const std::optional<std::uint32_t> slot = state.TakeBusSlot();
    if (!slot)
        return "All " + std::to_string(state.limits.buses) + " mixer buses are in use.";
    const std::uint32_t depth = state.clientBuses[parent.slot].depth + 1;
    if (!state.Send(CreateBusCommand{*slot, parent.slot, depth}))
    {
        state.freeBuses.push_back(*slot);
        return QueueFullMessage;
    }
    ClientBus& held = state.clientBuses[*slot];
    const std::uint32_t generation = held.generation + 1;
    held.generation = generation;
    held.live = true;
    held.parent = parent.slot;
    held.depth = depth;
    held.volume = 1.0F;
    held.pitch = 1.0F;
    held.muted = false;
    held.fades.Clear();
    return BusId{*slot, generation};
}

void AudioMixer::DestroyBus(const BusId bus)
{
    State& state = *state_;
    if (bus.slot == 0 || !state.IsBusLive(bus))
        return;
    state.clientBuses[bus.slot].live = false;
    for (ClientBus& child : state.clientBuses)
    {
        if (child.live && child.parent == bus.slot)
        {
            child.parent = 0;
            child.depth = 1;
        }
    }
    for (std::uint32_t slot = 0; slot < state.clientEffects.size(); ++slot)
    {
        if (state.clientEffects[slot].live && state.clientEffects[slot].bus == bus.slot)
            state.ForgetEffect(slot);
    }
    state.SendLater(DestroyBusCommand{bus.slot});
}

std::optional<std::string> AudioMixer::SetBusVolume(const BusId bus, const float volume)
{
    State& state = *state_;
    if (!state.IsBusLive(bus))
        return BusGoneMessage;
    if (!IsUsableGain(volume))
        return "A volume must be finite.";
    if (!state.Send(BusVolumeCommand{bus.slot, volume}))
        return QueueFullMessage;
    state.clientBuses[bus.slot].volume = volume;
    return std::nullopt;
}

std::optional<std::string> AudioMixer::SetBusPitch(const BusId bus, const float pitch)
{
    State& state = *state_;
    if (!state.IsBusLive(bus))
        return BusGoneMessage;
    if (!IsUsablePitch(pitch))
        return "A pitch must be finite and above 0.";
    if (!state.Send(BusPitchCommand{bus.slot, pitch}))
        return QueueFullMessage;
    state.clientBuses[bus.slot].pitch = pitch;
    return std::nullopt;
}

std::optional<std::string> AudioMixer::SetBusMuted(const BusId bus, const bool muted)
{
    State& state = *state_;
    if (!state.IsBusLive(bus))
        return BusGoneMessage;
    if (!state.Send(BusMuteCommand{bus.slot, muted}))
        return QueueFullMessage;
    state.clientBuses[bus.slot].muted = muted;
    return std::nullopt;
}

std::optional<std::string> AudioMixer::AddBusFadePoint(
    const BusId bus, const std::uint64_t clock, const float volume, const bool ramp)
{
    State& state = *state_;
    if (!state.IsBusLive(bus))
        return BusGoneMessage;
    if (!IsUsableGain(volume))
        return "A volume must be finite.";
    FadeList& fades = state.clientBuses[bus.slot].fades;
    DropPassedPoints(fades, Clock());
    const std::size_t needed = ramp ? 2 : 1;
    if (fades.size() + needed > state.limits.fadePoints)
        return "The mixer bus holds too many fade points.";
    if (ramp && clock >= MixerRampFrames)
    {
        // Where the envelope is one ramp before the point, so the volume arrives from there.
        const FadePoint from{clock - MixerRampFrames, EnvelopeAt(fades.Items(), clock - MixerRampFrames)};
        if (!state.Send(BusFadePointCommand{bus.slot, from}))
            return QueueFullMessage;
        InsertPoint(fades, from);
    }
    if (!state.Send(BusFadePointCommand{bus.slot, FadePoint{clock, volume}}))
        return QueueFullMessage;
    InsertPoint(fades, FadePoint{clock, volume});
    return std::nullopt;
}

std::optional<std::string> AudioMixer::ClearBusFadePoints(
    const BusId bus, const std::uint64_t beginClock, const std::uint64_t endClock)
{
    State& state = *state_;
    if (!state.IsBusLive(bus))
        return BusGoneMessage;
    if (!state.Send(BusClearFadeCommand{bus.slot, beginClock, endClock}))
        return QueueFullMessage;
    ErasePoints(state.clientBuses[bus.slot].fades, beginClock, endClock);
    return std::nullopt;
}

bool AudioMixer::IsBusLive(const BusId bus) const noexcept
{
    return state_->IsBusLive(bus);
}

std::variant<EffectId, std::string> AudioMixer::AddEffect(const BusId bus, const EffectKind kind)
{
    State& state = *state_;
    if (state.sampleRate <= 0)
        return "The mixer has no sample rate yet.";
    if (!state.IsBusLive(bus))
        return BusGoneMessage;
    const MixerEffectKind* const made = FindMixerEffectKind(kind);
    if (made == nullptr)
        return "There is no such kind of effect.";
    const std::optional<std::uint32_t> slot = state.TakeEffectSlot();
    if (!slot)
        return "All " + std::to_string(state.limits.effects) + " mixer effects are in use.";
    ClientEffect& held = state.clientEffects[*slot];
    held.effect = made->make();
    held.effect->Configure(state.sampleRate);
    if (!state.Send(AddEffectCommand{*slot, bus.slot, held.effect.get(), made->unheard, false}))
    {
        state.FreeEffect(*slot);
        return QueueFullMessage;
    }
    ++held.generation;
    held.live = true;
    held.bus = bus.slot;
    held.parameter = made->parameter;
    held.lowest = made->lowest;
    held.highest = made->highest;
    held.value = made->unheard;
    held.bypassed = false;
    state.effectOrder.push_back(*slot);
    return EffectId{*slot, held.generation};
}

void AudioMixer::RemoveEffect(const EffectId effect)
{
    if (!state_->IsEffectLive(effect))
        return;
    state_->ForgetEffect(effect.slot);
    state_->SendLater(RemoveEffectCommand{effect.slot});
}

std::optional<std::string> AudioMixer::SetEffectBypassed(const EffectId effect, const bool bypassed)
{
    State& state = *state_;
    if (!state.IsEffectLive(effect))
        return EffectGoneMessage;
    if (!state.Send(BypassEffectCommand{effect.slot, bypassed}))
        return QueueFullMessage;
    state.clientEffects[effect.slot].bypassed = bypassed;
    return std::nullopt;
}

std::optional<std::string> AudioMixer::SetEffectParameter(
    const EffectId effect, const EffectParameter parameter, const float value)
{
    State& state = *state_;
    if (!state.IsEffectLive(effect))
        return EffectGoneMessage;
    ClientEffect& held = state.clientEffects[effect.slot];
    if (parameter != held.parameter)
        return "The mixer effect has no such parameter.";
    if (!std::isfinite(value))
        return "An effect's parameter must be finite.";
    const float inside = std::clamp(value, held.lowest, held.highest);
    if (!state.Send(EffectValueCommand{effect.slot, inside}))
        return QueueFullMessage;
    held.value = inside;
    return std::nullopt;
}

bool AudioMixer::IsEffectLive(const EffectId effect) const noexcept
{
    return state_->IsEffectLive(effect);
}

void AudioMixer::Collect()
{
    state_->Collect();
}

std::uint64_t AudioMixer::Clock() const noexcept
{
    return state_->publishedClock.load(std::memory_order_acquire);
}

AudioMixerCounters AudioMixer::Counters() const noexcept
{
    const State& state = *state_;
    return {state.skips.load(std::memory_order_relaxed), state.skippedFrames.load(std::memory_order_relaxed),
            state.missingSourceFrames.load(std::memory_order_relaxed)};
}

// ---------------------------------------------------------------------------------------------------------------
// Mixer thread
// ---------------------------------------------------------------------------------------------------------------

void AudioMixer::Render(const AudioOutputBlock& block) noexcept
{
    const TinyNumbersAreZero tinyNumbers;
    State& state = *state_;
    state.ApplyCommands();
    if (block.skippedFrames != 0)
        state.Skip(block.skippedFrames);
    for (std::uint32_t done = 0; done < block.frames;)
    {
        const std::uint32_t frames = std::min(block.frames - done, ChunkFrames);
        state.MixChunk(block.samples.data() + static_cast<std::size_t>(done) * AudioOutputChannels, frames);
        done += frames;
    }
    state.publishedClock.store(state.clock, std::memory_order_release);
}

void AudioMixer::State::ApplyCommands() noexcept
{
    while (const std::optional<Command> command = commands.TryPop())
        std::visit([this](const auto& taken) noexcept { Apply(taken); }, *command);
}

RenderVoice* AudioMixer::State::Find(const std::uint32_t slot, const std::uint32_t generation) noexcept
{
    RenderVoice& voice = voices[slot];
    return voice.active && voice.generation == generation ? &voice : nullptr;
}

void AudioMixer::State::Apply(const StartVoiceCommand& command) noexcept
{
    // The slot is the program's thread's to give: free for a new voice, or its live voice's for a restart. A restart
    // replaces the voice that plays there without an end of its own, and starts just the same when that voice ended
    // by itself since the program's thread last looked.
    RenderVoice& voice = voices[command.slot];
    if (!voice.active)
        ++activeVoices;
    voice = RenderVoice{};
    voice.active = true;
    voice.generation = command.generation;
    voice.source = command.source;
    voice.channels = command.source->Channels();
    voice.rate = command.source->SampleRate();
    voice.frames = command.source->Frames();
    voice.bus = buses[command.bus].active ? command.bus : 0;
    voice.frame = command.startFrame;
    voice.volume = command.volume;
    voice.pitch = command.pitch;
    voice.paused = command.paused;
    voice.startClock = command.startClock;
    voice.endClock = command.endClock;
    voice.Retarget();
}

void AudioMixer::State::Apply(const StopVoiceCommand& command) noexcept
{
    if (RenderVoice* const voice = Find(command.slot, command.generation))
    {
        voice->stopping = true;
        voice->Retarget();
    }
}

void AudioMixer::State::Apply(const PauseVoiceCommand& command) noexcept
{
    if (RenderVoice* const voice = Find(command.slot, command.generation))
    {
        if (command.paused && !voice->paused && voice->sounded)
        {
            voice->pausedFrame = voice->frame;
            voice->pausedFraction = voice->fraction;
        }
        if (!command.paused && voice->paused)
            voice->resumedClock = clock;
        if (!command.paused && voice->pausedFrame)
        {
            voice->frame = *voice->pausedFrame;
            voice->fraction = voice->pausedFraction;
            voice->pausedFrame.reset();
        }
        voice->paused = command.paused;
        voice->Retarget();
    }
}

void AudioMixer::State::Apply(const VoiceVolumeCommand& command) noexcept
{
    if (RenderVoice* const voice = Find(command.slot, command.generation))
    {
        voice->volume = command.volume;
        voice->Retarget();
    }
}

void AudioMixer::State::Apply(const VoicePitchCommand& command) noexcept
{
    if (RenderVoice* const voice = Find(command.slot, command.generation))
        voice->pitch = command.pitch;
}

void AudioMixer::State::Apply(const VoiceDelayCommand& command) noexcept
{
    if (RenderVoice* const voice = Find(command.slot, command.generation))
    {
        voice->startClock = command.startClock;
        voice->endClock = command.endClock;
    }
}

void AudioMixer::State::Apply(const CreateBusCommand& command) noexcept
{
    RenderBus& bus = buses[command.slot];
    bus.active = true;
    bus.parent = buses[command.parent].active ? command.parent : 0;
    bus.depth = command.depth;
    bus.volume = 1.0F;
    bus.pitch = 1.0F;
    bus.muted = false;
    bus.fades.Clear();
    bus.Retarget(true);
    OrderBuses();
}

void AudioMixer::State::Apply(const DestroyBusCommand& command) noexcept
{
    buses[command.slot].active = false;
    effects.EndBus(command.slot);
    for (RenderVoice& voice : voices)
    {
        if (voice.bus == command.slot)
            voice.bus = 0;
    }
    for (RenderBus& bus : buses)
    {
        if (bus.active && bus.parent == command.slot)
        {
            bus.parent = 0;
            bus.depth = 1;
        }
    }
    OrderBuses();
    static_cast<void>(busReports.TryPush(BusGone{command.slot}));
}

void AudioMixer::State::Apply(const BusVolumeCommand& command) noexcept
{
    RenderBus& bus = buses[command.slot];
    bus.volume = command.volume;
    bus.Retarget(false);
}

void AudioMixer::State::Apply(const BusPitchCommand& command) noexcept
{
    buses[command.slot].pitch = command.pitch;
}

void AudioMixer::State::Apply(const BusMuteCommand& command) noexcept
{
    RenderBus& bus = buses[command.slot];
    bus.muted = command.muted;
    bus.Retarget(false);
}

void AudioMixer::State::Apply(const BusFadePointCommand& command) noexcept
{
    InsertPoint(buses[command.slot].fades, command.point);
}

void AudioMixer::State::Apply(const BusClearFadeCommand& command) noexcept
{
    ErasePoints(buses[command.slot].fades, command.beginClock, command.endClock);
}

void AudioMixer::State::OrderBuses() noexcept
{
    busOrder.Clear();
    for (std::uint32_t slot = 1; slot < buses.size(); ++slot)
    {
        if (buses[slot].active)
            busOrder.PushBack(slot);
    }
    std::ranges::sort(busOrder.Items(), std::ranges::greater{}, [this](const std::uint32_t slot) { return buses[slot].depth; });
}

void AudioMixer::State::EndVoice(RenderVoice& voice) noexcept
{
    voice.active = false;
    --activeVoices;
    // The last touch of the voice's source: the program's thread may let go of it once it reads this.
    const auto slot = static_cast<std::size_t>(&voice - voices.data());
    endedGenerations[slot].store(voice.generation, std::memory_order_release);
}

float* AudioMixer::State::Buffer(const std::uint32_t bus) noexcept
{
    return busBuffers.data() + static_cast<std::size_t>(bus) * ChunkFrames * AudioOutputChannels;
}

double AudioMixer::State::StepOf(const RenderVoice& voice) const noexcept
{
    // A source at the mixer's rate with every pitch at 1 gives exactly 1: its frames are copied, not interpolated.
    const double pitch = static_cast<double>(voice.pitch) * static_cast<double>(buses[voice.bus].chainPitch);
    return std::clamp(static_cast<double>(voice.rate) * pitch / sampleRate, SlowestStep, FastestStep);
}

// Device time passed with nothing played. Every voice moves on by what it would have played of it: all of it for a
// voice that was sounding, from its start clock on for a voice whose start clock lies inside it, and nothing for a
// voice that starts at once (it starts after the gap, from its start frame). The mix comes back over
// MixerSkipFadeFrames.
void AudioMixer::State::Skip(const std::uint64_t frames) noexcept
{
    for (RenderVoice& voice : voices)
    {
        if (voice.active)
            SkipVoice(voice, frames);
    }
    for (RenderBus& bus : buses)
        bus.gain.Settle();
    clock += frames;
    skipFadeRemaining = MixerSkipFadeFrames;
    skips.fetch_add(1, std::memory_order_relaxed);
    skippedFrames.fetch_add(frames, std::memory_order_relaxed);
}

void AudioMixer::State::SkipVoice(RenderVoice& voice, const std::uint64_t frames) noexcept
{
    voice.gain.Settle();
    if (voice.IsStoppedOut())
    {
        EndVoice(voice);
        return;
    }
    if (voice.paused)
        return;
    const std::uint64_t gapEnd = clock + frames;
    // A voice that begins with this block (it has not sounded, or a resume of this block woke it) and whose start
    // clock is not ahead begins at once: after the gap. With a start clock inside the gap it is as far in as that
    // clock says.
    const bool beginsNow = !voice.sounded || voice.resumedClock == clock;
    const bool startsAtOnce = beginsNow && voice.startClock.value_or(clock) <= clock;
    const std::uint64_t from = startsAtOnce ? gapEnd : std::max(clock, voice.startClock.value_or(clock));
    const std::uint64_t until = std::min(gapEnd, voice.endClock.value_or(gapEnd));
    if (until > from)
    {
        const double moved = voice.fraction + static_cast<double>(until - from) * StepOf(voice);
        const double whole = std::floor(moved);
        voice.frame += static_cast<std::uint64_t>(whole);
        voice.fraction = moved - whole;
        voice.sounded = true;
    }
    const bool pastEnd = voice.endClock && *voice.endClock <= gapEnd;
    if (pastEnd || voice.frame >= voice.frames)
        EndVoice(voice);
}

void AudioMixer::State::MixChunk(float* const out, const std::uint32_t frames) noexcept
{
    const std::size_t samples = static_cast<std::size_t>(frames) * AudioOutputChannels;
    if (sampleRate <= 0)
    {
        std::fill_n(out, samples, 0.0F);
        return;
    }
    std::fill_n(Buffer(0), samples, 0.0F);
    buses[0].chainPitch = 1.0F;
    // Shallowest first: a bus's pitch needs its parent's.
    const std::span<const std::uint32_t> order = busOrder.Items();
    for (std::size_t index = order.size(); index-- > 0;)
    {
        RenderBus& bus = buses[order[index]];
        bus.chainPitch = bus.pitch * buses[bus.parent].chainPitch;
        std::fill_n(Buffer(order[index]), samples, 0.0F);
    }
    if (activeVoices != 0)
    {
        for (RenderVoice& voice : voices)
        {
            if (voice.active)
                MixVoice(voice, frames);
        }
    }
    for (const std::uint32_t slot : order)
        MixBus(slot, Buffer(buses[slot].parent), frames);
    std::fill_n(out, samples, 0.0F);
    MixBus(0, out, frames);
    for (std::uint32_t frame = 0; skipFadeRemaining != 0 && frame < frames; ++frame)
    {
        const float gain = 1.0F - static_cast<float>(skipFadeRemaining) / MixerSkipFadeFrames;
        out[frame * 2] *= gain;
        out[frame * 2 + 1] *= gain;
        --skipFadeRemaining;
    }
    clock += frames;
}

// Adds what the voice plays during this chunk to its bus, and ends it when its source, its end clock or a stop says so.
void AudioMixer::State::MixVoice(RenderVoice& voice, const std::uint32_t frames) noexcept
{
    if (voice.IsStoppedOut())
    {
        EndVoice(voice);
        return;
    }
    if (voice.IsHeld())
        return;
    std::uint32_t begin = 0, end = frames;
    if (voice.startClock && *voice.startClock > clock)
        begin = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, *voice.startClock - clock));
    const bool endsHere = voice.endClock && *voice.endClock <= clock + frames;
    if (endsHere)
        end = *voice.endClock > clock ? static_cast<std::uint32_t>(*voice.endClock - clock) : 0;
    bool sourceEnded = false;
    if (end > begin)
        sourceEnded = Produce(voice, Buffer(voice.bus) + static_cast<std::size_t>(begin) * AudioOutputChannels, end - begin);
    // A source that ends while a pause fades out is not over: the resume returns to the place of the pause.
    if (sourceEnded && voice.paused && voice.pausedFrame)
    {
        voice.gain.Aim(0.0F, true);
        sourceEnded = false;
    }
    if (sourceEnded || endsHere || voice.IsStoppedOut())
        EndVoice(voice);
}

// Mixes up to `frames` frames of the voice into `target`, and says whether its source ended. A voice that fades out
// for a pause or a stop gives frames until it is silent and keeps its place from there.
bool AudioMixer::State::Produce(RenderVoice& voice, float* const target, const std::uint32_t frames) noexcept
{
    const double step = StepOf(voice);
    const bool plain = step == 1.0 && voice.fraction == 0.0;
    std::uint32_t done = 0;
    bool sourceEnded = false;
    while (done < frames && !sourceEnded)
    {
        if (voice.IsHeld() || voice.IsStoppedOut())
            break;
        const std::uint32_t asked = voice.IsFadingOut() ? std::min(frames - done, voice.gain.remaining) : frames - done;
        const std::uint32_t got = plain ? ReadPlain(voice, asked) : ReadResampled(voice, step, asked);
        float* const mixed = target + static_cast<std::size_t>(done) * AudioOutputChannels;
        for (std::uint32_t frame = 0; frame < got; ++frame)
        {
            const float gain = voice.gain.Next();
            mixed[frame * 2] += voiceStereo[frame * 2] * gain;
            mixed[frame * 2 + 1] += voiceStereo[frame * 2 + 1] * gain;
        }
        done += got;
        voice.sounded = voice.sounded || got != 0;
        sourceEnded = voice.frame >= voice.frames;
    }
    return sourceEnded;
}

// Gives the next frames of a voice read frame by frame into voiceStereo, as many as asked for unless the source ends.
std::uint32_t AudioMixer::State::ReadPlain(RenderVoice& voice, const std::uint32_t frames) noexcept
{
    if (voice.frame >= voice.frames)
        return 0;
    const std::uint64_t left = voice.frames - voice.frame;
    const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(frames, left));
    const float* const read = Window(voice, static_cast<std::int64_t>(voice.frame), count);
    FoldToStereo(read, count, voice.channels, voiceStereo.data());
    voice.frame += count;
    return count;
}

// As ReadPlain, for a voice read between its frames: at most as many frames as the scratch holds the source for.
std::uint32_t AudioMixer::State::ReadResampled(RenderVoice& voice, const double step, const std::uint32_t frames) noexcept
{
    if (voice.frame >= voice.frames)
        return 0;
    const std::uint32_t wing = MixerResampleKernel::WingFrames(step);
    const std::size_t room = ScratchSamples / voice.channels;
    // Frames of the source one run may span, without the kernel's reach on both sides and one frame of rounding.
    const double span = static_cast<double>(room - 2 * static_cast<std::size_t>(wing) - 2);
    const auto fitting = static_cast<std::uint32_t>(std::max(1.0, std::floor(span / step)));
    // Output frames before the place passes the source's end.
    const double left = static_cast<double>(voice.frames - voice.frame) - voice.fraction;
    const auto lasting = static_cast<std::uint32_t>(std::min<double>(frames, std::ceil(left / step)));
    const std::uint32_t count = std::min(lasting, fitting);
    if (count == 0)
        return 0;
    const double reach = voice.fraction + static_cast<double>(count - 1) * step;
    const std::int64_t first = static_cast<std::int64_t>(voice.frame) - (static_cast<std::int64_t>(wing) - 1);
    // One frame more than the last centre needs: adding the step frame by frame may round a hair past `reach`.
    const std::size_t windowFrames = static_cast<std::size_t>(std::floor(reach)) + 2 * static_cast<std::size_t>(wing) + 1;
    const float* const window = Window(voice, first, windowFrames);
    std::uint64_t frame = voice.frame;
    double fraction = voice.fraction;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        const std::size_t centre = static_cast<std::size_t>(static_cast<std::int64_t>(frame) - first);
        kernel.Interpolate(window + centre * voice.channels, voice.channels, fraction, step,
                           voiceFrames.data() + static_cast<std::size_t>(index) * voice.channels);
        fraction += step;
        const double whole = std::floor(fraction);
        frame += static_cast<std::uint64_t>(whole);
        fraction -= whole;
    }
    voice.frame = frame;
    voice.fraction = fraction;
    FoldToStereo(voiceFrames.data(), count, voice.channels, voiceStereo.data());
    return count;
}

// The source's frames from `first` on, interleaved; frames before the source's start, after its end, or not loaded
// yet are silence. A view of the source's memory when all of them are there, else of the scratch.
const float* AudioMixer::State::Window(RenderVoice& voice, const std::int64_t first, const std::size_t frames) noexcept
{
    const std::int64_t begin = std::max<std::int64_t>(first, 0);
    const std::int64_t end = std::min(first + static_cast<std::int64_t>(frames), static_cast<std::int64_t>(voice.frames));
    const std::size_t inside = end > begin ? static_cast<std::size_t>(end - begin) : 0;
    const std::size_t lead = static_cast<std::size_t>(begin - first);
    const std::span<float> room{scratch.data() + lead * voice.channels, inside * voice.channels};
    std::span<const float> read;
    if (inside != 0)
        read = voice.source->Read(static_cast<std::uint64_t>(begin), inside, room);
    if (inside == frames && read.size() == room.size())
        return read.data();
    if (read.data() != room.data())
        std::copy(read.begin(), read.end(), room.begin());
    // Silence before the source, after what was read, and after the source.
    std::fill_n(scratch.data(), lead * voice.channels, 0.0F);
    std::fill(scratch.data() + lead * voice.channels + read.size(), scratch.data() + frames * voice.channels, 0.0F);
    const std::size_t missing = inside - read.size() / voice.channels;
    if (missing != 0)
        missingSourceFrames.fetch_add(missing, std::memory_order_relaxed);
    return scratch.data();
}

// Adds what a bus gives to `into`: its parent's frames, or the block for the master bus.
void AudioMixer::State::MixBus(const std::uint32_t slot, float* const into, const std::uint32_t frames) noexcept
{
    if (!effects.Has(slot))
    {
        AddShaped(buses[slot], Buffer(slot), into, frames);
        return;
    }
    const std::size_t samples = static_cast<std::size_t>(frames) * AudioOutputChannels;
    float* const shaped = effectFrames.data();
    std::fill_n(shaped, samples, 0.0F);
    AddShaped(buses[slot], Buffer(slot), shaped, frames);
    effects.Run(slot, shaped, frames);
    for (std::size_t sample = 0; sample < samples; ++sample)
        into[sample] += shaped[sample];
}

// Adds a bus's frames to `into` with its volume, its mute and its fade envelope, then lets go of the points that
// passed.
void AudioMixer::State::AddShaped(RenderBus& bus, const float* const from, float* const into, const std::uint32_t frames) noexcept
{
    const bool steady = bus.gain.remaining == 0 && bus.fades.empty();
    if (steady && bus.gain.level == 0.0F)
        return;
    for (std::uint32_t frame = 0; frame < frames; ++frame)
    {
        const float envelope = bus.fades.empty() ? 1.0F : EnvelopeAt(bus.fades.Items(), clock + frame);
        const float gain = bus.gain.Next() * envelope;
        into[frame * 2] += from[frame * 2] * gain;
        into[frame * 2 + 1] += from[frame * 2 + 1] * gain;
    }
    DropPassedPoints(bus.fades, clock + frames);
}

} // namespace PhantomAudio
