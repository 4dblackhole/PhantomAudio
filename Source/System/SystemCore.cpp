#include "System/SystemCore.h"

#include "Output/AudioOutput.h"
#include "Output/Wasapi/WasapiExclusiveOutput.h"
#include "Output/Wasapi/WasapiSharedOutput.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

#include <Windows.h>
#include <objbase.h>

namespace PhantomAudio
{
namespace
{
    constexpr int LowestSampleRate = 8000;
    constexpr int HighestSampleRate = 192000;
    constexpr double MillisecondsPerSecond = 1000.0;
    // The sound that is moved back to its time again and again is noted this often.
    constexpr std::int64_t SlipRecordSeconds = 60;
    // A device that keeps changing its latency is noted this often.
    constexpr std::int64_t LatencyRecordSeconds = 10;
    // The model of a program's main thread, so entering it here never stands in the way of the program entering it.
    constexpr unsigned long ClientApartment = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE;
    // When the waiting device output is tried again after NoSound stood in, without a change of the device list.
    constexpr std::array<int, 3> StandInRetryMilliseconds{500, 1500, 4000};

    [[nodiscard]] std::optional<std::string> CheckSampleRate(const std::optional<int> sampleRate)
    {
        if (!sampleRate)
            return std::nullopt;
        if (*sampleRate < LowestSampleRate || *sampleRate > HighestSampleRate)
            return "Sample rate must be 8000..192000 Hz.";
        return std::nullopt;
    }

    // Automatic is the best device output there is.
    [[nodiscard]] OutputKind Resolve(const OutputKind kind) noexcept
    {
        return kind == OutputKind::Automatic ? OutputKind::Wasapi : kind;
    }

    [[nodiscard]] bool HasDevices(const OutputKind kind) noexcept
    {
        return kind == OutputKind::Wasapi || kind == OutputKind::WasapiExclusive || kind == OutputKind::Asio;
    }

    [[nodiscard]] std::string_view NameOf(const OutputKind kind) noexcept
    {
        if (kind == OutputKind::Wasapi)
            return "WASAPI";
        if (kind == OutputKind::WasapiExclusive)
            return "WASAPI exclusive";
        if (kind == OutputKind::Asio)
            return "ASIO";
        if (kind == OutputKind::NoSound)
            return "NoSound";
        return kind == OutputKind::Offline ? "Offline" : "Automatic";
    }

    [[nodiscard]] std::int64_t TicksNow() noexcept
    {
        LARGE_INTEGER ticks{};
        QueryPerformanceCounter(&ticks);
        return ticks.QuadPart;
    }

    [[nodiscard]] std::int64_t TicksPerSecond() noexcept
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart;
    }

    struct Opened
    {
        AudioOutputStream stream;
        // The name of the device that opened; empty on an output without devices.
        std::string device;
    };

    // Opens a closed or stopped output on the named device (empty: the default one) without starting it. A rate
    // given is binding: a stream at another rate is closed again.
    [[nodiscard]] std::variant<Opened, std::string> OpenOn(IAudioOutput& output, const std::optional<std::string>& device,
                                                           const std::optional<int> sampleRate, const std::uint32_t blockFrames)
    {
        AudioOutputRequest request{.deviceIndex = std::nullopt, .sampleRate = sampleRate, .blockFrames = blockFrames};
        std::vector<AudioDeviceInfo> devices;
        if (HasDevices(output.Kind()))
        {
            std::variant<std::vector<AudioDeviceInfo>, std::string> listed = output.Devices();
            if (std::string* const reason = std::get_if<std::string>(&listed))
                return std::move(*reason);
            devices = std::move(std::get<std::vector<AudioDeviceInfo>>(listed));
        }
        if (device && HasDevices(output.Kind()))
        {
            const auto found = std::ranges::find(devices, *device, &AudioDeviceInfo::name);
            if (found == devices.end())
                return "The audio device " + *device + " is not there.";
            request.deviceIndex = found->driverIndex;
        }

        std::variant<AudioOutputStream, std::string> opened = output.Open(request);
        if (std::string* const reason = std::get_if<std::string>(&opened))
            return std::move(*reason);
        const AudioOutputStream stream = std::get<AudioOutputStream>(opened);
        if (sampleRate && stream.sampleRate != *sampleRate)
        {
            output.Close();
            return "The output opened at " + std::to_string(stream.sampleRate) + " Hz, not the " + std::to_string(*sampleRate) +
                   " Hz it was asked for.";
        }
        const auto playing = std::ranges::find(devices, stream.deviceIndex.value_or(-1), &AudioDeviceInfo::driverIndex);
        return Opened{stream, playing != devices.end() ? playing->name : std::string{}};
    }
}

std::unique_ptr<IAudioOutput> CreateAudioOutput(const OutputKind kind)
{
    if (kind == OutputKind::Offline)
        return CreateOfflineAudioOutput();
    if (kind == OutputKind::NoSound)
        return CreateNoSoundAudioOutput();
    if (kind == OutputKind::Wasapi)
        return std::make_unique<WasapiSharedOutput>();
    if (kind == OutputKind::WasapiExclusive)
        return std::make_unique<WasapiExclusiveOutput>();
    return nullptr;
}

