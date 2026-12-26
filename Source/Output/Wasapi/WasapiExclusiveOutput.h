#pragma once

// Audio feature: plays the mix through WASAPI in exclusive mode: the device plays this stream alone, nobody else's.

#include "Output/AudioOutput.h"

#include <memory>


namespace PhantomAudio
{
// The program's thread must have entered a COM apartment. Device 0 of the list is the system's default device. While the
// stream is open no other program is heard on the device, and Windows' own volume for this program does not reach it.
// A block is one period of the device: 0 opens its default period, a shorter block than its least period the least,
// a longer one than the default the default. What Open returns is what was opened.
class WasapiExclusiveOutput final : public IAudioOutput
{
public:
    WasapiExclusiveOutput();
    ~WasapiExclusiveOutput() override;
    WasapiExclusiveOutput(const WasapiExclusiveOutput&) = delete;
    WasapiExclusiveOutput& operator=(const WasapiExclusiveOutput&) = delete;

    [[nodiscard]] OutputKind Kind() const noexcept override { return OutputKind::WasapiExclusive; }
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
