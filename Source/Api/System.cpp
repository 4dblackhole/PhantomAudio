#include "PhantomAudio.h"

#include "System/MemorySource.h"
#include "System/SystemCore.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace PhantomAudio
{
namespace
{
    [[nodiscard]] std::optional<std::uint64_t> ClockOf(const std::uint64_t clock) noexcept
    {
        return clock == NoClock ? std::nullopt : std::optional<std::uint64_t>(clock);
    }

    [[nodiscard]] MixerVoiceStart StartOf(const VoiceStart& start) noexcept
    {
        MixerVoiceStart made;
        made.bus = start.bus;
        made.volume = start.volume;
        made.pitch = start.pitch;
        made.paused = start.paused;
        made.startClock = ClockOf(start.startClock);
        made.endClock = ClockOf(start.endClock);
        made.startFrame = start.startFrame;
        return made;
    }
} // namespace

// The inside, and the text of the failure answered last: Result and Made point into it.
struct System::State
{
    SystemCore core{&CreateAudioOutput};
    std::string failure;

    [[nodiscard]] Result Answer(std::optional<std::string> failed)
    {
        if (!failed)
            return {};
        failure = std::move(*failed);
        return {failure.c_str()};
    }

    template <class Id>
    [[nodiscard]] Made<Id> Answer(std::variant<Id, std::string> made)
    {
        if (const Id* const id = std::get_if<Id>(&made))
            return {*id, nullptr};
        failure = std::move(std::get<std::string>(made));
        return {Id{}, failure.c_str()};
    }

    [[nodiscard]] Result Stopped() { return Answer(std::string(SystemStoppedMessage)); }
};

// style-allow(raw-new): the public header names no std type, so it cannot hold a unique_ptr; ~System deletes it
System::System() : state_(new State) {}

System::~System()
{
    delete state_;
}

Result System::Start(const Config& config)
{
    SystemSettings settings;
    settings.output = config.output;
    settings.device = config.device == NoDevice ? std::nullopt : std::optional<int>(config.device);
    settings.sampleRate = config.sampleRate == DeviceRate ? std::nullopt : std::optional<int>(config.sampleRate);
    settings.blockFrames = config.blockFrames;
    settings.correctsDrift = config.correctsDrift;
    settings.limits = config.limits;
    settings.observer = config.observer;
    settings.observerContext = config.observerContext;
    return state_->Answer(state_->core.Start(settings));
}

void System::Shutdown() noexcept
{
    state_->core.Shutdown();
}

bool System::Running() const noexcept
{
    return state_->core.Running();
}

void System::Update()
{
    state_->core.Update();
}

void System::TakeRecords(const RecordSink sink, void* const context)
{
    const std::vector<std::string> records = state_->core.TakeRecords();
    if (sink == nullptr)
        return;
    for (const std::string& record : records)
        sink(context, record.c_str());
}

OutputKind System::RequestedOutput() const noexcept
{
    return state_->core.RequestedOutput();
}

StreamInfo System::Stream() const noexcept
{
    const AudioOutputStream& stream = state_->core.Stream();
    return StreamInfo{.kind = state_->core.ActiveOutput(),
                      .device = stream.deviceIndex.value_or(NoDevice),
                      .sampleRate = stream.sampleRate,
                      .blockFrames = stream.blockFrames,
                      .bufferFrames = stream.bufferFrames,
                      .realTime = stream.realTime,
                      .deviceBlockFrames = stream.ownBlockFrames,
                      .leastBlockFrames = stream.blockLengths.least,
                      .mostBlockFrames = stream.blockLengths.most,
                      .blockStepFrames = stream.blockLengths.step};
}

Result System::SetOutput(const OutputKind kind)
{
    return state_->Answer(state_->core.SetOutput(kind));
}

Result System::SetExclusiveHeld(const bool held)
{
    return state_->Answer(state_->core.SetExclusiveHeld(held));
}

bool System::ExclusiveHeld() const noexcept
{
    return state_->core.ExclusiveHeld();
}

int System::DeviceCount() const noexcept
{
    return static_cast<int>(state_->core.Devices().size());
}

DeviceInfo System::Device(const int index) const noexcept
{
    const std::vector<AudioDeviceInfo>& devices = state_->core.Devices();
    if (index < 0 || static_cast<std::size_t>(index) >= devices.size())
        return {};
    const AudioDeviceInfo& device = devices[static_cast<std::size_t>(index)];
    return DeviceInfo{.kind = device.backend,
                      .index = device.driverIndex,
                      .name = device.name.c_str(),
                      .sampleRate = device.sampleRate,
                      .channels = device.speakerChannels};
}

Result System::SetDevice(const int index)
{
    return state_->Answer(index == NoDevice ? state_->core.FollowDefaultDevice() : state_->core.SetDevice(index));
}

int System::RequestedSampleRate() const noexcept
{
    return state_->core.RequestedSampleRate().value_or(DeviceRate);
}

Result System::SetSampleRate(const int sampleRate)
{
    return state_->Answer(state_->core.SetSampleRate(sampleRate));
}

Result System::SetBlockFrames(const std::uint32_t blockFrames)
{
    return state_->Answer(state_->core.SetBlockFrames(blockFrames));
}

void System::SetCorrectsDrift(const bool corrects) noexcept
{
    state_->core.SetCorrectsDrift(corrects);
}

bool System::CorrectsDrift() const noexcept
{
    return state_->core.CorrectsDrift();
}

std::uint64_t System::Clock() const noexcept
{
    return state_->core.Clock();
}

std::uint32_t System::OutputLatencyFrames() const noexcept
{
    return state_->core.OutputLatencyFrames();
}

std::uint64_t System::ClockEpoch() const noexcept
{
    return state_->core.ClockEpoch();
}

Made<SoundId> System::CreateSound(const PcmMemory& pcm)
{
    if (std::optional<std::string> invalid = CheckPcmMemory(pcm))
        return state_->Answer(std::variant<SoundId, std::string>(std::move(*invalid)));
    if (!state_->core.Running())
        return state_->Answer(std::variant<SoundId, std::string>(std::string(SystemStoppedMessage)));
    return state_->Answer(state_->core.CreateSound(std::make_shared<MemorySource>(pcm)));
}

void System::ReleaseSound(const SoundId sound)
{
    state_->core.ReleaseSound(sound);
}

Made<SoundId> System::CreateStream(const PcmStream& stream)
{
    if (std::optional<std::string> invalid = CheckPcmStream(stream))
        return state_->Answer(std::variant<SoundId, std::string>(std::move(*invalid)));
    return state_->Answer(state_->core.CreateStream(stream));
}

Made<VoiceId> System::Play(const SoundId sound, const VoiceStart& start)
{
    return state_->Answer(state_->core.Play(sound, StartOf(start)));
}

Made<VoiceId> System::Restart(const VoiceId voice, const VoiceStart& start)
{
    return state_->Answer(state_->core.Restart(voice, StartOf(start)));
}

void System::Stop(const VoiceId voice)
{
    if (AudioMixer* const mixer = state_->core.Mixer())
        mixer->StopVoice(voice);
}

Result System::SetPaused(const VoiceId voice, const bool paused)
{
    return state_->core.Running() ? state_->Answer(state_->core.SetPaused(voice, paused)) : state_->Stopped();
}

Result System::SetVolume(const VoiceId voice, const float volume)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->SetVoiceVolume(voice, volume)) : state_->Stopped();
}