SystemCore::SystemCore(AudioOutputFactory outputs) : apartment_(ClientApartment), outputs_(std::move(outputs))
{
}

SystemCore::~SystemCore()
{
    Shutdown();
}

std::optional<std::string> SystemCore::Start(const SystemSettings& settings)
{
    Shutdown();
    if (std::optional<std::string> invalid = CheckSampleRate(settings.sampleRate))
        return invalid;

    Limits limits = settings.limits;
    limits.voices = std::max<std::uint32_t>(limits.voices, 1);
    mixer_ = std::make_unique<AudioMixer>(limits);
    playing_.assign(limits.voices, Playing{});
    requested_ = settings.output;
    exclusiveHeld_ = true;
    exclusiveLost_ = false;
    requestedRate_ = settings.sampleRate;
    blockFrames_ = settings.blockFrames;
    correctsDrift_.store(settings.correctsDrift, std::memory_order_relaxed);
    observer_ = settings.observer;
    observerContext_ = settings.observerContext;

    if (settings.device)
        ChooseForStart(*settings.device);
    std::optional<std::string> failed = Use(settings.output, RateToKeep(), blockFrames_);
    RefreshDevices();
    // A place that named no device is refused as SetDevice refuses it, with the default device open.
    if (!failed && settings.device && !chosenDevice_)
        failed = SetDevice(*settings.device);
    if (failed)
        Shutdown();
    else
        RecordStream();
    return failed;
}

void SystemCore::ChooseForStart(const int deviceIndex)
{
    const OutputKind kind = KindToOpen(requested_);
    std::unique_ptr<IAudioOutput> output = HasDevices(kind) ? outputs_(kind) : nullptr;
    if (output == nullptr)
        return;
    const std::variant<std::vector<AudioDeviceInfo>, std::string> listed = output->Devices();
    const std::vector<AudioDeviceInfo>* const devices = std::get_if<std::vector<AudioDeviceInfo>>(&listed);
    const bool listedAt = devices != nullptr && deviceIndex >= 0 && static_cast<std::size_t>(deviceIndex) < devices->size();
    if (listedAt)
        chosenDevice_ = (*devices)[static_cast<std::size_t>(deviceIndex)].name;
    // Bring opens the output that waits: the list was read once, by the output that plays.
    waiting_ = std::move(output);
}

void SystemCore::Update()
{
    if (mixer_ == nullptr)
        return;
    streams_.Advance(*mixer_);
    // Offline mixes in its Update, as fast as it is called.
    if (!stream_.realTime)
        streams_.WaitUntilAhead();
    if (output_ != nullptr)
    {
        const AudioOutputChanges changes = output_->Update();
        if (changes.lost)
            Recover(*changes.lost);
        else if (changes.devicesChanged)
            FollowDevices();
    }
    const bool devicesChanged = waiting_ != nullptr && waiting_->Update().devicesChanged;
    if (waiting_ != nullptr && (devicesChanged || RetryDue()))
        ReturnToDevice();

    RecordStandstills();
    RecordSlips();
    RecordLatencyChanges();
    if (const std::uint64_t skipped = handoverFrames_.exchange(0, std::memory_order_relaxed); skipped != 0)
        records_.push_back("audio: " + std::to_string(skipped) + " frames passed while the output changed; the timeline moved on by them");
    const std::uint64_t held = heldFrames_.exchange(0, std::memory_order_relaxed);
    if (held != 0)
        records_.push_back("audio: the new output was " + std::to_string(held) + " frames early; it played silence while the timeline waited");
    const std::uint64_t shiftHeld = RecordShifts();
    // The clock stood still for a while that a history of blocks knows nothing of: an estimate from it would run
    // ahead by the wait for as long as it remembers the blocks before.
    if (held + shiftHeld != 0)
        ++clockEpoch_;
    Collect();
}

// What the output's thread made up for because the device took too few or too many frames while the stream played.
// Returns the frames the timeline waited.
std::uint64_t SystemCore::RecordShifts()
{
    const std::uint64_t shifts = shifts_.exchange(0, std::memory_order_relaxed);
    const std::uint64_t skipped = shiftSkippedFrames_.exchange(0, std::memory_order_relaxed);
    const std::uint64_t held = shiftHeldFrames_.exchange(0, std::memory_order_relaxed);
    streamShifts_ += shifts;
    if (skipped != 0)
        records_.push_back("audio: the output took " + std::to_string(skipped) + " frames too few while it played; the timeline skipped them (" +
                           std::to_string(streamShifts_) + " shifts on this stream)");
    if (held != 0)
        records_.push_back("audio: the output took " + std::to_string(held) + " frames too many while it played; it played silence while the timeline waited (" +
                           std::to_string(streamShifts_) + " shifts on this stream)");
    return held;
}

