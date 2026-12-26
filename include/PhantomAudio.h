#pragma once

// PhantomAudio: an audio engine for Windows, as a static library. This header is all of it that a program sees.
//
// Only numbers, plain structs and function pointers cross from the program to the library and back, so the two may be
// compiled with different options. Nothing here needs Windows.h or another header of the program's.

#include <cstdint>

namespace PhantomAudio
{
// Receives a broken contract: a call that only a bug in the calling program makes. `report` says which precondition
// broke and where, and lives only during the call. The function may end the process its own way (a crash dump); when it
// returns, the library calls std::terminate. It must not throw and should not allocate: the program may be in a bad
// state. Any thread can call it.
using FailureHandler = void (*)(const char* report) noexcept;

// Sets the function for the whole process, before the first other call to the library. Null, as at the start, writes
// the report to stderr and to the debugger.
void SetFailureHandler(FailureHandler handler) noexcept;

// ---- What a call answers -------------------------------------------------------------------------------------------

// An expected failure, as a value. `failure` is null when the call was done; otherwise it says why not, in text that
// lives until the next call on the same System.
struct Result
{
    const char* failure{}; // borrowed from the System
};

// The same for a call that makes something: `id` means nothing when `failure` is set.
template <class Id>
struct Made
{
    Id id{};
    const char* failure{}; // borrowed from the System
};

// ---- Ids -----------------------------------------------------------------------------------------------------------

// A key to something the System owns. A key whose thing is gone (a voice that ended, a released sound) is stale: a
// call with it does nothing and answers as for a voice that does not play. No live thing has generation 0.
struct SoundId
{
    std::uint32_t slot{};
    std::uint32_t generation{};
    friend bool operator==(const SoundId&, const SoundId&) = default;
};

struct VoiceId
{
    std::uint32_t slot{};
    std::uint32_t generation{};
    friend bool operator==(const VoiceId&, const VoiceId&) = default;
};

// The default value is the master bus, which every System has and which is never destroyed.
struct BusId
{
    std::uint32_t slot{};
    std::uint32_t generation{};
    friend bool operator==(const BusId&, const BusId&) = default;
};

struct EffectId
{
    std::uint32_t slot{};
    std::uint32_t generation{};
    friend bool operator==(const EffectId&, const EffectId&) = default;
};

// ---- Output and devices --------------------------------------------------------------------------------------------

enum class OutputKind : std::uint8_t
{
    // The best one there is: WASAPI, and NoSound while no device can play.
    Automatic,
    Wasapi,
    // Not there yet: asking for it is refused.
    Asio,
    // No device: a thread paces the clock by the system clock.
    NoSound,
    // No device and no thread: every Update renders the blocks asked for (MP4 export, tests).
    Offline,
    // WASAPI with the device held alone: nobody else is heard on it, and Windows' volume for this program does not
    // reach it. Asked for by name only; Automatic never chooses it. When the device cannot be held (its settings forbid
    // it, somebody else holds it, it takes no format at the rate) Wasapi plays in its place: Stream().kind tells.
    WasapiExclusive,
};

inline constexpr int NoDevice = -1;
// A sample rate left to the device.
inline constexpr int DeviceRate = 0;
// A block length that asks for the device's own: the block of its normal buffer.
inline constexpr std::uint32_t DeviceBlock = 0;

struct DeviceInfo
{
    OutputKind kind{OutputKind::Automatic};
    int index{};
    // UTF-8. Lives until the next Update or change of output of the System it came from.
    const char* name{};
    int sampleRate{};
    int channels{};
};

// The stream that plays now.
struct StreamInfo
{
    OutputKind kind{OutputKind::NoSound};
    // NoDevice on an output without devices.
    int device{NoDevice};
    int sampleRate{};
    // Frames the mixer renders at a time.
    std::uint32_t blockFrames{};
    // Frames between the mixer and the device's own buffer.
    std::uint32_t bufferFrames{};
    // False for Offline: its clock does not follow the system clock.
    bool realTime{true};
    // The block that DeviceBlock opens on this device at this rate.
    std::uint32_t deviceBlockFrames{};
    // The block lengths that open as they are asked for (Config::blockFrames, SetBlockFrames) on this device at this
    // rate: leastBlockFrames, then every blockStepFrames more, up to mostBlockFrames. A shorter one opens the least, one
    // between two of them the next one up, a longer one deviceBlockFrames. A device whose driver has no small buffer,
    // or whose rate is converted, takes its own block alone: least and most are deviceBlockFrames.
    std::uint32_t leastBlockFrames{};
    std::uint32_t mostBlockFrames{};
    std::uint32_t blockStepFrames{1};
};

// ---- The clock -----------------------------------------------------------------------------------------------------

// The clock counts the frames mixed since the System began, at the stream's rate. It does not start over when the
// device or the stream changes: clock value C is mixed at the same time on the system clock whichever stream plays it.
// To keep that, the clock skips the frames nobody mixed while a stream was opened or a device stood still, and stands
// still, playing silence, when a stream asks for frames before their time. How long the device takes to play them
// (OutputLatencyFrames) may change with the device, the buffer or while a stream plays; nothing makes up for that. A sound
// that starts at once and one that was scheduled by the clock are heard that much later alike, so they stay together.
//
// The clock starts at 0 again only when the mixer's rate changes, for a clock value counts frames at that rate:
// - SetSampleRate to another rate than the mixer's, also while voices are live;
// - a stream that opens while no voice is live (SetOutput, SetDevice, SetBlockFrames, a device that came or went) and
//   whose rate is another one. While a voice is live the new stream is asked for the mixer's rate instead.
// Every voice ends and every fade point goes with it; sounds, buses and effects stay as they are. ClockEpoch goes up.

// No time given, for a voice's start or end.
inline constexpr std::uint64_t NoClock = ~std::uint64_t{0};

// What the output's thread says of every block, after it mixed it.
struct BlockInfo
{
    // Interleaved, `frames` x `channels`; lives during the call.
    const float* samples{};
    std::uint32_t frames{};
    std::uint32_t channels{};
    // QueryPerformanceCounter when the output asked for the block.
    std::int64_t performanceCounterTicks{};
    // The clock after the block. On a device's stream the clock keeps the system clock's pace, not the device's:
    // now and then it moves by a frame more or less than `frames`.
    std::uint64_t clock{};
    // Whether the clock moved in this block. It does not while the timeline waits for a stream that is early.
    bool clockMoved{};
};

// Called on the output's thread: it must not lock, allocate or wait.
using BlockObserver = void (*)(void* context, const BlockInfo& block) noexcept;

// ---- Sounds --------------------------------------------------------------------------------------------------------

// Decoded PCM in the program's memory, which the System reads and never copies. The program keeps it unchanged until
// `release` is called, once, on the thread that calls the System: after ReleaseSound and after the last voice that
// played it ended, or when the System shuts down. A sound that CreateSound refused is not released: it stays the
// program's.
struct PcmMemory
{
    // Interleaved, `frames` x `channels`.
    const float* samples{};
    std::uint64_t frames{};
    std::uint32_t channels{};
    std::uint32_t sampleRate{};
    void (*release)(void* owner) noexcept {};
    void* owner{}; // the program's, handed to `release` untouched
};

// Whether something the program gives piece by piece can be played.
enum class Readiness : std::uint32_t
{
    Waiting,
    Ready,
    Failed,
};

// A long sound whose samples the program gives piece by piece, from a file it decodes for one. The library keeps about
// two seconds of it and asks for more on a thread of its own, one per stream: `prepare` and `read` are called there,
// one at a time, and may lock or wait. The mixer never waits for them: samples that are not there in time are silence,
// and the sound goes on in time.
//
// A stream has one voice: another Play ends the one before. The program is asked for frames of the stream only, never
// past its end.
struct PcmStream
{
    std::uint64_t frames{};
    std::uint32_t channels{};
    std::uint32_t sampleRate{};
    // The sound is at `frame` now, or is to start there; called again and again, mostly with frames a little further on.
    // Ready when enough is there for a start from it. Failed ends the stream: what plays goes on in silence.
    Readiness (*prepare)(void* owner, std::uint64_t frame) noexcept {};
    // Copies the samples from `frame` on that are there now, at most `frames` interleaved frames, and returns how many
    // frames. It is asked for places ahead of prepare's and a little behind it.
    std::uint32_t (*read)(void* owner, std::uint64_t frame, float* samples, std::uint32_t frames) noexcept {};
    // Called once, on the thread that calls the System, when the two above will not be called any more: in
    // ReleaseSound, or when the System shuts down. A stream that CreateStream refused stays the program's.
    void (*release)(void* owner) noexcept {};
    void* owner{}; // the program's, handed to the functions untouched
};

// ---- Voices --------------------------------------------------------------------------------------------------------

struct VoiceStart
{
    BusId bus;
    float volume{1.0F};
    // A factor on the sound's own rate.
    float pitch{1.0F};
    bool paused{};
    // The clock values at which the voice begins and ends to sound; NoClock: at once, and at the sound's end.
    std::uint64_t startClock{NoClock};
    std::uint64_t endClock{NoClock};
    // The sound's frame the voice starts from.
    std::uint64_t startFrame{};
};

// ---- Effects -------------------------------------------------------------------------------------------------------

// What an effect does to all that its bus plays, after the bus's volume, mute and fade points: a reverb rings on when
// its bus goes silent. An effect starts with its parameter at the value named last here, where nothing is heard of it.
enum class EffectKind : std::uint8_t
{
    // Takes away what lies above CutoffHz, 24 dB an octave. 22000.
    LowPass,
    // Takes away what lies below CutoffHz, 12 dB an octave. 10.
    HighPass,
    // Adds a room at WetDecibels; the sound itself stays as it is. SilentWetDecibels.
    Reverb,
};

enum class EffectParameter : std::uint8_t
{
    // LowPass, HighPass: 10 to 22000, and below half of the stream's rate.
    CutoffHz,
    // Reverb: SilentWetDecibels to 20. At 0 the room holds about as much energy as the sound.
    WetDecibels,
};

// The wet level at which nothing is left of a reverb.
inline constexpr float SilentWetDecibels = -80.0F;

// ---- The System ----------------------------------------------------------------------------------------------------

struct Limits
{
    std::uint32_t voices{256};
    std::uint32_t buses{64};
    // Changes the program can make between two blocks.
    std::uint32_t commands{4096};
    std::uint32_t fadePoints{64};
    std::uint32_t effects{64};
};

struct Config
{
    OutputKind output{OutputKind::Automatic};
    // NoDevice: the system's default device, followed when it changes.
    int device{NoDevice};
    int sampleRate{DeviceRate};
    // DeviceBlock: the device's own block. The stream tells what opened and which lengths the device takes.
    std::uint32_t blockFrames{256};
    bool correctsDrift{}; // System::SetCorrectsDrift
    Limits limits;
    BlockObserver observer{};
    void* observerContext{}; // the program's, handed to `observer` untouched
};

// Receives one line of what the System did by itself (a device that went away, a stream that changed, frames it
// skipped or waited). The text lives during the call.
using RecordSink = void (*)(void* context, const char* record);

// Owns everything: the output, the mixer, the sounds, voices, buses and effects. One thread makes it, calls it and ends it;
// only BlockObserver runs elsewhere. It does not move.
class System final
{
public:
    System();
    ~System();
    System(const System&) = delete;
    System& operator=(const System&) = delete;

