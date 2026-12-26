#include "Output/Wasapi/WasapiSharedStream.h"
#include "Support/ContractFailure.h"
#include "Output/Wasapi/WasapiError.h"
#include "Support/ComApartment.h"

#include <avrt.h>
#include <ksmedia.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <system_error>
#include <utility>

#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "ole32.lib")

namespace PhantomAudio
{
namespace
{
    using Microsoft::WRL::ComPtr;

    // Windows gives durations and position times in units of 100 ns.
    constexpr std::int64_t TimeUnitsPerSecond = 10'000'000;
    // How long the thread waits for a tick before it asks the device whether it is still there: a removed device
    // stops signalling.
    constexpr DWORD TickTimeoutMilliseconds = 200;
    // Reading the buffer's length or the position takes microseconds. What took longer than this does not belong to
    // one time: the length is read again, so many times at most, and the position waits for the next wake.
    constexpr std::int64_t ReadsPerSecond = 5'000;
    constexpr int MostBufferReads = 10;

    struct FreeTaskMemory
    {
        void operator()(void* const memory) const noexcept { CoTaskMemFree(memory); }
    };
    using MixFormat = std::unique_ptr<WAVEFORMATEX, FreeTaskMemory>;

    [[nodiscard]] std::int64_t Now() noexcept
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

    // Puts the thread in Windows' class for audio work, which runs before ordinary threads of every program. Without
    // that service the thread takes the highest ordinary priority.
    class AudioThreadPriority
    {
    public:
        AudioThreadPriority() noexcept
        {
            DWORD task{};
            registration_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
            if (registration_ == nullptr)
                static_cast<void>(SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL));
        }
        ~AudioThreadPriority()
        {
            if (registration_ != nullptr)
                static_cast<void>(AvRevertMmThreadCharacteristics(registration_));
        }
        AudioThreadPriority(const AudioThreadPriority&) = delete;
        AudioThreadPriority& operator=(const AudioThreadPriority&) = delete;

    private:
        HANDLE registration_{};
    };