void SystemCore::RecordStandstills()
{
    if (standstills_.load(std::memory_order_relaxed) == 0)
        return;
    // One line a second at most, however often the device runs out.
    const std::int64_t now = TicksNow();
    if (now - standstillRecordTicks_ < TicksPerSecond())
        return;
    standstillRecordTicks_ = now;
    const std::uint32_t standstills = standstills_.exchange(0, std::memory_order_relaxed);
    const std::uint64_t frames = standstillFrames_.exchange(0, std::memory_order_relaxed);
    records_.push_back("audio: the output had nothing to play " + std::to_string(standstills) + " times; " + std::to_string(frames) +
                       " frames were skipped on the timeline");
}

void SystemCore::RecordSlips()
{
    if (slips_.load(std::memory_order_relaxed) == 0)
        return;
    const std::int64_t now = TicksNow();
    if (slipRecordTicks_ && now - *slipRecordTicks_ < SlipRecordSeconds * TicksPerSecond())
        return;
    slipRecordTicks_ = now;
    const std::uint64_t slips = slips_.exchange(0, std::memory_order_relaxed);
    const std::uint64_t frames = slippedFrames_.exchange(0, std::memory_order_relaxed);
    records_.push_back("audio: the device's clock is further off than the pace can match; the sound was moved back to its time " +
                       std::to_string(slips) + " times, by " + std::to_string(frames) + " frames in all");
}

void SystemCore::RecordLatencyChanges()
{
    if (latencyChanges_.load(std::memory_order_relaxed) == 0)
        return;
    const std::int64_t now = TicksNow();
    if (latencyRecordTicks_ && now - *latencyRecordTicks_ < LatencyRecordSeconds * TicksPerSecond())
        return;
    latencyRecordTicks_ = now;
    const std::uint64_t changes = latencyChanges_.exchange(0, std::memory_order_relaxed);
    const std::int64_t frames = latencyChangedFrames_.exchange(0, std::memory_order_relaxed);
    records_.push_back("audio: the device's latency changed " + std::to_string(changes) + " times, by " + std::to_string(frames) +
                       " frames in all; everything is heard that much later (earlier when negative)");
}

void SystemCore::Recover(const std::string& reason)
{
    records_.push_back("audio: the output" + (device_.empty() ? std::string{} : " device " + device_) + " was lost (" + reason + ")");
    output_->Stop();
    ForgetChoiceIfGone();
    const bool alone = output_->Kind() == OutputKind::WasapiExclusive;
    const std::optional<std::string> failed = alone ? LeaveLostDevice()
                                                    : OpenAndStart(*output_, chosenDevice_, RateToKeep(), blockFrames_);
    if (failed)
        StandIn(*failed);
    RefreshDevices();
    RecordStream();
}

std::optional<std::string> SystemCore::LeaveLostDevice()
{
    exclusiveLost_ = true;
    output_->Close();
    std::unique_ptr<IAudioOutput> shared = outputs_(OutputKind::Wasapi);
    if (shared == nullptr)
        return "The mixer backend has no " + std::string(NameOf(OutputKind::Wasapi)) + " output.";
    if (std::optional<std::string> failed = OpenAndStart(*shared, chosenDevice_, RateToKeep(), blockFrames_))
        return failed;
    output_ = std::move(shared);
    records_.push_back("audio: the device that was held alone is not taken again until the program asks; WASAPI shared plays");
    return std::nullopt;
}

void SystemCore::FollowDevices()
{
    ForgetChoiceIfGone();
    std::variant<std::vector<AudioDeviceInfo>, std::string> listed = output_->Devices();
    if (const std::string* const reason = std::get_if<std::string>(&listed))
    {
        records_.push_back("audio: the output devices changed and could not be read: " + *reason);
        return;
    }
    const std::vector<AudioDeviceInfo>& devices = std::get<std::vector<AudioDeviceInfo>>(listed);
    // The device that should play now: the chosen one, else the system's default, which is first in the list.
    const std::string wanted = chosenDevice_.value_or(devices.empty() ? device_ : devices.front().name);
    if (wanted == device_)
    {
        RefreshDevices();
        records_.push_back("audio: the output devices changed, " + std::to_string(devices_.size()) + " devices; still playing on " + device_);
        return;
    }
    // The output that is wanted goes to the device as a change by the program would (a device that cannot be held
    // alone plays shared). One that stands in only follows: it tries nothing else by itself.
    const std::optional<std::string> failed = PlaysWanted() ? Use(requested_, RateToKeep(), blockFrames_)
                                                            : Reopen(RateToKeep(), blockFrames_);
    if (failed)
        records_.push_back("audio: the output devices changed; " + wanted + " did not open (" + *failed + ")");
    RefreshDevices();
    RecordStream();
}

void SystemCore::ReturnToDevice()
{
    ForgetChoiceIfGone();
    if (Use(requested_, RateToKeep(), blockFrames_))
        return;
    RefreshDevices();
    RecordStream();
}

bool SystemCore::RetryDue() noexcept
{
    if (standInTries_ >= StandInRetryMilliseconds.size())
        return false;
    const std::int64_t waited = (TicksNow() - standInTicks_) * static_cast<std::int64_t>(MillisecondsPerSecond) / TicksPerSecond();
    if (waited < StandInRetryMilliseconds[standInTries_])
        return false;
    ++standInTries_;
    return true;
}

