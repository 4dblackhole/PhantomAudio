#pragma once

// Audio feature: the mixer. It knows no device: an output asks it for blocks (IAudioOutputSource), so it is tested
// sample by sample without one.
//
// Two threads use it. The program's thread calls everything but Render; each call that changes something sends a command
// through a queue of fixed size. The output's thread calls Render, which takes the commands at the start of the block
// and mixes: it never locks, allocates or waits. Everything Render will ever need is allocated by the constructor.

#include "Mixer/GainRamp.h"
#include "Output/AudioOutput.h"
#include "PhantomAudio.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>


namespace PhantomAudio
{
// What a mixer voice plays: PCM frames by position. Channels, SampleRate and Frames never change. Read runs on the
// mixer's thread, so it must not lock, allocate or wait.
class IMixerSource
{
public:
    // The most channels a source may have.
    static constexpr std::uint32_t MaxChannels = 32;

    virtual ~IMixerSource() = default;
    [[nodiscard]] virtual std::uint32_t Channels() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t SampleRate() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t Frames() const noexcept = 0;
    // Interleaved samples of up to `frames` frames from `frame` on, all inside the source: a view of the source's own
    // memory, or of `scratch` (room for frames * Channels() samples) once copied there. Fewer frames than asked for
    // are not loaded yet: the voice plays silence in their place and goes on in time.
    [[nodiscard]] virtual std::span<const float> Read(
        std::uint64_t frame, std::size_t frames, std::span<float> scratch) noexcept = 0;
};

struct MixerVoiceStart
{
    // Borrowed until the voice has ended and Collect has seen it (IsVoiceLive is false for its id, or for the id its
    // last restart gave): the mixer's thread reads it until then. Never null.
    IMixerSource* source{}; // style-allow(raw-pointer-member): read by the mixer's thread, which takes no borrow lock
    BusId bus;
    float volume{1.0F};
    // Speed and pitch together; above 0. The buses' pitch multiplies it.
    float pitch{1.0F};
    bool paused{};
    // Empty starts with the next block. A clock already past starts with the next block too, from startFrame.
    std::optional<std::uint64_t> startClock;
    // Empty plays to the end of the source. The frame at this clock is the first one not played.
    std::optional<std::uint64_t> endClock;
    // The source frame the voice starts at; inside the source.
    std::uint64_t startFrame{};
};

// What the mixer counted since it was made, for tests.
struct AudioMixerCounters
{
    // Blocks that came with skipped frames, and those frames.
    std::uint64_t skips{};
    std::uint64_t skippedFrames{};
    // Frames a source did not have when a voice needed them (played as silence).
    std::uint64_t missingSourceFrames{};
};

// Frames the whole mix takes to come back after skipped frames.
inline constexpr std::uint32_t MixerSkipFadeFrames = 256;

class AudioMixer final : public IAudioOutputSource
{
public:
    // Allocates everything the mixer will use.
    explicit AudioMixer(const Limits& limits);
    ~AudioMixer() override;
    AudioMixer(const AudioMixer&) = delete;
    AudioMixer& operator=(const AudioMixer&) = delete;

    // ---- The program's thread ----

    // The rate of the blocks to come: the stream's rate, which is the mixer's rate. Call it while no output renders
    // (before IAudioOutput::Start, or after Stop). The clock starts at 0 again, every voice ends and every fade point
    // goes; buses and effects stay as they are set, and the effects forget what they heard.
    void Configure(int sampleRate);
    [[nodiscard]] int SampleRate() const noexcept;

    // Each change below takes effect at the start of the next block. A change that does not fit in the command queue
    // is refused with that reason and nothing changes; stopping a voice, destroying a bus and removing an effect are
    // never refused for that (Collect sends them later).
    //
    // When that block comes with skipped frames (AudioOutputBlock::skippedFrames), a change that names a clock is
    // still by its clock: a voice whose start clock lies in the skipped frames is as far in as the clock says. A
    // start or a resume without a clock begins after them, and a paused voice does not move, so skipped frames move
    // only the voices that were sounding before the block. Whoever must agree with the clock (a chart) gives a start
    // clock.