    // Empty for a format the writer does not know.
    [[nodiscard]] std::optional<DeviceSampleFormat> SampleFormat(const WAVEFORMATEX& format) noexcept
    {
        GUID kind{};
        if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE)
            kind = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format).SubFormat;
        else if (format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
            kind = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        else if (format.wFormatTag == WAVE_FORMAT_PCM)
            kind = KSDATAFORMAT_SUBTYPE_PCM;

        struct KnownEncoding
        {
            GUID kind;
            WORD bits;
            DeviceSampleEncoding encoding;
        };
        static const std::array KnownEncodings{
            KnownEncoding{KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, 32, DeviceSampleEncoding::Float32},
            KnownEncoding{KSDATAFORMAT_SUBTYPE_PCM, 16, DeviceSampleEncoding::Int16},
            KnownEncoding{KSDATAFORMAT_SUBTYPE_PCM, 24, DeviceSampleEncoding::Int24},
            KnownEncoding{KSDATAFORMAT_SUBTYPE_PCM, 32, DeviceSampleEncoding::Int32},
        };
        const auto known = std::ranges::find_if(KnownEncodings, [&](const KnownEncoding& candidate) {
            return IsEqualGUID(candidate.kind, kind) && candidate.bits == format.wBitsPerSample;
        });
        if (known == KnownEncodings.end() || format.nChannels == 0)
            return std::nullopt;
        return DeviceSampleFormat{known->encoding, format.nChannels};
    }

    struct ActivatedClient
    {
        // Shared with nobody; Windows only hands it out by reference count.
        ComPtr<IAudioClient> client;
        MixFormat format;
    };

    // A client can be initialized once, so each way of opening starts with its own.
    [[nodiscard]] std::variant<ActivatedClient, std::string> Activate(IMMDevice& device)
    {
        ActivatedClient activated;
        if (const HRESULT result =
                device.Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(activated.client.ReleaseAndGetAddressOf()));
            FAILED(result))
            return WasapiFailure("open the audio device", result);
        WAVEFORMATEX* format{};
        if (const HRESULT result = activated.client->GetMixFormat(&format); FAILED(result))
            return WasapiFailure("read the audio device's format", result);
        activated.format.reset(format);
        return activated;
    }

    // An initialized client and the frames of one of its periods, at the device's rate.
    struct InitializedClient
    {
        ComPtr<IAudioClient> client; // As ActivatedClient::client.
        MixFormat format;
        int deviceRate{};
        std::uint32_t periodFrames{};
        std::uint32_t periodStep{1};
        // The normal period, and the shortest one the small buffer takes: the normal one again when the device has
        // no small buffer or this stream cannot use it (its rate is converted).
        std::uint32_t normalFrames{};
        std::uint32_t leastFrames{};
    };

    // Empty when the device cannot do it: the normal buffer is opened instead.
    [[nodiscard]] std::optional<InitializedClient> OpenSmallBuffer(IMMDevice& device,
                                                                   const std::optional<int> sampleRate,
                                                                   const std::uint32_t blockFrames)
    {
        auto activated = Activate(device);
        auto* const opened = std::get_if<ActivatedClient>(&activated);
        ComPtr<IAudioClient3> client;
        if (opened == nullptr || FAILED(opened->client.As(&client)))
            return std::nullopt;
        // The small buffer plays only at the device's own rate.
        const int rate = static_cast<int>(opened->format->nSamplesPerSec);
        if (sampleRate && *sampleRate != rate)
            return std::nullopt;
        UINT32 normal{};
        UINT32 step{};
        UINT32 least{};
        UINT32 most{};
        if (FAILED(client->GetSharedModeEnginePeriod(opened->format.get(), &normal, &step, &least, &most)) || step == 0)
            return std::nullopt;
        const UINT32 wholeSteps = (blockFrames + step - 1) / step * step;
        const UINT32 period = std::max(wholeSteps, least);
        if (period >= normal)
            return std::nullopt;
        if (FAILED(client->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, opened->format.get(),
                                                       nullptr)))
            return std::nullopt;
        return InitializedClient{std::move(opened->client), std::move(opened->format), rate, period, step, normal, least};
    }

    [[nodiscard]] std::variant<InitializedClient, std::string> OpenNormalBuffer(IMMDevice& device,
                                                                                const std::optional<int> sampleRate)
    {
        auto activated = Activate(device);
        if (auto* const failed = std::get_if<std::string>(&activated))
            return std::move(*failed);
        auto& [client, format] = std::get<ActivatedClient>(activated);
        const int deviceRate = static_cast<int>(format->nSamplesPerSec);

        REFERENCE_TIME normalPeriod{};
        if (const HRESULT result = client->GetDevicePeriod(&normalPeriod, nullptr); FAILED(result))
            return WasapiFailure("read the audio device's period", result);
        auto period = static_cast<UINT32>((normalPeriod * deviceRate + TimeUnitsPerSecond / 2) / TimeUnitsPerSecond);
        UINT32 step = 1;
        // Stays the normal period when the device has no small buffer.
        UINT32 least = period;
        ComPtr<IAudioClient3> periods;
        if (SUCCEEDED(client.As(&periods)))
        {
            UINT32 normal{};
            UINT32 shortest{};
            UINT32 most{};
            if (FAILED(periods->GetSharedModeEnginePeriod(format.get(), &normal, &step, &shortest, &most)) || step == 0)
                step = 1;
            else
                least = std::min(shortest, period);
        }

        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (sampleRate && *sampleRate != deviceRate)
        {
            // The small buffer takes no conversion.
            least = period;
            flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            format->nSamplesPerSec = static_cast<DWORD>(*sampleRate);
            format->nAvgBytesPerSec = format->nSamplesPerSec * format->nBlockAlign;
        }
        // No duration asks for the smallest buffer that is safe with this period.
        if (const HRESULT result =
                client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, format.get(), nullptr);
            FAILED(result))
            return WasapiFailure("open the audio stream", result);
        return InitializedClient{std::move(client), std::move(format), deviceRate, period, step, period, least};
    }

    // The period the engine runs at now, which another program's small buffer may have made shorter than the one this
    // stream asked for. The stream's timeline follows later changes.
    [[nodiscard]] std::uint32_t CurrentPeriod(const InitializedClient& opened)
    {
        ComPtr<IAudioClient3> client;
        if (FAILED(opened.client.As(&client)))
            return opened.periodFrames;
        WAVEFORMATEX* format{};
        UINT32 frames{};
        const HRESULT result = client->GetCurrentSharedModeEnginePeriod(&format, &frames);
        const MixFormat owned(format);
        return SUCCEEDED(result) && frames > 0 ? frames : opened.periodFrames;
    }

    // Frames of the stream in frames of the device, rounded up.
    [[nodiscard]] std::uint32_t StreamFrames(const std::uint32_t deviceFrames, const int streamRate,
                                             const int deviceRate) noexcept
    {
        const auto scaled = static_cast<std::uint64_t>(deviceFrames) * static_cast<std::uint64_t>(streamRate);
        const auto rate = static_cast<std::uint64_t>(deviceRate);
        return static_cast<std::uint32_t>((scaled + rate - 1) / rate);
    }

    // The lengths that open as asked for: every period of the small buffer and the normal one. Without a small
    // buffer `leastFrames` is the normal period, which leaves that one.
    [[nodiscard]] AudioBlockLengths BlockLengthsOf(const InitializedClient& opened, const int streamRate) noexcept
    {
        if (opened.leastFrames >= opened.normalFrames)
            return AudioBlockLengths::Only(StreamFrames(opened.normalFrames, streamRate, opened.deviceRate));
        // The small buffer plays at the device's own rate, so these are frames of the stream as well.
        return AudioBlockLengths{opened.leastFrames, opened.normalFrames, opened.periodStep};
    }
}