    // Opens the output and starts it. A System that failed to start, or was shut down, can be started again.
    [[nodiscard]] Result Start(const Config& config);
    // Stops every voice, closes the output and releases every sound. The clock is gone with it.
    void Shutdown() noexcept;
    [[nodiscard]] bool Running() const noexcept;

    // Follows devices (the default one changing, a device going away or coming back), lets go of voices that ended
    // and, on Offline, renders. Called every frame.
    void Update();
    void TakeRecords(RecordSink sink, void* context);

    // -- Output and devices
    [[nodiscard]] OutputKind RequestedOutput() const noexcept;
    [[nodiscard]] StreamInfo Stream() const noexcept;
    [[nodiscard]] Result SetOutput(OutputKind kind);
    // Whether a device asked for with WasapiExclusive is held now; true after Start. False lets go of it while the
    // request stays: Wasapi plays on it meanwhile, so other programs are heard again (a game that is not in front).
    // True takes it again, and Wasapi goes on playing when it cannot be taken: Stream().kind tells. Each change opens
    // the device anew, which is a short gap in the sound. With another output asked for it is only remembered.
    [[nodiscard]] Result SetExclusiveHeld(bool held);
    [[nodiscard]] bool ExclusiveHeld() const noexcept;
    [[nodiscard]] int DeviceCount() const noexcept;
    [[nodiscard]] DeviceInfo Device(int index) const noexcept;
    // From then on the device is the chosen one and the default device is no longer followed. NoDevice lets go of the
    // choice: the system's default device plays and is followed again.
    [[nodiscard]] Result SetDevice(int index);
    // DeviceRate when none was asked for.
    [[nodiscard]] int RequestedSampleRate() const noexcept;
    // Starts the mixer anew at that rate unless it is the mixer's already: the clock is 0 again, every voice ends and
    // every fade point goes (see "The clock"). What leans on the clock is known to the program alone, so the program
    // chooses the moment.
    [[nodiscard]] Result SetSampleRate(int sampleRate);
    // Opens the stream again with that block (DeviceBlock: the device's own). Voices, buses and the clock go on; the
    // time the change took is skipped on the timeline. The block that played stays when the new one does not open.
    [[nodiscard]] Result SetBlockFrames(std::uint32_t blockFrames);