void SystemCore::ForgetChoiceIfGone()
{
    IAudioOutput* const source = DeviceOutput();
    if (!chosenDevice_ || source == nullptr)
        return;
    const std::variant<std::vector<AudioDeviceInfo>, std::string> listed = source->Devices();
    const std::vector<AudioDeviceInfo>* const devices = std::get_if<std::vector<AudioDeviceInfo>>(&listed);
    if (devices == nullptr || std::ranges::find(*devices, *chosenDevice_, &AudioDeviceInfo::name) != devices->end())
        return;
    records_.push_back("audio: the chosen output device " + *chosenDevice_ + " is gone; the system's default device is used");
    chosenDevice_.reset();
}

void SystemCore::RefreshDevices()
{
    devices_.clear();
    IAudioOutput* const source = DeviceOutput();
    if (source == nullptr)
        return;
    std::variant<std::vector<AudioDeviceInfo>, std::string> listed = source->Devices();
    if (const std::string* const reason = std::get_if<std::string>(&listed))
    {
        records_.push_back("audio: the output devices could not be read: " + *reason);
        return;
    }
    devices_ = std::move(std::get<std::vector<AudioDeviceInfo>>(listed));
    // The device in use may have moved in the list.
    const auto playing = std::ranges::find(devices_, device_, &AudioDeviceInfo::name);
    if (source == output_.get() && playing != devices_.end())
        stream_.deviceIndex = playing->driverIndex;
}

void SystemCore::RecordStream()
{
    if (output_ == nullptr || !HasDevices(output_->Kind()))
        return;
    std::string line = "audio: playing on " + device_ + " at " + std::to_string(stream_.sampleRate) + " Hz, blocks of " +
                       std::to_string(stream_.blockFrames) + " frames, a buffer of " + std::to_string(stream_.bufferFrames) + " frames";
    if (output_->Kind() == OutputKind::WasapiExclusive)
        line += ", held alone";
    const auto playing = std::ranges::find(devices_, device_, &AudioDeviceInfo::name);
    if (playing != devices_.end() && playing->sampleRate != stream_.sampleRate)
        line += " (the device runs at " + std::to_string(playing->sampleRate) + " Hz; the output converts)";
    records_.push_back(std::move(line));
}

IAudioOutput* SystemCore::DeviceOutput() const noexcept
{
    if (output_ != nullptr && HasDevices(output_->Kind()))
        return output_.get();
    return waiting_.get();
}

void SystemCore::Shutdown() noexcept
{
    CloseOutput();
    // The mixer borrows the sources: it goes first.
    mixer_.reset();
    playing_.clear();
    sounds_.clear();
    streams_.Clear();
    observer_ = nullptr;
    observerContext_ = nullptr;
}

std::vector<std::string> SystemCore::TakeRecords()
{
    return std::exchange(records_, {});
}

OutputKind SystemCore::RequestedOutput() const noexcept
{
    return requested_;
}

OutputKind SystemCore::ActiveOutput() const noexcept
{
    return active_;
}

std::optional<std::string> SystemCore::SetOutput(const OutputKind kind)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    // The program asks: a device that was lost may be held alone again.
    exclusiveLost_ = false;
    // The kind that plays already (Automatic and the output it stands for are one) is only noted as the request.
    if (KindToOpen(kind) == active_ && waiting_ == nullptr)
    {
        requested_ = kind;
        return std::nullopt;
    }
    std::optional<std::string> failed = Use(kind, RateToKeep(), blockFrames_);
    if (failed)
        return failed;
    requested_ = kind;
    RefreshDevices();
    RecordStream();
    return std::nullopt;
}

std::optional<std::string> SystemCore::SetExclusiveHeld(const bool held)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    exclusiveHeld_ = held;
    if (held)
        exclusiveLost_ = false;
    if (Resolve(requested_) != OutputKind::WasapiExclusive || PlaysWanted())
        return std::nullopt;
    std::optional<std::string> failed = Use(requested_, RateToKeep(), blockFrames_);
    RefreshDevices();
    RecordStream();
    return failed;
}

const std::vector<AudioDeviceInfo>& SystemCore::Devices() const noexcept
{
    return devices_;
}

std::optional<std::string> SystemCore::FollowDefaultDevice()
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    if (!chosenDevice_)
        return std::nullopt;
    std::optional<std::string> previous = std::exchange(chosenDevice_, std::nullopt);
    // The default device is first in the list: when it is the one that plays, nothing opens again.
    const bool plays = DeviceOutput() == output_.get() && !devices_.empty() && devices_.front().name == device_;
    if (plays)
        return std::nullopt;
    exclusiveLost_ = false;
    std::optional<std::string> failed = Use(requested_, RateToKeep(), blockFrames_);
    if (failed)
        chosenDevice_ = std::move(previous);
    RefreshDevices();
    RecordStream();
    return failed;
}