std::variant<std::unique_ptr<WasapiSharedStream>, std::string> WasapiSharedStream::Open(
    IMMDevice& device, const std::optional<int> sampleRate, const std::uint32_t blockFrames)
{
    std::optional<InitializedClient> opened;
    if (blockFrames > 0)
        opened = OpenSmallBuffer(device, sampleRate, blockFrames);
    if (!opened)
    {
        auto normal = OpenNormalBuffer(device, sampleRate);
        if (auto* const failed = std::get_if<std::string>(&normal))
            return std::move(*failed);
        opened = std::move(std::get<InitializedClient>(normal));
    }

    const std::optional<DeviceSampleFormat> samples = SampleFormat(*opened->format);
    if (!samples)
        return "WASAPI could not open the audio stream: the device's sample format is not one the engine writes.";
    const int streamRate = static_cast<int>(opened->format->nSamplesPerSec);
    Parts parts{.writer = DeviceSampleWriter(*samples),
                .period = {CounterFrequency(), streamRate, opened->deviceRate, CurrentPeriod(*opened),
                           opened->periodStep},
                .blockFrames = StreamFrames(opened->periodFrames, streamRate, opened->deviceRate),
                .ownBlockFrames = StreamFrames(opened->normalFrames, streamRate, opened->deviceRate),
                .blockLengths = BlockLengthsOf(*opened, streamRate)};

    // The wait that sees a tick takes it; a stop holds until the next Start.
    parts.tick.Reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    parts.stop.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!parts.tick || !parts.stop)
        return WasapiFailure("open the audio stream", HRESULT_FROM_WIN32(GetLastError()));
    parts.client = std::move(opened->client);
    HRESULT result = parts.client->SetEventHandle(parts.tick.Get());
    if (SUCCEEDED(result))
        result = parts.client->GetBufferSize(&parts.bufferFrames);
    if (SUCCEEDED(result))
        result = parts.client->GetService(IID_PPV_ARGS(&parts.render));
    if (SUCCEEDED(result))
        result = parts.client->GetService(IID_PPV_ARGS(&parts.clock));
    if (SUCCEEDED(result))
        result = parts.clock->GetFrequency(&parts.clockFrequency);
    if (FAILED(result))
        return WasapiFailure("open the audio stream", result);
    return std::make_unique<WasapiSharedStream>(std::move(parts));
}

WasapiSharedStream::WasapiSharedStream(Parts parts)
    : parts_(std::move(parts)), timeline_(parts_.period),
      mix_(static_cast<std::size_t>(parts_.blockFrames) * AudioOutputChannels)
{
}

WasapiSharedStream::~WasapiSharedStream()
{
    Stop();
}

std::optional<std::string> WasapiSharedStream::Start(IAudioOutputSource& source)
{
    if (thread_.joinable())
        FailContract("The audio stream is playing already.");
    ResetEvent(parts_.stop.Get());
    lost_.store(S_OK, std::memory_order_relaxed);
    timeline_.Restart();
    // The device plays silence until the thread's first block.
    if (const HRESULT result = parts_.client->Start(); FAILED(result))
        return WasapiFailure("play the audio stream", result);
    try
    {
        thread_ = std::jthread([this, &source] { Run(source); });
    }
    catch (const std::system_error&) // style-allow(catch): the standard library's only way to say Windows gave no thread
    {
        static_cast<void>(parts_.client->Stop());
        return "WASAPI could not play the audio stream: Windows gave no thread for it.";
    }
    return std::nullopt;
}

void WasapiSharedStream::Stop() noexcept
{
    if (!thread_.joinable())
        return;
    SetEvent(parts_.stop.Get());
    thread_.join();
    // A lost device refuses both; the stream only closes then.
    static_cast<void>(parts_.client->Stop());
    static_cast<void>(parts_.client->Reset());
}

std::optional<std::string> WasapiSharedStream::TakeLost()
{
    const HRESULT lost = lost_.exchange(S_OK, std::memory_order_acquire);
    if (SUCCEEDED(lost))
        return std::nullopt;
    return WasapiFailure("keep playing", lost);
}

