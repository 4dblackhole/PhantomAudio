#pragma once

// Audio feature: one WASAPI exclusive stream on one device and the thread that fills its buffer.

#include "Output/AudioOutput.h"
#include "Output/Wasapi/DeviceSampleWriter.h"
#include "Output/Wasapi/ExclusiveBufferTimeline.h"
#include "Support/UniqueHandle.h"

#include <Windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <variant>
#include <vector>


namespace PhantomAudio
{
class WasapiExclusiveStream final
{
public:
    // What Open made; the constructor takes it over.
    struct Parts
    {
        // Windows shares its audio objects by reference count; here nobody else keeps them.
        Microsoft::WRL::ComPtr<IAudioClient> client;
        Microsoft::WRL::ComPtr<IAudioRenderClient> render;
        Microsoft::WRL::ComPtr<IAudioClock> clock;
        // Signalled by the device whenever it began to play a buffer and the other one is free.
        UniqueHandle tick;
        // Signalled by Stop.
        UniqueHandle stop;
        DeviceSampleWriter writer;
        ExclusiveBufferClock period;
        // IAudioClock positions per second.
        std::uint64_t clockFrequency{};
        // The block of the device's default period, and the lengths that open as asked for: from its least period to
        // its default one.
        std::uint32_t ownBlockFrames{};
        AudioBlockLengths blockLengths;
    };

    // Opens a stream that holds the device alone, without playing. The stream plays at `sampleRate` (empty: the rate
    // the device runs at for everybody) in the first format the device takes (ExclusiveFormatCandidates); nothing is
    // converted. One block is one period of the device (ExclusivePeriodUnits). The reason when the device cannot be
    // held: its settings forbid it, somebody else holds it, or it takes no format at that rate.
    [[nodiscard]] static std::variant<std::unique_ptr<WasapiExclusiveStream>, std::string> Open(
        IMMDevice& device, std::optional<int> sampleRate, std::uint32_t blockFrames);

    explicit WasapiExclusiveStream(Parts parts);
    ~WasapiExclusiveStream();
    WasapiExclusiveStream(const WasapiExclusiveStream&) = delete;
    WasapiExclusiveStream& operator=(const WasapiExclusiveStream&) = delete;

    [[nodiscard]] int SampleRate() const noexcept { return parts_.period.sampleRate; }
    [[nodiscard]] std::uint32_t BlockFrames() const noexcept { return parts_.period.blockFrames; }
    [[nodiscard]] std::uint32_t OwnBlockFrames() const noexcept { return parts_.ownBlockFrames; }
    [[nodiscard]] AudioBlockLengths BlockLengths() const noexcept { return parts_.blockLengths; }

    // `source` is borrowed until Stop returns. The device plays one period of silence first.
    [[nodiscard]] std::optional<std::string> Start(IAudioOutputSource& source);
    void Stop() noexcept;
    // Why the stream ended by itself, once.
    [[nodiscard]] std::optional<std::string> TakeLost();

private:
    // The stream's thread.
    void Run(IAudioOutputSource& source) noexcept;
    enum class Wake
    {
        Stop,
        // The device signalled a free buffer.
        Tick,
        // No signal in a long while.
        Silent,
    };
    [[nodiscard]] Wake Wait() const noexcept;
    [[nodiscard]] HRESULT Fill(IAudioOutputSource& source) noexcept;
    void ReadPosition() noexcept;
    // One period of silence, so the device has something to play while the first block is mixed.
    [[nodiscard]] HRESULT WriteSilence() noexcept;

    Parts parts_;
    ExclusiveBufferTimeline timeline_;
    // One block as the source mixes it.
    std::vector<float> mix_;
    // The call that ended the stream; S_OK while it runs. Set by the thread, taken by the program's thread.
    std::atomic<HRESULT> lost_{S_OK};
    // Declared last: it uses everything above.
    std::jthread thread_;
};

} // namespace PhantomAudio