    // The reason instead when every voice is in use, the bus is gone or a value is out of range.
    [[nodiscard]] std::variant<VoiceId, std::string> StartVoice(const MixerVoiceStart& start);
    // The voice from another place of its source, with the start's bus, volume, pitch, pause and clocks: the sound
    // it gave is cut and the new one takes its slot. Gives the id the voice has from now on; the old id is no longer
    // live. An accepted restart always sounds, also when the voice was ending by itself at that moment. The reason
    // instead when the voice has ended and Collect has seen it (start a new one), or `start.source` is not the
    // source the voice reads.
    [[nodiscard]] std::variant<VoiceId, std::string> RestartVoice(VoiceId voice, const MixerVoiceStart& start);
    // Ends the voice over MixerRampFrames. A voice that has ended already is not an error.
    void StopVoice(VoiceId voice);
    // A paused voice waits; its clocks are not moved. It fades out over MixerRampFrames, and a resume fades in from the
    // place the pause found it at, so the frames given during the fade-out come again and a pause costs no time.
    [[nodiscard]] std::optional<std::string> SetVoicePaused(VoiceId voice, bool paused);
    [[nodiscard]] std::optional<std::string> SetVoiceVolume(VoiceId voice, float volume);
    [[nodiscard]] std::optional<std::string> SetVoicePitch(VoiceId voice, float pitch);
    // The voice is silent and keeps its place until startClock; an empty end plays to the end of the source.
    [[nodiscard]] std::optional<std::string> SetVoiceDelay(
        VoiceId voice, std::uint64_t startClock, std::optional<std::uint64_t> endClock);
    // Started and not yet seen ended by Collect: sounding, paused, or waiting for its start clock. An id a restart
    // replaced is not live.
    [[nodiscard]] bool IsVoiceLive(VoiceId voice) const noexcept;
    [[nodiscard]] std::size_t LiveVoices() const noexcept;

    // A bus under `parent`; the reason instead when every bus is in use or the parent is gone.
    [[nodiscard]] std::variant<BusId, std::string> CreateBus(BusId parent);
    // Its voices and child buses go on under the master bus; its effects end with it.
    void DestroyBus(BusId bus);
    [[nodiscard]] std::optional<std::string> SetBusVolume(BusId bus, float volume);
    // Multiplies the pitch of every voice in the bus and in the buses under it.
    [[nodiscard]] std::optional<std::string> SetBusPitch(BusId bus, float pitch);
    [[nodiscard]] std::optional<std::string> SetBusMuted(BusId bus, bool muted);
    // A point of the bus's volume envelope, which multiplies its volume: 1 before the first point, the last point's
    // volume after it, a straight line between two points. With `ramp` the envelope's value MixerRampFrames before
    // `clock` is kept as a point too, so the volume arrives at `clock` over that length instead of from the point
    // before.
    [[nodiscard]] std::optional<std::string> AddBusFadePoint(
        BusId bus, std::uint64_t clock, float volume, bool ramp);
    // Removes the points with beginClock <= clock < endClock.
    [[nodiscard]] std::optional<std::string> ClearBusFadePoints(
        BusId bus, std::uint64_t beginClock, std::uint64_t endClock);
    [[nodiscard]] bool IsBusLive(BusId bus) const noexcept;

    // An effect on all the bus plays, after its volume, mute and fade points and behind the effects it has already.
    // It starts with its parameter at the value where nothing is heard of it. The reason instead when every effect is
    // in use, the bus is gone or there is no such kind.
    [[nodiscard]] std::variant<EffectId, std::string> AddEffect(BusId bus, EffectKind kind);
    // The sound goes back to what it is without the effect over MixerRampFrames.
    void RemoveEffect(EffectId effect);
    // Out of the sound, or back into it with nothing left of what it heard before, over MixerRampFrames.
    [[nodiscard]] std::optional<std::string> SetEffectBypassed(EffectId effect, bool bypassed);
    // Over MixerRampFrames; at once while nothing of the effect is heard. A value outside the parameter's range is
    // taken as the nearest end of it.
    [[nodiscard]] std::optional<std::string> SetEffectParameter(EffectId effect, EffectParameter parameter, float value);
    // Added, not removed, and its bus is there.
    [[nodiscard]] bool IsEffectLive(EffectId effect) const noexcept;

    // Takes what the mixer's thread reported since the last call (voices that ended, buses and effects that went) and
    // sends the stops that did not fit before. Call it once per update; StartVoice, CreateBus and AddEffect call it
    // when they find no free slot.
    void Collect();

    // ---- Any thread ----

    // The clock after the last block: the frames of device time since Configure, mixed or skipped.
    [[nodiscard]] std::uint64_t Clock() const noexcept;
    [[nodiscard]] AudioMixerCounters Counters() const noexcept;

    // ---- Output thread ----

    void Render(const AudioOutputBlock& block) noexcept override;

private:
    struct State;
    // The command queues and every voice, bus and buffer, behind a pointer so that this header shows none of them.
    std::unique_ptr<State> state_;
};

} // namespace PhantomAudio
