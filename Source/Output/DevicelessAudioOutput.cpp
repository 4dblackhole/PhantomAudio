#include "Output/AudioOutput.h"

#include "Output/AudioOutputPacer.h"
#include "Support/UniqueHandle.h"

#include <Windows.h>

#include <algorithm>
#include <thread>
#include <vector>

// The two outputs without a device. Offline mixes one block per Update on the thread that calls it. NoSound mixes on
// a thread of its own at the pace of a clock, as a device would ask it to.

namespace PhantomAudio
{
namespace
{
    // The rate of an output without a device when none is asked for.
    constexpr int DefaultSampleRate = 48000;
    // Offline's block when none is asked for.
    constexpr std::uint32_t DefaultOfflineBlockFrames = 256;
    // NoSound's block when none is asked for is this part of a second, and its buffer this many blocks or this part
    // of a second, whichever is longer.
    constexpr int NoSoundBlocksPerSecond = 100;
    constexpr std::uint32_t NoSoundBufferBlocks = 4;
    constexpr int NoSoundBuffersPerSecond = 10;
    constexpr int MillisecondsPerSecond = 1000;

    [[nodiscard]] std::int64_t CounterTicks() noexcept
    {
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        return counter.QuadPart;
    }

    [[nodiscard]] std::int64_t CounterFrequency() noexcept
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart;
    }

    class OfflineAudioOutput final : public IAudioOutput
    {
    public:
        ~OfflineAudioOutput() override { Close(); }

        OutputKind Kind() const noexcept override { return OutputKind::Offline; }
        std::variant<std::vector<AudioDeviceInfo>, std::string> Devices() override { return std::vector<AudioDeviceInfo>{}; }

        std::variant<AudioOutputStream, std::string> Open(const AudioOutputRequest& request) override
        {
            Close();
            const int sampleRate = request.sampleRate.value_or(DefaultSampleRate);
            if (sampleRate <= 0)
                return "An output needs a sample rate above 0.";
            blockFrames_ = request.blockFrames != 0 ? request.blockFrames : DefaultOfflineBlockFrames;
            samples_.assign(static_cast<std::size_t>(blockFrames_) * AudioOutputChannels, 0.0F);
            return AudioOutputStream{.sampleRate = sampleRate,
                                     .blockFrames = blockFrames_,
                                     .bufferFrames = 0,
                                     .deviceIndex = std::nullopt,
                                     .realTime = false,
                                     .ownBlockFrames = DefaultOfflineBlockFrames,
                                     .blockLengths = AudioBlockLengths::Any()};
        }

        std::optional<std::string> Start(IAudioOutputSource& source) override
        {
            if (samples_.empty())
                return "The output is not open.";
            source_ = &source;
            return std::nullopt;
        }

        AudioOutputChanges Update() override
        {
            if (source_ != nullptr)
            {
                AudioOutputBlock block;
                block.samples = samples_;
                block.frames = blockFrames_;
                block.performanceCounterTicks = CounterTicks();
                source_->Render(block);
            }
            return {};
        }

        void Stop() noexcept override { source_ = nullptr; }

        void Close() noexcept override
        {
            Stop();
            samples_.clear();
        }

    private:
        // Borrowed from Start until Stop or Close, as IAudioOutput::Start says.
        IAudioOutputSource* source_{}; // style-allow(raw-pointer-member): an interface without a borrow anchor
        std::uint32_t blockFrames_{};
        // The block handed to the source; empty while closed.
        std::vector<float> samples_;
    };

    class NoSoundAudioOutput final : public IAudioOutput
    {
    public:
        ~NoSoundAudioOutput() override { Close(); }

        OutputKind Kind() const noexcept override { return OutputKind::NoSound; }
        std::variant<std::vector<AudioDeviceInfo>, std::string> Devices() override { return std::vector<AudioDeviceInfo>{}; }

        std::variant<AudioOutputStream, std::string> Open(const AudioOutputRequest& request) override
        {
            Close();
            const int sampleRate = request.sampleRate.value_or(DefaultSampleRate);
            if (sampleRate <= 0)
                return "An output needs a sample rate above 0.";
            sampleRate_ = sampleRate;
            const auto ownBlock = static_cast<std::uint32_t>(std::max(1, sampleRate / NoSoundBlocksPerSecond));
            blockFrames_ = request.blockFrames != 0 ? request.blockFrames : ownBlock;
            bufferFrames_ = std::max(blockFrames_ * NoSoundBufferBlocks, static_cast<std::uint32_t>(sampleRate / NoSoundBuffersPerSecond));
            samples_.assign(static_cast<std::size_t>(blockFrames_) * AudioOutputChannels, 0.0F);
            return AudioOutputStream{.sampleRate = sampleRate,
                                     .blockFrames = blockFrames_,
                                     .bufferFrames = bufferFrames_,
                                     .deviceIndex = std::nullopt,
                                     .ownBlockFrames = ownBlock,
                                     .blockLengths = AudioBlockLengths::Any()};
        }

        std::optional<std::string> Start(IAudioOutputSource& source) override
        {
            if (samples_.empty())
                return "The output is not open.";
            Stop();
            stop_.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!stop_)
                return "The output could not create its stop event.";
            thread_ = std::thread([this, &source] { Run(source); });
            return std::nullopt;
        }

        AudioOutputChanges Update() override { return {}; }

        void Stop() noexcept override
        {
            if (!thread_.joinable())
                return;
            SetEvent(stop_.Get());
            thread_.join();
            stop_.Reset();
        }

        void Close() noexcept override
        {
            Stop();
            samples_.clear();
        }

    private:
        // The output's thread: wakes every block's length and renders what the pacer says a device would take.
        void Run(IAudioOutputSource& source) noexcept
        {
            AudioOutputPacer pacer;
            // The device starts to play at the first wake: the time before it is no standstill, and the first block
            // of a stream reports none.
            bool playing = false;
            const auto period = static_cast<DWORD>(std::max<std::uint64_t>(
                1, static_cast<std::uint64_t>(blockFrames_) * MillisecondsPerSecond / static_cast<std::uint64_t>(sampleRate_)));
            while (WaitForSingleObject(stop_.Get(), period) == WAIT_TIMEOUT)
            {
                AudioOutputBlock block;
                block.samples = samples_;
                block.frames = blockFrames_;
                block.performanceCounterTicks = CounterTicks();
                if (!playing)
                    pacer.Reset(sampleRate_, blockFrames_, bufferFrames_, block.performanceCounterTicks, CounterFrequency());
                playing = true;
                const AudioOutputPacer::Wake wake = pacer.Advance(block.performanceCounterTicks);
                block.skippedFrames = wake.skippedFrames;
                block.latencyFrames = wake.queuedFrames;
                for (std::uint32_t rendered = 0; rendered < wake.blocks; ++rendered)
                {
                    source.Render(block);
                    block.skippedFrames = 0;
                    block.latencyFrames += blockFrames_;
                }
            }
        }

        int sampleRate_{};
        std::uint32_t blockFrames_{};
        std::uint32_t bufferFrames_{};
        // The block handed to the source; empty while closed. Only the output's thread writes it while it runs.
        std::vector<float> samples_;
        // Signalled to end the thread.
        UniqueHandle stop_;
        std::thread thread_;
    };
}

std::unique_ptr<IAudioOutput> CreateOfflineAudioOutput()
{
    return std::make_unique<OfflineAudioOutput>();
}

std::unique_ptr<IAudioOutput> CreateNoSoundAudioOutput()
{
    return std::make_unique<NoSoundAudioOutput>();
}

} // namespace PhantomAudio
