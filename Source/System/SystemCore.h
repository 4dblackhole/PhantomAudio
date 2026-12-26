#pragma once

// The inside of System (PhantomAudio.h): the mixer, the output that plays it, the devices it follows, the one timeline
// across streams, and what keeps a playing sound alive. It speaks in the standard library's types; System turns them
// into the plain ones of the public header. Tests of the inside make one with outputs they steer.

#include "Mixer/AudioMixer.h"
#include "Output/AudioOutput.h"
#include "Output/AudioStreamHandover.h"
#include "PhantomAudio.h"
#include "Stream/StreamedSounds.h"
#include "Support/ComApartment.h"
#include "System/PacedSource.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace PhantomAudio
{
// Makes an output of a kind; null for a kind it does not make.
using AudioOutputFactory = std::function<std::unique_ptr<IAudioOutput>(OutputKind kind)>;

// The library's own outputs: WASAPI shared, NoSound and Offline.
[[nodiscard]] std::unique_ptr<IAudioOutput> CreateAudioOutput(OutputKind kind);

inline constexpr std::string_view SystemStoppedMessage = "The audio system is not running.";

// Config (PhantomAudio.h) with what may be absent as std::optional.
struct SystemSettings
{
    OutputKind output{OutputKind::Automatic};
    std::optional<int> device;
    std::optional<int> sampleRate;
    // 0: the output's own block (AudioOutputRequest::blockFrames).
    std::uint32_t blockFrames{256};
    bool correctsDrift{};
    Limits limits;
    BlockObserver observer{};
    void* observerContext{}; // the program's, handed to its observer untouched
};

// Plays through the outputs its factory makes (Automatic is the best device output there is, WASAPI shared for now; a
// kind the factory does not make is refused with a reason, so the program can go on to another).
//
// Devices. The output plays on the device the program chose (SystemSettings::device, SetDevice) for as long as it is
// there, and otherwise on the system's default device, which it follows when the system's default changes. A chosen
// device that is gone is forgotten. Devices are told apart by name, as the program sees them.
// - A lost device (removed, or taken away): the output opens again on what is left.
// - Nothing opens: a NoSound output stands in, so the timeline goes on unheard, while the device output waits. It is
//   tried again whenever its device list changes, a few times shortly after (a device that was just plugged is not
//   ready at once), and whenever the program sets the output, the device, the rate or the block length.
//
// A device held alone (WASAPI exclusive). The program asks for it by name and the request stays whatever plays.
// - It cannot be held (its settings, somebody else, no format at the rate): WASAPI shared plays in its place, on the
//   same choice of device, rate and block length. Trying again costs a gap in the sound that is heard, so the core
//   tries only when the program sets the output, the device, the rate or the block length, or takes the device again.
// - The program lets go of it for a while (SetExclusiveHeld): WASAPI shared plays until it takes it again.
// - It is lost while it plays: WASAPI shared plays on what is left, and the device is held again only when the
//   program asks (the output, the device, or SetExclusiveHeld). A sound that was cut once is not cut again unasked.
// - Shared does not open either: NoSound stands in as above, and its tries go the same way, exclusive first.
//
// The order of a change.
// - Another device or block length on the output in use: stop, open (the output lets go of its device first), start.
//   When that does not open, the stream that played is opened again, and NoSound stands in when that fails too. An
//   output that holds its device alone (WASAPI exclusive, ASIO) can be opened again in no other order.
// - Another kind of output: it is opened before the one in use stops, so a failure leaves the sound as it was.
//   From one device output to another (shared to exclusive and back) the one in use lets go first, as above: they
//   may want the same device.
//
// One timeline across the streams: when the output changes (another kind, block length or device, or a lost one
// opened again), the mixer's clock, voices and buses go on.
// - While a voice is live the new stream is asked for the mixer's rate, whatever the device's own is; the output
//   converts (WASAPI shared: with Windows' converter and the normal buffer, the small buffer takes no conversion).
//   With no voice live it is asked for what the program asked (empty: the device's own), and a new rate starts the
//   mixer over (the clock returns to 0). SetSampleRate always starts it over. The core never starts the mixer over
//   by itself to get the small buffer back: only the program knows when nothing of its own counts on the clock.
// - The frame at a clock value is heard at the same moment of the system clock whatever stream plays it
//   (AudioStreamHandover). Time that passed between two streams is skipped on the timeline, as if the stream had gone
//   on unheard; a stream that would play the next frame before its time (the one before was closed with sound mixed
//   ahead that nobody heard) starts with silence while the clock stands still. Paused voices keep their place.
//
// Sounds. A sound is a source the mixer reads. The core keeps it for as long as the program holds its id or a voice
// plays it, so a voice never reads a source that is gone.
//
// Everything runs on one thread, the program's; the core is made and destroyed on it too, because it enters a COM
// apartment there for the device outputs. Only Render runs on the output's thread.
class SystemCore final : private IAudioOutputSource
{
public:
    explicit SystemCore(AudioOutputFactory outputs);
    ~SystemCore() override;
    SystemCore(const SystemCore&) = delete;
    SystemCore& operator=(const SystemCore&) = delete;

    [[nodiscard]] std::optional<std::string> Start(const SystemSettings& settings);
    void Update();
    void Shutdown() noexcept;
    [[nodiscard]] bool Running() const noexcept { return mixer_ != nullptr; }
    [[nodiscard]] std::vector<std::string> TakeRecords();

    [[nodiscard]] OutputKind RequestedOutput() const noexcept;
    [[nodiscard]] OutputKind ActiveOutput() const noexcept;
    [[nodiscard]] std::optional<std::string> SetOutput(OutputKind kind);
    // System::SetExclusiveHeld (PhantomAudio.h).
    [[nodiscard]] std::optional<std::string> SetExclusiveHeld(bool held);
    [[nodiscard]] bool ExclusiveHeld() const noexcept { return exclusiveHeld_; }
    // The devices of the output in use, or of the one that waits while NoSound stands in; empty without one.
    [[nodiscard]] const std::vector<AudioDeviceInfo>& Devices() const noexcept;
    [[nodiscard]] std::optional<std::string> SetDevice(int deviceIndex);
    // Lets go of the chosen device: the system's default plays and is followed again. When the default cannot be
    // opened the chosen one stays.
    [[nodiscard]] std::optional<std::string> FollowDefaultDevice();
    [[nodiscard]] std::optional<int> RequestedSampleRate() const noexcept;
    // The stream that plays; all zero when not even NoSound opened.
    [[nodiscard]] const AudioOutputStream& Stream() const noexcept;
    [[nodiscard]] std::optional<std::string> SetSampleRate(int sampleRate);
    [[nodiscard]] std::optional<std::string> SetBlockFrames(std::uint32_t blockFrames);

    [[nodiscard]] std::uint64_t Clock() const noexcept;
    [[nodiscard]] std::uint32_t OutputLatencyFrames() const noexcept;
    // Frames of the clock that one frame of the stream was worth in the block mixed last: 1 unless the stream plays
    // by a device's clock, and then what that clock is off the system's by once it has settled.
    [[nodiscard]] double ClockPace() const noexcept;
    // System::SetCorrectsDrift (PhantomAudio.h).
    void SetCorrectsDrift(bool corrects) noexcept;
    [[nodiscard]] bool CorrectsDrift() const noexcept;
    // Goes up whenever the clock's relation to the system clock began anew: a stream started, or the clock stood
    // still to wait for its time.
    [[nodiscard]] std::uint64_t ClockEpoch() const noexcept { return clockEpoch_; }

    // The mixer, for what needs nothing else: a voice's and a bus's settings. Null when not running.
    [[nodiscard]] AudioMixer* Mixer() noexcept { return mixer_.get(); }
    [[nodiscard]] const AudioMixer* Mixer() const noexcept { return mixer_.get(); }

    [[nodiscard]] std::variant<SoundId, std::string> CreateSound(std::shared_ptr<IMixerSource> source);
    // `stream` passed CheckPcmStream.
    [[nodiscard]] std::variant<SoundId, std::string> CreateStream(const PcmStream& stream);
    // Stops every voice that plays the sound.
    void StopSound(SoundId sound);
    // Stops them too, and lets go of the source once the last of them has ended.
    void ReleaseSound(SoundId sound);
    // `start.source` is the core's to set.
    [[nodiscard]] std::variant<VoiceId, std::string> Play(SoundId sound, MixerVoiceStart start);
    // Starts a live voice over on its own source, in place.
    [[nodiscard]] std::variant<VoiceId, std::string> Restart(VoiceId voice, MixerVoiceStart start);
    [[nodiscard]] std::optional<std::string> SetPaused(VoiceId voice, bool paused);
    [[nodiscard]] Readiness VoiceReadiness(VoiceId voice);

private:
    // A source the program holds by id. Shared with the voices that play it: a voice can outlast the program's hold.
    struct Sound
    {
        std::shared_ptr<IMixerSource> source; // shared with Playing::source
        std::uint32_t generation{};
    };
    // By voice slot: the source a voice plays, held until Collect has seen the voice end.
    struct Playing
    {
        VoiceId voice;
        std::shared_ptr<IMixerSource> source; // shared with Sound::source, and with other voices of the sound
    };

    // The output's thread: mixes the block, then tells the observer of it.
    void Render(const AudioOutputBlock& block) noexcept override;

    // Start with a device asked for, before anything opens: finds the device at that place in the list of the output
    // that is about to open and makes it the chosen one, so the first stream opens on it. The default device is not
    // opened on the way: held alone, that would cut whatever else plays there. The output that gave the list waits
    // for Bring. A place the list does not have chooses nothing.
    void ChooseForStart(int deviceIndex);
    // The kind of output a request opens now: the device is held alone only while the program holds it and it was
    // not lost.
    [[nodiscard]] OutputKind KindToOpen(OutputKind requested) const noexcept;
    // Whether the output in use is the one the program's request opens now; false while another stands in.
    [[nodiscard]] bool PlaysWanted() const noexcept;
    // Makes the output a request opens the one in use, on the chosen device or the default one: Reopen when its kind
    // plays already, Swap from one device output to another, else Bring. When the device cannot be held alone WASAPI
    // shared plays as asked in its place, which is no failure.
    [[nodiscard]] std::optional<std::string> Use(OutputKind requested, std::optional<int> sampleRate, std::uint32_t blockFrames);
    // Brings an output of another kind than the one in use: the waiting output or a new one (TakeOver).
    [[nodiscard]] std::optional<std::string> Bring(OutputKind kind, std::optional<int> sampleRate, std::uint32_t blockFrames);
    // From the device output in use to a device output of another kind: the one in use lets go of its device, then
    // the other opens. When that fails, the shared output that closed plays as asked in place of an exclusive one
    // (no failure); else the stream that played is opened again, and NoSound stands in when that fails too.
    [[nodiscard]] std::optional<std::string> Swap(OutputKind kind, std::optional<int> sampleRate, std::uint32_t blockFrames);
    // The device that was held alone ended by itself: lets go of it for good and plays through WASAPI shared.
    [[nodiscard]] std::optional<std::string> LeaveLostDevice();
    // Notes in the records that WASAPI shared plays because the device could not be held alone.
    void RecordSharedStandIn(const std::string& reason);
    // Opens `next` while the output in use still plays, then stops that one and starts `next`. When it fails the
    // output in use plays on.
    [[nodiscard]] std::optional<std::string> TakeOver(IAudioOutput& next, std::optional<int> sampleRate, std::uint32_t blockFrames);
    // Opens the output in use again with another device, rate or block length. When it fails, the stream that played
    // is opened again, and NoSound stands in when that fails too.
    [[nodiscard]] std::optional<std::string> Reopen(std::optional<int> sampleRate, std::uint32_t blockFrames);
    // The rate or the block length changed: Use, and when another output stands in and the wanted one still does not
    // open, the one that stands in takes the change (Reopen).
    [[nodiscard]] std::optional<std::string> Apply(std::optional<int> sampleRate, std::uint32_t blockFrames);
    // Opens a stopped output and starts it. When it fails the output is closed.
    [[nodiscard]] std::optional<std::string> OpenAndStart(
        IAudioOutput& output, const std::optional<std::string>& device, std::optional<int> sampleRate, std::uint32_t blockFrames);
    // The output in use is closed and nothing of its kind opens: it waits (when it has devices), and NoSound plays.
    void StandIn(const std::string& reason);
    // The stream ended by itself: opens the output again on what is left.
    void Recover(const std::string& reason);
    // The devices of the output in use changed: goes to the system's default when that is to be followed and is
    // another now, or when the chosen device is gone.
    void FollowDevices();
    // Tries the waiting output again.
    void ReturnToDevice();
    // Whether one of the few tries shortly after NoSound stood in is due.
    [[nodiscard]] bool RetryDue() noexcept;
    // The device the program chose is no longer in the list: forgets the choice.
    void ForgetChoiceIfGone();
    // Reads the device list again and finds the device in use in it.
    void RefreshDevices();
    // Notes in the records what plays now.
    void RecordStream();
    // Notes in the records what the output's thread made up for because the device took too few or too many frames
    // while the stream played. Returns the frames the timeline waited.
    [[nodiscard]] std::uint64_t RecordShifts();
    // Notes in the records how often the output ran out since the last note.
    void RecordStandstills();
    // Notes in the records how often the sound was moved back to its time: at the first on a stream, then once a minute.
    void RecordSlips();
    // Notes in the records that the device's latency changed: at the first on a stream, then every ten seconds.
    void RecordLatencyChanges();
    // The output whose devices the program sees: the one in use, or the waiting one. Null without a device output.
    [[nodiscard]] IAudioOutput* DeviceOutput() const noexcept;
    // The rate a stream that takes over the timeline is asked for: the mixer's while a voice is live.
    [[nodiscard]] std::optional<int> RateToKeep() const noexcept;
    // Sets the mixer to the stream's rate and starts the output on it. Nothing renders while this runs.
    [[nodiscard]] std::optional<std::string> StartOn(IAudioOutput& output, const AudioOutputStream& stream);
    void CloseOutput() noexcept;
    // Stops every voice that plays the source.
    void StopVoicesOf(const IMixerSource* source);
    // The sound an id names; null for a stale id.
    [[nodiscard]] Sound* Find(SoundId sound) noexcept;
    // Lets the mixer take back what ended and lets go of the sources nothing plays any more.
    void Collect();

    // Declared first, so the outputs let go of their COM objects before the thread leaves the apartment. A thread
    // that is in another model already keeps it.
    ComApartment apartment_;
    AudioOutputFactory outputs_;
    // Null before Start and after Shutdown.
    std::unique_ptr<AudioMixer> mixer_;
    std::vector<Sound> sounds_;
    std::vector<Playing> playing_;
    // What fills the sounds that are streams. Their windows are in sounds_ and playing_ too.
    StreamedSounds streams_;
    AudioStreamHandover handover_;
    // The stream that plays goes by a clock of its own: the mixer is read through paced_, at the pace the handover
    // gives. Set while no stream renders.
    bool paces_{};
    PacedSource paced_;
    // The pace of the block mixed last, for whoever asks how the device's clock runs; written by the output's thread.
    std::atomic<double> pace_{1.0};
    // Frames the changes of stream skipped, and frames of silence they waited, until Update writes them to the
    // records; written by the output's thread.
    std::atomic<std::uint64_t> handoverFrames_{};
    std::atomic<std::uint64_t> heldFrames_{};
    // Frames of the wait that is going on, and whether it answers a shift within the stream; the output's thread's,
    // and set anew while no stream renders.
    std::uint64_t waitedFrames_{};
    bool waitIsShift_{};
    // How often the device took too few or too many frames while the stream played and by how many frames the timeline
    // skipped and waited for it, until Update writes them to the records; written by the output's thread.
    std::atomic<std::uint64_t> shifts_{};
    std::atomic<std::uint64_t> shiftSkippedFrames_{};
    std::atomic<std::uint64_t> shiftHeldFrames_{};
    // Shifts on the stream that plays, for the record.
    std::uint64_t streamShifts_{};
    std::uint64_t clockEpoch_{};
    // The latency of the block mixed last; written by the output's thread.
    std::atomic<std::uint32_t> latencyFrames_{};
    // How often an output had nothing to play between its own blocks since the last Update, and the frames skipped
    // for it; written by the output's thread.
    std::atomic<std::uint32_t> standstills_{};
    std::atomic<std::uint64_t> standstillFrames_{};
    // QPC time of the last note of them in the records.
    std::int64_t standstillRecordTicks_{};
    // Whether the sound is moved back to its time on a device whose clock is beyond the pace; read by the output's
    // thread at every block.
    std::atomic<bool> correctsDrift_{};
    // How often it was moved since the last note, and by how many frames in all; written by the output's thread.
    std::atomic<std::uint64_t> slips_{};
    std::atomic<std::uint64_t> slippedFrames_{};
    // QPC time of the last note of them in the records; none on this stream yet.
    std::optional<std::int64_t> slipRecordTicks_;
    // How often the device's latency changed since the last note, and by how many frames in all; written by the
    // output's thread.
    std::atomic<std::uint64_t> latencyChanges_{};
    std::atomic<std::int64_t> latencyChangedFrames_{};
    // QPC time of the last note of them in the records; none on this stream yet.
    std::optional<std::int64_t> latencyRecordTicks_;
    // The output that plays; null only when not even NoSound opened.
    std::unique_ptr<IAudioOutput> output_;
    // The device output while NoSound stands in for it: closed, kept for its device list and its notifications.
    std::unique_ptr<IAudioOutput> waiting_;
    // QPC time at which NoSound stood in, and how many of the tries shortly after were made.
    std::int64_t standInTicks_{};
    std::size_t standInTries_{};
    AudioOutputStream stream_{};
    // The name of the device that plays; empty on an output without devices.
    std::string device_;
    // The device the program chose, by name; empty follows the system's default.
    std::optional<std::string> chosenDevice_;
    OutputKind requested_{OutputKind::Automatic};
    OutputKind active_{OutputKind::NoSound};
    // Whether the program holds a device it asked for alone (SetExclusiveHeld), and whether that device ended by
    // itself since the program last asked for it.
    bool exclusiveHeld_{true};
    bool exclusiveLost_{};
    std::optional<int> requestedRate_;
    std::uint32_t blockFrames_{};
    BlockObserver observer_{};
    void* observerContext_{}; // style-allow(raw-pointer-member): the program's own, handed back to its observer untouched
    // The devices of DeviceOutput as last read; empty without a device output.
    std::vector<AudioDeviceInfo> devices_;
    std::vector<std::string> records_;
};
} // namespace PhantomAudio
