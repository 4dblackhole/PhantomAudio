#pragma once

// Audio feature: plays the mix through WASAPI in shared mode, together with every other program.

#include "Output/AudioOutput.h"

#include <memory>


namespace PhantomAudio
{
// The Client thread must have entered a COM apartment. Device 0 of the list is the system's default device. The block
// length asked for is the choice of buffer: shorter than the device's normal period (usually 10 ms) opens the smallest
// buffer the driver allows that holds it, 0 or a longer one the normal buffer. What Open returns is what was opened.
class WasapiSharedOutput final : public IAudioOutput
{
public:
    WasapiSharedOutput();
    ~WasapiSharedOutput() override;
    WasapiSharedOutput(const WasapiSharedOutput&) = delete;
    WasapiSharedOutput& operator=(const WasapiSharedOutput&) = delete;

    [[nodiscard]] AudioOutputBackend Kind() const noexcept override { return AudioOutputBackend::Wasapi; }
    [[nodiscard]] std::variant<std::vector<AudioDeviceInfo>, std::string> Devices() override;
    [[nodiscard]] std::variant<AudioOutputStream, std::string> Open(const AudioOutputRequest& request) override;
    [[nodiscard]] std::optional<std::string> Start(IAudioOutputSource& source) override;
    [[nodiscard]] AudioOutputChanges Update() override;
    void Stop() noexcept override;
    void Close() noexcept override;

private:
    struct State;
    // The device list and the open stream, behind a pointer so that this header shows no Windows type.
    std::unique_ptr<State> state_;
};

} // namespace PhantomAudio