    // -- Clock
    [[nodiscard]] std::uint64_t Clock() const noexcept;
    // Frames from a block being mixed to its being heard, as the device said of the newest block (with the few
    // frames a device's stream is read ahead to keep the system clock's pace).
    [[nodiscard]] std::uint32_t OutputLatencyFrames() const noexcept;
    // What becomes of a device whose clock is further off the system's than the pace can match (a thousandth; usual
    // devices are off by a hundredth of that, and sound the same either way). False: the sound is left whole and parts
    // from the system clock by the rest. True: whenever it is half a millisecond off its time it is moved back there,
    // fading from the one place to the other over a few milliseconds. Holds from the next block, for every stream; what
    // the sound parted by before it is turned on is not made up for.
    void SetCorrectsDrift(bool corrects) noexcept;
    [[nodiscard]] bool CorrectsDrift() const noexcept;
    // Goes up whenever the clock's relation to the system clock began anew: a stream started, or the clock stood
    // still to wait. Whoever estimates the clock between blocks from BlockObserver's history forgets it then.
    [[nodiscard]] std::uint64_t ClockEpoch() const noexcept;

    // -- Sounds
    [[nodiscard]] Made<SoundId> CreateSound(const PcmMemory& pcm);
    [[nodiscard]] Made<SoundId> CreateStream(const PcmStream& stream);
    // Stops the sound's voices (they fade out over a few blocks) and lets go of it once they ended.
    void ReleaseSound(SoundId sound);