std::optional<std::string> SystemCore::SetDevice(const int deviceIndex)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    if (devices_.empty())
        return "This output has no devices to choose from.";
    if (deviceIndex < 0 || static_cast<std::size_t>(deviceIndex) >= devices_.size())
        return "There is no output device " + std::to_string(deviceIndex) + ".";
    std::string name = devices_[static_cast<std::size_t>(deviceIndex)].name;
    if (DeviceOutput() == output_.get() && name == device_)
    {
        // It plays already; from now on it is the chosen one and no longer follows the system's default.
        chosenDevice_ = std::move(name);
        return std::nullopt;
    }
    std::optional<std::string> previous = std::exchange(chosenDevice_, std::move(name));
    exclusiveLost_ = false;
    std::optional<std::string> failed = Use(requested_, RateToKeep(), blockFrames_);
    if (failed)
        chosenDevice_ = std::move(previous);
    RefreshDevices();
    RecordStream();
    return failed;
}

std::optional<int> SystemCore::RequestedSampleRate() const noexcept
{
    return requestedRate_;
}

const AudioOutputStream& SystemCore::Stream() const noexcept
{
    return stream_;
}

std::optional<std::string> SystemCore::SetSampleRate(const int sampleRate)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    if (std::optional<std::string> invalid = CheckSampleRate(sampleRate))
        return invalid;
    std::optional<std::string> failed = Apply(sampleRate, blockFrames_);
    if (failed)
        return failed;
    requestedRate_ = sampleRate;
    RefreshDevices();
    RecordStream();
    return std::nullopt;
}

std::optional<std::string> SystemCore::SetBlockFrames(const std::uint32_t blockFrames)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    // Reopen goes back to the length that played when the new one does not open, so it is set only afterwards.
    std::optional<std::string> failed = Apply(RateToKeep(), blockFrames);
    if (failed)
        return failed;
    blockFrames_ = blockFrames;
    RefreshDevices();
    RecordStream();
    return std::nullopt;
}

void SystemCore::SetCorrectsDrift(const bool corrects) noexcept
{
    correctsDrift_.store(corrects, std::memory_order_relaxed);
}

bool SystemCore::CorrectsDrift() const noexcept
{
    return correctsDrift_.load(std::memory_order_relaxed);
}

std::uint64_t SystemCore::Clock() const noexcept
{
    return mixer_ != nullptr ? mixer_->Clock() : 0;
}

std::uint32_t SystemCore::OutputLatencyFrames() const noexcept
{
    return latencyFrames_.load(std::memory_order_relaxed);
}

double SystemCore::ClockPace() const noexcept
{
    return pace_.load(std::memory_order_relaxed);
}

void SystemCore::Render(const AudioOutputBlock& block) noexcept
{
    AudioMixer& mixer = *mixer_;
    const std::uint64_t clockBefore = mixer.Clock();
    if (block.skippedFrames != 0)
    {
        standstills_.fetch_add(1, std::memory_order_relaxed);
        standstillFrames_.fetch_add(block.skippedFrames, std::memory_order_relaxed);
    }
    handover_.CorrectDrift(correctsDrift_.load(std::memory_order_relaxed));
    // A stream that is read at a pace is read ahead: its first frame plays that far behind the clock.
    const double behind = paces_ ? paced_.Behind() : 0.0;
    const AudioStreamJoin join = handover_.Take(block, mixer.Clock(), behind);
    pace_.store(join.pace, std::memory_order_relaxed);
    waitIsShift_ = join.shifted || (waitIsShift_ && waitedFrames_ != 0);
    if (join.shifted)
        shifts_.fetch_add(1, std::memory_order_relaxed);
    if (join.latencyFrames != 0)
    {
        latencyChanges_.fetch_add(1, std::memory_order_relaxed);
        latencyChangedFrames_.fetch_add(join.latencyFrames, std::memory_order_relaxed);
    }
    if (join.slipFrames != 0)
    {
        slips_.fetch_add(1, std::memory_order_relaxed);
        slippedFrames_.fetch_add(static_cast<std::uint64_t>(std::abs(join.slipFrames)), std::memory_order_relaxed);
    }
    if (join.skippedFrames > block.skippedFrames)
        (join.shifted ? shiftSkippedFrames_ : handoverFrames_).fetch_add(join.skippedFrames - block.skippedFrames, std::memory_order_relaxed);
    // A wait is told once it is over, as one.
    waitedFrames_ += join.heldFrames;
    if (join.heldFrames < block.frames && waitedFrames_ != 0)
    {
        (waitIsShift_ ? shiftHeldFrames_ : heldFrames_).fetch_add(waitedFrames_, std::memory_order_relaxed);
        waitedFrames_ = 0;
    }

    // While the timeline waits for its time the device gets silence and the clock stands still.
    const std::size_t heldSamples = static_cast<std::size_t>(join.heldFrames) * AudioOutputChannels;
    std::fill_n(block.samples.begin(), heldSamples, 0.0F);
    if (join.heldFrames < block.frames)
    {
        AudioOutputBlock timed = block;
        timed.samples = block.samples.subspan(heldSamples);
        timed.frames = block.frames - join.heldFrames;
        timed.skippedFrames = join.skippedFrames;
        timed.latencyFrames = block.latencyFrames + join.heldFrames;
        if (paces_)
            paced_.Render(mixer, timed, join.pace, join.slipFrames);
        else
            mixer.Render(timed);
    }
    latencyFrames_.store(block.latencyFrames + static_cast<std::uint32_t>(std::llround(behind)), std::memory_order_relaxed);
    if (observer_ != nullptr)
        observer_(observerContext_, BlockInfo{.samples = block.samples.data(),
                                              .frames = block.frames,
                                              .channels = AudioOutputChannels,
                                              .performanceCounterTicks = block.performanceCounterTicks,
                                              .clock = mixer.Clock(),
                                              .clockMoved = mixer.Clock() != clockBefore});
}

