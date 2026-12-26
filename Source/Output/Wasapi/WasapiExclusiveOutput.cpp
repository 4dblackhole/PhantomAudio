#include "Output/Wasapi/WasapiExclusiveOutput.h"
#include "Support/ContractFailure.h"
#include "Output/Wasapi/WasapiDevices.h"
#include "Output/Wasapi/WasapiExclusiveStream.h"

#include <utility>


namespace PhantomAudio
{
struct WasapiExclusiveOutput::State
{
    WasapiDevices devices;
    // Null while no device is held.
    std::unique_ptr<WasapiExclusiveStream> stream;
};

WasapiExclusiveOutput::WasapiExclusiveOutput() : state_(std::make_unique<State>()) {}

WasapiExclusiveOutput::~WasapiExclusiveOutput() = default;

std::variant<std::vector<AudioDeviceInfo>, std::string> WasapiExclusiveOutput::Devices()
{
    return state_->devices.List();
}

std::variant<AudioOutputStream, std::string> WasapiExclusiveOutput::Open(const AudioOutputRequest& request)
{
    Close();
    auto found = state_->devices.Find(request.deviceIndex);
    if (auto* const failed = std::get_if<std::string>(&found))
        return std::move(*failed);
    const auto& [device, index] = std::get<WasapiDevice>(found);
    auto opened = WasapiExclusiveStream::Open(*device.Get(), request.sampleRate, request.blockFrames);
    if (auto* const failed = std::get_if<std::string>(&opened))
        return std::move(*failed);
    state_->stream = std::move(std::get<std::unique_ptr<WasapiExclusiveStream>>(opened));
    // One period is what a wake writes and all the device keeps ahead: the first wake writes no more than the others.
    return AudioOutputStream{.sampleRate = state_->stream->SampleRate(),
                             .blockFrames = state_->stream->BlockFrames(),
                             .bufferFrames = state_->stream->BlockFrames(),
                             .deviceIndex = index,
                             .realTime = true,
                             .ownClock = true,
                             .ownBlockFrames = state_->stream->OwnBlockFrames(),
                             .blockLengths = state_->stream->BlockLengths()};
}

std::optional<std::string> WasapiExclusiveOutput::Start(IAudioOutputSource& source)
{
    if (!state_->stream)
        FailContract("An audio output is started before it is opened.");
    return state_->stream->Start(source);
}

AudioOutputChanges WasapiExclusiveOutput::Update()
{
    AudioOutputChanges changes{.devicesChanged = state_->devices.TakeChanged()};
    if (state_->stream)
        changes.lost = state_->stream->TakeLost();
    return changes;
}

void WasapiExclusiveOutput::Stop() noexcept
{
    if (state_->stream)
        state_->stream->Stop();
}

void WasapiExclusiveOutput::Close() noexcept
{
    state_->stream.reset();
}

} // namespace PhantomAudio