    // -- Voices
    // A refused Play or Restart changes nothing: what plays, or waits for its place in a stream, goes on.
    [[nodiscard]] Made<VoiceId> Play(SoundId sound, const VoiceStart& start);
    // Starts a live voice over, in place, on the same sound: the key changes. Refused for a voice that ended.
    [[nodiscard]] Made<VoiceId> Restart(VoiceId voice, const VoiceStart& start);
    void Stop(VoiceId voice);
    [[nodiscard]] Result SetPaused(VoiceId voice, bool paused);
    [[nodiscard]] Result SetVolume(VoiceId voice, float volume);
    [[nodiscard]] Result SetPitch(VoiceId voice, float pitch);
    [[nodiscard]] Result SetDelay(VoiceId voice, std::uint64_t startClock, std::uint64_t endClock);
    [[nodiscard]] bool IsPlaying(VoiceId voice) const noexcept;
    // Waiting from a Play or Restart of a stream until its samples from there are in the library, and an Update has seen
    // it: the voice is silent till then, and what is set meanwhile holds. Failed when the stream failed: the voice goes on
    // in silence, from its start too when that still waited, and ends where the stream does. Ready for every other voice.
    [[nodiscard]] Readiness VoiceReadiness(VoiceId voice);
    [[nodiscard]] std::uint32_t LiveVoices() const noexcept;

    // -- Buses
    [[nodiscard]] Made<BusId> CreateBus(BusId parent);
    void DestroyBus(BusId bus);
    [[nodiscard]] Result SetBusVolume(BusId bus, float volume);
    [[nodiscard]] Result SetBusPitch(BusId bus, float pitch);
    [[nodiscard]] Result SetBusMuted(BusId bus, bool muted);
    // The bus's volume at a clock value: a step there, or a ramp to it from the point before.
    [[nodiscard]] Result AddBusFadePoint(BusId bus, std::uint64_t clock, float volume, bool ramp);
    [[nodiscard]] Result ClearBusFadePoints(BusId bus, std::uint64_t beginClock, std::uint64_t endClock);

    // -- Effects
    // Behind the effects the bus has already. An effect ends with its bus.
    [[nodiscard]] Made<EffectId> AddEffect(BusId bus, EffectKind kind);
    void RemoveEffect(EffectId effect);
    // A bypassed effect leaves the sound as it is, forgets what it heard and costs nothing.
    [[nodiscard]] Result SetEffectBypassed(EffectId effect, bool bypassed);
    // Refused for a parameter the effect does not have. A value outside the range is taken as the nearest end of it.
    [[nodiscard]] Result SetEffectParameter(EffectId effect, EffectParameter parameter, float value);

private:
    struct State;
    State* state_; // style-allow(raw-pointer-member): owned, made and deleted by System; the header names no std type
};
} // namespace PhantomAudio