OutputKind SystemCore::KindToOpen(const OutputKind requested) const noexcept
{
    const OutputKind kind = Resolve(requested);
    const bool letGo = !exclusiveHeld_ || exclusiveLost_;
    return kind == OutputKind::WasapiExclusive && letGo ? OutputKind::Wasapi : kind;
}

bool SystemCore::PlaysWanted() const noexcept
{
    return output_ != nullptr && output_->Kind() == KindToOpen(requested_);
}

void SystemCore::RecordSharedStandIn(const std::string& reason)
{
    records_.push_back("audio: the device could not be held alone (" + reason + "); WASAPI shared plays in its place");
}

std::optional<std::string> SystemCore::Use(const OutputKind requested, const std::optional<int> sampleRate,
                                                  const std::uint32_t blockFrames)
{
    const OutputKind kind = KindToOpen(requested);
    const bool alone = kind == OutputKind::WasapiExclusive;
    if (output_ != nullptr && output_->Kind() == kind)
    {
        // The program asks for the kind that stands in: nothing waits for a device any longer.
        waiting_.reset();
        std::optional<std::string> failed = Reopen(sampleRate, blockFrames);
        // The device that is held alone does not do what is asked and plays as before: WASAPI shared does it.
        const bool stillAlone = alone && output_ != nullptr && output_->Kind() == kind;
        if (!failed || !stillAlone)
            return failed;
        if (Swap(OutputKind::Wasapi, sampleRate, blockFrames))
            return failed;
        RecordSharedStandIn(*failed);
        return std::nullopt;
    }
    if (output_ != nullptr && HasDevices(output_->Kind()) && HasDevices(kind))
        return Swap(kind, sampleRate, blockFrames);

    // Nothing that is heard plays (NoSound, or nothing at all).
    std::optional<std::string> failed = Bring(kind, sampleRate, blockFrames);
    if (!failed || !alone)
        return failed;
    if (Bring(OutputKind::Wasapi, sampleRate, blockFrames))
        return failed;
    RecordSharedStandIn(*failed);
    return std::nullopt;
}

std::optional<std::string> SystemCore::Swap(const OutputKind kind, const std::optional<int> sampleRate,
                                                   const std::uint32_t blockFrames)
{
    std::unique_ptr<IAudioOutput> next = outputs_(kind);
    if (next == nullptr)
        return "The mixer backend has no " + std::string(NameOf(kind)) + " output.";
    const std::optional<std::string> played = device_.empty() ? std::nullopt : std::optional<std::string>(device_);
    const int rateThatPlayed = stream_.sampleRate;
    output_->Stop();
    output_->Close();
    std::optional<std::string> failed = OpenAndStart(*next, chosenDevice_, sampleRate, blockFrames);
    if (!failed)
    {
        output_ = std::move(next);
        waiting_.reset();
        return std::nullopt;
    }
    // The device could not be held alone: the shared output that just let go of it plays what was asked.
    const bool fromShared = kind == OutputKind::WasapiExclusive && output_->Kind() == OutputKind::Wasapi;
    if (fromShared && !OpenAndStart(*output_, chosenDevice_, sampleRate, blockFrames))
    {
        RecordSharedStandIn(*failed);
        return std::nullopt;
    }
    if (const std::optional<std::string> goneToo = OpenAndStart(*output_, played, rateThatPlayed, blockFrames_))
        StandIn(*goneToo);
    return failed;
}

std::optional<std::string> SystemCore::Bring(const OutputKind kind, const std::optional<int> sampleRate,
                                                    const std::uint32_t blockFrames)
{
    const bool waited = waiting_ != nullptr && waiting_->Kind() == kind;
    std::unique_ptr<IAudioOutput> next = waited ? std::move(waiting_) : outputs_(kind);
    if (next == nullptr)
        return "The mixer backend has no " + std::string(NameOf(kind)) + " output.";
    if (std::optional<std::string> failed = TakeOver(*next, sampleRate, blockFrames))
    {
        if (waited)
            waiting_ = std::move(next);
        return failed;
    }
    if (output_ != nullptr)
        output_->Close();
    output_ = std::move(next);
    // Nothing waits for a device once the program's kind of output plays.
    waiting_.reset();
    return std::nullopt;
}

