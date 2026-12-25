#pragma once

// Audio feature: the mixer. It knows no device: an output asks it for blocks (IAudioOutputSource), so it is tested
// sample by sample without one.
//
// Two threads use it. The Client thread calls everything but Render; each call that changes something sends a command
// through a queue of fixed size. The output's thread calls Render, which takes the commands at the start of the block
// and mixes: it never locks, allocates or waits. Everything Render will ever need is allocated by the constructor.

#include "Output/AudioOutput.h"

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

// A voice or a bus of one AudioMixer. A slot is used again for another voice or bus; the generation tells them apart,
// so an id that outlived its voice names nothing.
struct MixerVoiceId
{
    std::uint32_t slot{};
    std::uint32_t generation{};
    friend bool operator==(const MixerVoiceId&, const MixerVoiceId&) = default;
};
// A default id is the master bus, which every other bus and voice ends in.
struct MixerBusId
{
    std::uint32_t slot{};
    std::uint32_t generation{};
    friend bool operator==(const MixerBusId&, const MixerBusId&) = default;
};

struct AudioMixerLimits
{
    // Voices that exist at once: sounding, paused or waiting for their start clock.
    std::uint32_t voices{256};
    // Buses besides the master.
    std::uint32_t buses{64};
    // Commands the Client thread may send between two blocks.
    std::uint32_t commands{4096};
    // Fade points one bus holds.
    std::uint32_t fadePoints{64};
};

struct MixerVoiceStart
{
    // Borrowed until the voice has ended and Collect has seen it (IsVoiceLive is false for its id, or for the id its
    // last restart gave): the mixer's thread reads it until then. Never null.
    IMixerSource* source{}; // style-allow(raw-pointer-member): read by the mixer's thread, which takes no borrow lock
    MixerBusId bus;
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

// What the mixer counted since it was made, for the engine record and tests.
struct AudioMixerCounters
{
    // Blocks that came with skipped frames, and those frames.
    std::uint64_t skips{};
    std::uint64_t skippedFrames{};
    // Frames a source did not have when a voice needed them (played as silence).
    std::uint64_t missingSourceFrames{};
};

// Frames a volume change, a pause, a resume, a stop and a mute take, so none of them clicks; a bus fade point asked
// for with a ramp arrives over the same length.
inline constexpr std::uint32_t MixerRampFrames = 64;
// Frames the whole mix takes to come back after skipped frames.
inline constexpr std::uint32_t MixerSkipFadeFrames = 256;

class AudioMixer final : public IAudioOutputSource
{
public:
    // Allocates everything the mixer will use.
    explicit AudioMixer(const AudioMixerLimits& limits);
    ~AudioMixer() override;
    AudioMixer(const AudioMixer&) = delete;
    AudioMixer& operator=(const AudioMixer&) = delete;

    // ---- Client thread ----

    // The rate of the blocks to come: the stream's rate, which is the mixer's rate. Call it while no output renders
    // (before IAudioOutput::Start, or after Stop). The clock starts at 0 again, every voice ends and every fade point
    // goes; buses stay as they are set.
    void Configure(int sampleRate);
    [[nodiscard]] int SampleRate() const noexcept;

    // Each change below takes effect at the start of the next block. A change that does not fit in the command queue
    // is refused with that reason and nothing changes; stopping a voice and destroying a bus are never refused for
    // that (Collect sends them later).
    //
    // When that block comes with skipped frames (AudioOutputBlock::skippedFrames), a change that names a clock is
    // still by its clock: a voice whose start clock lies in the skipped frames is as far in as the clock says. A
    // start or a resume without a clock begins after them, and a paused voice does not move, so skipped frames move
    // only the voices that were sounding before the block. Whoever must agree with the clock (a chart) gives a start
    // clock.

    // The reason instead when every voice is in use, the bus is gone or a value is out of range.
    [[nodiscard]] std::variant<MixerVoiceId, std::string> StartVoice(const MixerVoiceStart& start);
    // The voice from another place of its source, with the start's bus, volume, pitch, pause and clocks: the sound
    // it gave is cut and the new one takes its slot. Gives the id the voice has from now on; the old id is no longer
    // live. An accepted restart always sounds, also when the voice was ending by itself at that moment. The reason
    // instead when the voice has ended and Collect has seen it (start a new one), or `start.source` is not the
    // source the voice reads.
    [[nodiscard]] std::variant<MixerVoiceId, std::string> RestartVoice(MixerVoiceId voice, const MixerVoiceStart& start);
    // Ends the voice over MixerRampFrames. A voice that has ended already is not an error.
    void StopVoice(MixerVoiceId voice);
    // A paused voice waits; its clocks are not moved. It fades out over MixerRampFrames, and a resume fades in from the
    // place the pause found it at, so the frames given during the fade-out come again and a pause costs no time.
    [[nodiscard]] std::optional<std::string> SetVoicePaused(MixerVoiceId voice, bool paused);
    [[nodiscard]] std::optional<std::string> SetVoiceVolume(MixerVoiceId voice, float volume);
    [[nodiscard]] std::optional<std::string> SetVoicePitch(MixerVoiceId voice, float pitch);
    // The voice is silent and keeps its place until startClock; an empty end plays to the end of the source.
    [[nodiscard]] std::optional<std::string> SetVoiceDelay(
        MixerVoiceId voice, std::uint64_t startClock, std::optional<std::uint64_t> endClock);
    // Started and not yet seen ended by Collect: sounding, paused, or waiting for its start clock. An id a restart
    // replaced is not live.
    [[nodiscard]] bool IsVoiceLive(MixerVoiceId voice) const noexcept;
    [[nodiscard]] std::size_t LiveVoices() const noexcept;

    // A bus under `parent`; the reason instead when every bus is in use or the parent is gone.
    [[nodiscard]] std::variant<MixerBusId, std::string> CreateBus(MixerBusId parent);
    // Its voices and child buses go on under the master bus.
    void DestroyBus(MixerBusId bus);
    [[nodiscard]] std::optional<std::string> SetBusVolume(MixerBusId bus, float volume);
    // Multiplies the pitch of every voice in the bus and in the buses under it.
    [[nodiscard]] std::optional<std::string> SetBusPitch(MixerBusId bus, float pitch);
    [[nodiscard]] std::optional<std::string> SetBusMuted(MixerBusId bus, bool muted);
    // A point of the bus's volume envelope, which multiplies its volume: 1 before the first point, the last point's
    // volume after it, a straight line between two points. With `ramp` the envelope's value MixerRampFrames before
    // `clock` is kept as a point too, so the volume arrives at `clock` over that length instead of from the point
    // before.
    [[nodiscard]] std::optional<std::string> AddBusFadePoint(
        MixerBusId bus, std::uint64_t clock, float volume, bool ramp);
    // Removes the points with beginClock <= clock < endClock.
    [[nodiscard]] std::optional<std::string> ClearBusFadePoints(
        MixerBusId bus, std::uint64_t beginClock, std::uint64_t endClock);
    [[nodiscard]] bool IsBusLive(MixerBusId bus) const noexcept;

    // Takes what the mixer's thread reported since the last call (voices that ended, buses that went) and sends the
    // stops that did not fit before. Call it once per update; StartVoice and CreateBus call it when they find no
    // free slot.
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
