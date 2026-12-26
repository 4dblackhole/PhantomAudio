#include "Output/Wasapi/WasapiSharedOutput.h"
#include "Support/ContractFailure.h"
#include "Output/Wasapi/WasapiDevices.h"
#include "Output/Wasapi/WasapiSharedStream.h"

#include <utility>


namespace PhantomAudio
{
struct WasapiSharedOutput::State
{
    WasapiDevices devices;
    // Null while no device is open.
    std::unique_ptr<WasapiSharedStream> stream;
};

WasapiSharedOutput::WasapiSharedOutput() : state_(std::make_unique<State>()) {}

WasapiSharedOutput::~WasapiSharedOutput() = default;

std::variant<std::vector<AudioDeviceInfo>, std::string> WasapiSharedOutput::Devices()
{
    return state_->devices.List();
}

std::variant<AudioOutputStream, std::string> WasapiSharedOutput::Open(const AudioOutputRequest& request)
{
    Close();
    auto found = state_->devices.Find(request.deviceIndex);
    if (auto* const failed = std::get_if<std::string>(&found))
        return std::move(*failed);
    const auto& [device, index] = std::get<WasapiDevice>(found);
    auto opened = WasapiSharedStream::Open(*device.Get(), request.sampleRate, request.blockFrames);
    if (auto* const failed = std::get_if<std::string>(&opened))
        return std::move(*failed);
    state_->stream = std::move(std::get<std::unique_ptr<WasapiSharedStream>>(opened));
    return AudioOutputStream{.sampleRate = state_->stream->SampleRate(),
                             .blockFrames = state_->stream->BlockFrames(),
                             .bufferFrames = state_->stream->BufferFrames(),
                             .deviceIndex = index,
                             .realTime = true,
                             .ownClock = true,
                             .ownBlockFrames = state_->stream->OwnBlockFrames(),
                             .blockLengths = state_->stream->BlockLengths()};
}

std::optional<std::string> WasapiSharedOutput::Start(IAudioOutputSource& source)
{
    if (!state_->stream)
        FailContract("An audio output is started before it is opened.");
    return state_->stream->Start(source);
}

AudioOutputChanges WasapiSharedOutput::Update()
{
    AudioOutputChanges changes{.devicesChanged = state_->devices.TakeChanged()};
    if (state_->stream)
        changes.lost = state_->stream->TakeLost();
    return changes;
}

void WasapiSharedOutput::Stop() noexcept
{
    if (state_->stream)
        state_->stream->Stop();
}

void WasapiSharedOutput::Close() noexcept
{
    state_->stream.reset();
}

} // namespace PhantomAudio