void WasapiSharedStream::Run(IAudioOutputSource& source) noexcept
{
    const ComApartment apartment(COINIT_MULTITHREADED);
    const AudioThreadPriority priority;
    for (Wake wake = Wake::Late; wake != Wake::Stop; wake = Wait())
    {
        if (const HRESULT result = Fill(source, wake == Wake::Tick); FAILED(result))
        {
            lost_.store(result, std::memory_order_release);
            return;
        }
    }
}

WasapiSharedStream::Wake WasapiSharedStream::Wait() const noexcept
{
    const std::array<HANDLE, 2> events{parts_.stop.Get(), parts_.tick.Get()};
    constexpr DWORD StopSignalled = WAIT_OBJECT_0;
    constexpr DWORD TickSignalled = WAIT_OBJECT_0 + 1;
    const auto wait = [&](const DWORD milliseconds) noexcept {
        return WaitForMultipleObjects(static_cast<DWORD>(events.size()), events.data(), FALSE, milliseconds);
    };
    DWORD signalled = wait(0);
    if (signalled == TickSignalled)
        return Wake::Late;
    if (signalled != StopSignalled)
        signalled = wait(TickTimeoutMilliseconds);
    if (signalled == StopSignalled)
        return Wake::Stop;
    return signalled == TickSignalled ? Wake::Tick : Wake::Late;
}

HRESULT WasapiSharedStream::Fill(IAudioOutputSource& source, const bool woken) noexcept
{
    std::uint32_t buffered{};
    if (const HRESULT result = Observe(woken, buffered); FAILED(result))
        return result;
    ReadPosition();
    for (std::uint32_t room = parts_.bufferFrames - buffered; room > 0;)
    {
        const std::uint32_t frames = std::min(room, parts_.blockFrames);
        const std::span<float> samples =
            std::span(mix_).first(static_cast<std::size_t>(frames) * AudioOutputChannels);
        const std::int64_t counter = Now();
        source.Render({.samples = samples,
                       .frames = frames,
                       .skippedFrames = timeline_.TakeSkippedFrames(),
                       .performanceCounterTicks = counter,
                       .latencyFrames = timeline_.LatencyFrames(counter)});
        // The buffer may have run out while the source mixed; that goes with the next block.
        if (const HRESULT result = Observe(false, buffered); FAILED(result))
            return result;
        if (const HRESULT result = Write(samples, frames); FAILED(result))
            return result;
        room -= frames;
    }
    return S_OK;
}

HRESULT WasapiSharedStream::Observe(const bool woken, std::uint32_t& bufferedFrames) noexcept
{
    UINT32 buffered{};
    std::int64_t counter{};
    for (int read = 0; read < MostBufferReads; ++read)
    {
        const std::int64_t begin = Now();
        if (const HRESULT result = parts_.client->GetCurrentPadding(&buffered); FAILED(result))
            return result;
        counter = Now();
        // The thread stood still between the two: the length is not that of this time.
        if (counter - begin > LongestRead())
            continue;
        const std::int64_t from = timeline_.ObserveFrom(counter, buffered, woken);
        if (from <= counter)
            break;
        // At most two milliseconds, and only after a standstill.
        while (Now() < from)
            YieldProcessor();
    }
    timeline_.Observe(counter, buffered, woken);
    bufferedFrames = buffered;
    return S_OK;
}

std::int64_t WasapiSharedStream::LongestRead() const noexcept
{
    return parts_.period.counterFrequency / ReadsPerSecond;
}

void WasapiSharedStream::ReadPosition() noexcept
{
    UINT64 position{};
    UINT64 time{};
    const std::int64_t begin = Now();
    // S_FALSE: the device was too busy for an exact answer.
    const bool exact = parts_.clock->GetPosition(&position, &time) == S_OK;
    if (!exact || Now() - begin > LongestRead())
        return;
    const double frame = static_cast<double>(position) * parts_.period.streamRate /
                         static_cast<double>(parts_.clockFrequency);
    const double counter = static_cast<double>(time) * static_cast<double>(parts_.period.counterFrequency) /
                           static_cast<double>(TimeUnitsPerSecond);
    timeline_.Played(static_cast<std::int64_t>(counter), frame);
}

HRESULT WasapiSharedStream::Write(const std::span<const float> samples, const std::uint32_t frames) noexcept
{
    BYTE* buffer{};
    if (const HRESULT result = parts_.render->GetBuffer(frames, &buffer); FAILED(result))
        return result;
    const std::size_t bytes = frames * parts_.writer.FrameBytes();
    parts_.writer.Write(samples, {reinterpret_cast<std::byte*>(buffer), bytes});
    if (const HRESULT result = parts_.render->ReleaseBuffer(frames, 0); FAILED(result))
        return result;
    timeline_.Wrote(frames);
    return S_OK;
}

} // namespace PhantomAudio
