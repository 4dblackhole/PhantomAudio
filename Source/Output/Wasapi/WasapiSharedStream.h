#pragma once

// Audio feature: one open WASAPI shared stream and the thread that keeps its buffer full.

#include "Output/AudioOutput.h"
#include "Output/Wasapi/DeviceSampleWriter.h"
#include "Output/Wasapi/SharedBufferTimeline.h"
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
class WasapiSharedStream final
{
public:
    // What Open made; the constructor takes it over.
    struct Parts
    {
        // Windows shares its audio objects by reference count; here nobody else keeps them.
        Microsoft::WRL::ComPtr<IAudioClient> client;
        Microsoft::WRL::ComPtr<IAudioRenderClient> render;
        Microsoft::WRL::ComPtr<IAudioClock> clock;
        // Signalled by Windows after each tick of its audio engine.
        UniqueHandle tick;
        // Signalled by Stop.
        UniqueHandle stop;
        DeviceSampleWriter writer;
        SharedBufferPeriod period;
        // IAudioClock positions per second.
        std::uint64_t clockFrequency{};
        std::uint32_t blockFrames{};
        std::uint32_t bufferFrames{};
        // The block of the normal buffer, and the lengths that open as asked for: the small buffer's periods and the
        // normal one. Frames of the stream.
        std::uint32_t ownBlockFrames{};
        AudioBlockLengths blockLengths;
    };

    // Opens a stream on the device without playing. Another rate than the device's own is converted by Windows. A
    // block shorter than the device's normal period asks for the small buffer (IAudioClient3), which only some
    // drivers have and which takes no conversion; without it the stream opens with the normal buffer.
    [[nodiscard]] static std::variant<std::unique_ptr<WasapiSharedStream>, std::string> Open(
        IMMDevice& device, std::optional<int> sampleRate, std::uint32_t blockFrames);

    explicit WasapiSharedStream(Parts parts);
    ~WasapiSharedStream();
    WasapiSharedStream(const WasapiSharedStream&) = delete;
    WasapiSharedStream& operator=(const WasapiSharedStream&) = delete;

    [[nodiscard]] int SampleRate() const noexcept { return parts_.period.streamRate; }
    [[nodiscard]] std::uint32_t BlockFrames() const noexcept { return parts_.blockFrames; }
    [[nodiscard]] std::uint32_t BufferFrames() const noexcept { return parts_.bufferFrames; }
    [[nodiscard]] std::uint32_t OwnBlockFrames() const noexcept { return parts_.ownBlockFrames; }
    [[nodiscard]] AudioBlockLengths BlockLengths() const noexcept { return parts_.blockLengths; }

    // `source` is borrowed until Stop returns. The stream is not playing yet.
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
        // The tick came while the thread waited for it.
        Tick,
        // The tick was signalled some time ago, or did not come in a long while.
        Late,
    };
    [[nodiscard]] Wake Wait() const noexcept;
    [[nodiscard]] HRESULT Fill(IAudioOutputSource& source, bool woken) noexcept;
    // Reads how much is in the buffer, once it is clear on which side of a tick the next write falls.
    [[nodiscard]] HRESULT Observe(bool woken, std::uint32_t& bufferedFrames) noexcept;
    // In QPC ticks: a longer look at the stream was interrupted.
    [[nodiscard]] std::int64_t LongestRead() const noexcept;
    void ReadPosition() noexcept;
    [[nodiscard]] HRESULT Write(std::span<const float> samples, std::uint32_t frames) noexcept;

    Parts parts_;
    SharedBufferTimeline timeline_;
    // One block as the source mixes it.
    std::vector<float> mix_;
    // The call that ended the stream; S_OK while it runs. Set by the thread, taken by the program's thread.
    std::atomic<HRESULT> lost_{S_OK};
    // Declared last: it uses everything above.
    std::jthread thread_;
};

} // namespace PhantomAudio
