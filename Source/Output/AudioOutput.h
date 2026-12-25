#pragma once

// Audio feature: the one boundary between what mixes the sound and what plays it. An output opens a device (or none),
// says what it opened, and then asks its source for the next frames; the source is the mixer.

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>


namespace PhantomAudio
{
enum class AudioOutputBackend
{
    Automatic,
    Wasapi,
    Asio,
    NoSound,
    // Mixes into nothing but AudioConfig::mixObserver, in stereo and only when told: each AudioSystem::Update mixes
    // one block (dspBufferLength) on the calling thread, as fast as it is called. Its clock snapshots count mixed sound
    // instead of real time, so whatever schedules by them runs at that pace. For an AudioSystem of its own beside the
    // one that is heard, such as the sound of a video file.
    Offline,
};

struct AudioDeviceInfo
{
    AudioOutputBackend backend{AudioOutputBackend::Automatic};
    // The device's place in the output's driver list (OutputDrivers fills every entry).
    int driverIndex{};
    std::string name;
    int sampleRate{};
    int speakerChannels{};
};

// The source always gives interleaved stereo float frames at the stream's sample rate. The output fits them to what
// the device takes (its channel layout and sample format).
inline constexpr std::uint32_t AudioOutputChannels = 2;

// One block an output asks its source for. The output fills in everything but the samples.
struct AudioOutputBlock
{
    // Frames to fill: frames * AudioOutputChannels samples. The source writes all of them.
    std::span<float> samples;
    std::uint32_t frames{};
    // Frames of device time that passed with nothing of this stream to play since the block before: the device ran
    // out because the process or the output's thread stood still. The source moves its timeline on by them before it
    // fills this block, so what it mixes next is heard where its clock says and not that much later. 0 on an output
    // that plays to no device clock (Offline), and 0 on the first block after Start: an output counts between its
    // own blocks only. The time between two streams (one stopped or lost, the next started, on this output or
    // another) is counted by whoever keeps the timeline across them, from the blocks' QPC times and latencies
    // (AudioStreamHandover).
    std::uint64_t skippedFrames{};
    // QPC time at which the output asked for this block.
    std::int64_t performanceCounterTicks{};
    // Frames between asking for this block and the speaker playing its first frame, as the device says now: what its
    // buffer holds ahead of the block and its own delay. An output that paces itself without a device (NoSound) gives
    // what its buffer holds; Offline gives 0.
    std::uint32_t latencyFrames{};
};

// What an output plays. Render runs on the output's thread (Offline: inside IAudioOutput::Update, on the Client
// thread): it must not lock, allocate or wait, and it must fill the block.
class IAudioOutputSource
{
public:
    virtual ~IAudioOutputSource() = default;
    virtual void Render(const AudioOutputBlock& block) noexcept = 0;
};

struct AudioOutputRequest
{
    // Empty asks for the output's default device.
    std::optional<int> deviceIndex;
    // Empty asks for the device's own rate (an output without a device has its own default). A rate given is the
    // rate of the stream that opens, or the open fails with the reason: an output whose device runs at another rate
    // converts by itself (WASAPI shared: the system's converter). A timeline that is playing asks for its own rate
    // when the device changes, so its voices and its clock go on.
    std::optional<int> sampleRate;
    // Frames of one block; 0 asks for the output's own period. An output may open with another length.
    std::uint32_t blockFrames{};
};

// What an output opened: the stream's format and timing, which the mixer takes as they are.
struct AudioOutputStream
{
    int sampleRate{};
    // The most frames one Render is asked for.
    std::uint32_t blockFrames{};
    // Frames the device keeps ahead of the speaker, which is how long a standstill it bridges; 0 without a device.
    std::uint32_t bufferFrames{};
    // Empty when the output has no device in use.
    std::optional<int> deviceIndex;
    // The stream asks for blocks at the pace of a clock, a device's or the system's. False when it is mixed only as
    // fast as Update is called (Offline): no time passes between its blocks and another stream's.
    bool realTime{true};
};

// What an output noticed since the last Update.
struct AudioOutputChanges
{
    // The list Devices gives is no longer the one it gave before.
    bool devicesChanged{};
    // Why the stream ended by itself (its device was removed or taken away); empty while it runs. The owner closes
    // the output and opens it again.
    std::optional<std::string> lost;
};

// One way of playing the mixed sound: WASAPI shared or exclusive, ASIO, a clock without a device, or nothing but
// the block AudioSystem::Update asks for. Open, Start, Update, Stop and Close are called on the Client thread.
class IAudioOutput
{
public:
    virtual ~IAudioOutput() = default;

    [[nodiscard]] virtual AudioOutputBackend Kind() const noexcept = 0;
    // The devices this output can open now; empty for an output without devices. The reason instead when they
    // cannot be listed.
    [[nodiscard]] virtual std::variant<std::vector<AudioDeviceInfo>, std::string> Devices() = 0;
    // Opens the stream without playing yet, and says what was opened; the reason instead when it does not open.
    // An open output is closed first.
    [[nodiscard]] virtual std::variant<AudioOutputStream, std::string> Open(const AudioOutputRequest& request) = 0;
    // Starts asking `source` for blocks of the opened stream. The source outlives the stream: it is borrowed until
    // Stop or Close returns.
    [[nodiscard]] virtual std::optional<std::string> Start(IAudioOutputSource& source) = 0;
    // Once per AudioSystem::Update. Offline renders its one block here; an output with a device reports what
    // changed.
    [[nodiscard]] virtual AudioOutputChanges Update() = 0;
    // Stops asking. No Render runs once it returns; the stream stays open and Start plays it again.
    virtual void Stop() noexcept = 0;
    // Stop, then lets go of the device.
    virtual void Close() noexcept = 0;
};

// The outputs without a device. Offline mixes one block (the request's blockFrames, or 256) per Update on the calling
// thread and never skips. NoSound mixes on its own thread at the pace of the system clock, as a device would ask it
// to: when that thread stands still for longer than its buffer, the frames in between are skipped.
[[nodiscard]] std::unique_ptr<IAudioOutput> CreateOfflineAudioOutput();
[[nodiscard]] std::unique_ptr<IAudioOutput> CreateNoSoundAudioOutput();

} // namespace PhantomAudio