std::optional<std::string> SystemCore::TakeOver(IAudioOutput& next, const std::optional<int> sampleRate,
                                                       const std::uint32_t blockFrames)
{
    std::variant<Opened, std::string> opened = OpenOn(next, chosenDevice_, sampleRate, blockFrames);
    if (std::string* const reason = std::get_if<std::string>(&opened))
        return std::move(*reason);
    Opened& made = std::get<Opened>(opened);
    if (output_ != nullptr)
        output_->Stop();
    if (std::optional<std::string> failed = StartOn(next, made.stream))
    {
        next.Close();
        // Back to the output that was in use; it started on this stream before, so the result needs no second report.
        if (output_ != nullptr)
            static_cast<void>(StartOn(*output_, stream_));
        return failed;
    }
    stream_ = made.stream;
    device_ = std::move(made.device);
    active_ = next.Kind();
    return std::nullopt;
}

std::optional<std::string> SystemCore::Reopen(const std::optional<int> sampleRate, const std::uint32_t blockFrames)
{
    if (output_ == nullptr)
        return "No output is open.";
    const std::optional<std::string> played = device_.empty() ? std::nullopt : std::optional<std::string>(device_);
    const int rateThatPlayed = stream_.sampleRate;
    output_->Stop();
    std::optional<std::string> failed = OpenAndStart(*output_, chosenDevice_, sampleRate, blockFrames);
    if (!failed)
        return std::nullopt;
    if (const std::optional<std::string> goneToo = OpenAndStart(*output_, played, rateThatPlayed, blockFrames_))
        StandIn(*goneToo);
    return failed;
}

std::optional<std::string> SystemCore::Apply(const std::optional<int> sampleRate, const std::uint32_t blockFrames)
{
    const bool stoodIn = !PlaysWanted();
    std::optional<std::string> failed = Use(requested_, sampleRate, blockFrames);
    if (!failed || !stoodIn)
        return failed;
    return Reopen(sampleRate, blockFrames);
}

std::optional<std::string> SystemCore::OpenAndStart(IAudioOutput& output, const std::optional<std::string>& device,
                                                           const std::optional<int> sampleRate, const std::uint32_t blockFrames)
{
    std::variant<Opened, std::string> opened = OpenOn(output, device, sampleRate, blockFrames);
    if (std::string* const reason = std::get_if<std::string>(&opened))
        return std::move(*reason);
    Opened& made = std::get<Opened>(opened);
    if (std::optional<std::string> failed = StartOn(output, made.stream))
    {
        output.Close();
        return failed;
    }
    stream_ = made.stream;
    device_ = std::move(made.device);
    active_ = output.Kind();
    return std::nullopt;
}

void SystemCore::StandIn(const std::string& reason)
{
    records_.push_back("audio: no output opened (" + reason + "); the sound is mixed unheard until one does");
    std::unique_ptr<IAudioOutput> closed = std::move(output_);
    if (HasDevices(closed->Kind()))
        waiting_ = std::move(closed);
    standInTicks_ = TicksNow();
    standInTries_ = 0;
    stream_ = AudioOutputStream{};
    device_.clear();
    active_ = OutputKind::NoSound;
    latencyFrames_.store(0, std::memory_order_relaxed);

    output_ = outputs_(OutputKind::NoSound);
    if (output_ == nullptr)
    {
        records_.push_back("audio: there is no NoSound output to stand in; nothing is mixed");
        return;
    }
    if (const std::optional<std::string> failed = OpenAndStart(*output_, std::nullopt, RateToKeep(), blockFrames_))
    {
        records_.push_back("audio: the NoSound output did not open either (" + *failed + "); nothing is mixed");
        output_.reset();
    }
}

std::optional<std::string> SystemCore::StartOn(IAudioOutput& output, const AudioOutputStream& stream)
{
    AudioMixer& mixer = *mixer_;
    if (mixer.SampleRate() != stream.sampleRate)
    {
        mixer.Configure(stream.sampleRate);
        handover_.Forget();
    }
    const std::int64_t ticksPerSecond = TicksPerSecond();
    ++clockEpoch_;
    handover_.Begin(stream.sampleRate, ticksPerSecond, stream.realTime, stream.ownClock, stream.blockFrames, stream.bufferFrames);
    paces_ = stream.realTime && stream.ownClock;
    if (paces_)
        paced_.Begin(stream.blockFrames, stream.sampleRate);
    pace_.store(1.0, std::memory_order_relaxed);
    waitedFrames_ = 0;
    waitIsShift_ = false;
    streamShifts_ = 0;
    slipRecordTicks_.reset();
    latencyRecordTicks_.reset();
    return output.Start(*this);
}

std::optional<int> SystemCore::RateToKeep() const noexcept
{
    const AudioMixer& mixer = *mixer_;
    return mixer.LiveVoices() > 0 ? std::optional<int>(mixer.SampleRate()) : requestedRate_;
}