Result System::SetPitch(const VoiceId voice, const float pitch)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->SetVoicePitch(voice, pitch)) : state_->Stopped();
}

Result System::SetDelay(const VoiceId voice, const std::uint64_t startClock, const std::uint64_t endClock)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->SetVoiceDelay(voice, startClock, ClockOf(endClock))) : state_->Stopped();
}

bool System::IsPlaying(const VoiceId voice) const noexcept
{
    const AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr && mixer->IsVoiceLive(voice);
}

Readiness System::VoiceReadiness(const VoiceId voice)
{
    return state_->core.VoiceReadiness(voice);
}

std::uint32_t System::LiveVoices() const noexcept
{
    const AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? static_cast<std::uint32_t>(mixer->LiveVoices()) : 0;
}

Made<BusId> System::CreateBus(const BusId parent)
{
    AudioMixer* const mixer = state_->core.Mixer();
    if (mixer == nullptr)
        return state_->Answer(std::variant<BusId, std::string>(std::string(SystemStoppedMessage)));
    return state_->Answer(mixer->CreateBus(parent));
}

void System::DestroyBus(const BusId bus)
{
    if (AudioMixer* const mixer = state_->core.Mixer())
        mixer->DestroyBus(bus);
}

Result System::SetBusVolume(const BusId bus, const float volume)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->SetBusVolume(bus, volume)) : state_->Stopped();
}

Result System::SetBusPitch(const BusId bus, const float pitch)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->SetBusPitch(bus, pitch)) : state_->Stopped();
}

Result System::SetBusMuted(const BusId bus, const bool muted)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->SetBusMuted(bus, muted)) : state_->Stopped();
}

Result System::AddBusFadePoint(const BusId bus, const std::uint64_t clock, const float volume, const bool ramp)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->AddBusFadePoint(bus, clock, volume, ramp)) : state_->Stopped();
}

Result System::ClearBusFadePoints(const BusId bus, const std::uint64_t beginClock, const std::uint64_t endClock)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->ClearBusFadePoints(bus, beginClock, endClock)) : state_->Stopped();
}

Made<EffectId> System::AddEffect(const BusId bus, const EffectKind kind)
{
    AudioMixer* const mixer = state_->core.Mixer();
    if (mixer == nullptr)
        return state_->Answer(std::variant<EffectId, std::string>(std::string(SystemStoppedMessage)));
    return state_->Answer(mixer->AddEffect(bus, kind));
}

void System::RemoveEffect(const EffectId effect)
{
    if (AudioMixer* const mixer = state_->core.Mixer())
        mixer->RemoveEffect(effect);
}

Result System::SetEffectBypassed(const EffectId effect, const bool bypassed)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->SetEffectBypassed(effect, bypassed)) : state_->Stopped();
}

Result System::SetEffectParameter(const EffectId effect, const EffectParameter parameter, const float value)
{
    AudioMixer* const mixer = state_->core.Mixer();
    return mixer != nullptr ? state_->Answer(mixer->SetEffectParameter(effect, parameter, value)) : state_->Stopped();
}
} // namespace PhantomAudio