void SystemCore::CloseOutput() noexcept
{
    if (output_ != nullptr)
    {
        output_->Stop();
        output_->Close();
    }
    output_.reset();
    waiting_.reset();
    devices_.clear();
    device_.clear();
    chosenDevice_.reset();
    stream_ = AudioOutputStream{};
    active_ = OutputKind::NoSound;
    latencyFrames_.store(0, std::memory_order_relaxed);
    handover_.Forget();
}

SystemCore::Sound* SystemCore::Find(const SoundId sound) noexcept
{
    const bool known = sound.slot < sounds_.size() && sound.generation != 0;
    return known && sounds_[sound.slot].generation == sound.generation && sounds_[sound.slot].source != nullptr
               ? &sounds_[sound.slot]
               : nullptr;
}

std::variant<SoundId, std::string> SystemCore::CreateSound(std::shared_ptr<IMixerSource> source)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    if (source == nullptr)
        return "A sound needs a source.";
    auto free = std::ranges::find(sounds_, nullptr, &Sound::source);
    if (free == sounds_.end())
    {
        if (sounds_.size() >= std::numeric_limits<std::uint32_t>::max())
            return "There are too many sounds.";
        free = sounds_.insert(sounds_.end(), Sound{});
    }
    // A generation the slot never had, and never 0: no id of a sound that was here names this one.
    free->generation = free->generation == std::numeric_limits<std::uint32_t>::max() ? 1 : free->generation + 1;
    free->source = std::move(source);
    return SoundId{static_cast<std::uint32_t>(free - sounds_.begin()), free->generation};
}

std::variant<SoundId, std::string> SystemCore::CreateStream(const PcmStream& stream)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    return CreateSound(streams_.Add(stream));
}

void SystemCore::StopSound(const SoundId sound)
{
    const Sound* const found = Find(sound);
    if (found != nullptr && mixer_ != nullptr)
        StopVoicesOf(found->source.get());
}

void SystemCore::StopVoicesOf(const IMixerSource* const source)
{
    for (const Playing& playing : playing_)
    {
        if (playing.source.get() == source)
            mixer_->StopVoice(playing.voice);
    }
}

void SystemCore::ReleaseSound(const SoundId sound)
{
    StopSound(sound);
    // The voices that still fade out keep the source until Collect has seen them end.
    Sound* const found = Find(sound);
    if (found == nullptr)
        return;
    if (const std::size_t gaps = streams_.Release(found->source.get()); gaps != 0)
        records_.push_back("audio: a stream ran out of samples " + std::to_string(gaps) + " times");
    found->source.reset();
}

std::variant<VoiceId, std::string> SystemCore::Play(const SoundId sound, MixerVoiceStart start)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    const Sound* const found = Find(sound);
    if (found == nullptr)
        return "The sound was released.";
    start.source = found->source.get();
    const bool streamed = streams_.Holds(start.source);
    const bool paused = start.paused;
    start.paused = paused || streamed;
    std::variant<VoiceId, std::string> started = mixer_->StartVoice(start);
    const VoiceId* const voice = std::get_if<VoiceId>(&started);
    if (voice == nullptr)
        return started;
    // A stream has one voice. The one before ends only now: a refused start leaves it alone.
    if (streamed)
        StopVoicesOf(start.source);
    // The slot's earlier voice has ended and was collected, or the mixer would not have given the slot out.
    if (voice->slot < playing_.size())
        playing_[voice->slot] = Playing{*voice, found->source};
    if (streamed)
        streams_.Started(*mixer_, start.source, *voice, start.startFrame, paused);
    return started;
}

std::variant<VoiceId, std::string> SystemCore::Restart(const VoiceId voice, MixerVoiceStart start)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    // A voice this core did not start is not live, and the mixer refuses it whatever source the start names.
    const bool known = voice.slot < playing_.size() && playing_[voice.slot].voice == voice;
    if (known)
        start.source = playing_[voice.slot].source.get();
    const bool streamed = known && streams_.Holds(start.source);
    const bool paused = start.paused;
    start.paused = paused || streamed;
    std::variant<VoiceId, std::string> restarted = mixer_->RestartVoice(voice, start);
    const VoiceId* const next = std::get_if<VoiceId>(&restarted);
    if (!known || next == nullptr)
        return restarted;
    // Another voice of the stream plays when this one was fading out for it. The id held for this one is stale by now.
    if (streamed)
        StopVoicesOf(start.source);
    playing_[voice.slot].voice = *next;
    if (streamed)
        streams_.Started(*mixer_, start.source, *next, start.startFrame, paused);
    return restarted;
}

std::optional<std::string> SystemCore::SetPaused(const VoiceId voice, const bool paused)
{
    if (mixer_ == nullptr)
        return std::string(SystemStoppedMessage);
    return streams_.KeepPaused(voice, paused) ? std::nullopt : mixer_->SetVoicePaused(voice, paused);
}

Readiness SystemCore::VoiceReadiness(const VoiceId voice)
{
    return streams_.ReadinessOf(voice);
}

void SystemCore::Collect()
{
    mixer_->Collect();
    for (Playing& playing : playing_)
    {
        if (playing.source != nullptr && !mixer_->IsVoiceLive(playing.voice))
            playing.source.reset();
    }
}
} // namespace PhantomAudio
