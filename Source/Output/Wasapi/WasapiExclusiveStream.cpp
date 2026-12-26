#include "Output/Wasapi/WasapiExclusiveStream.h"
#include "Output/Wasapi/ExclusiveFormat.h"
#include "Output/Wasapi/WasapiError.h"
#include "Output/Wasapi/WasapiStreamSupport.h"
#include "Support/ComApartment.h"
#include "Support/ContractFailure.h"

#include <ksmedia.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <system_error>
#include <utility>

namespace PhantomAudio
{
namespace
{
    using Microsoft::WRL::ComPtr;

    // Reading the position takes microseconds. What took longer does not belong to one time and waits for the next wake.
    constexpr std::int64_t ReadsPerSecond = 5'000;
    constexpr WORD BitsPerByte = 8;

    struct ActivatedClient
    {
        // Shared with nobody; Windows only hands it out by reference count.
        ComPtr<IAudioClient> client;
        // The format the device runs in for everybody: its rate, its channels and where they are.
        WasapiMixFormat shared;
    };

    // A client can be initialized once, so each try starts with its own.
    [[nodiscard]] std::variant<ActivatedClient, std::string> Activate(IMMDevice& device)
    {
        ActivatedClient activated;
        if (const HRESULT result = device.Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                   reinterpret_cast<void**>(activated.client.ReleaseAndGetAddressOf()));
            FAILED(result))
            return WasapiFailure("open the audio device", result);
        WAVEFORMATEX* format{};
        if (const HRESULT result = activated.client->GetMixFormat(&format); FAILED(result))
            return WasapiFailure("read the audio device's format", result);
        activated.shared.reset(format);
        return activated;
    }

    // Where the channels of a format are: the device's own places when it has as many, front left and right for two.
    [[nodiscard]] DWORD ChannelMask(const WAVEFORMATEX& shared, const std::uint32_t channels) noexcept
    {
        const bool extensible = shared.wFormatTag == WAVE_FORMAT_EXTENSIBLE && shared.nChannels == channels;
        if (extensible)
            return reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(shared).dwChannelMask;
        constexpr std::uint32_t Stereo = 2;
        return channels == Stereo ? SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT : SPEAKER_FRONT_CENTER;
    }

    [[nodiscard]] WAVEFORMATEXTENSIBLE WaveFormat(const ExclusiveFormat& format, const WAVEFORMATEX& shared) noexcept
    {
        const auto container = static_cast<WORD>(ContainerBits(format.samples.encoding));
        WAVEFORMATEXTENSIBLE wave{};
        wave.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        wave.Format.nChannels = static_cast<WORD>(format.samples.channels);
        wave.Format.nSamplesPerSec = static_cast<DWORD>(format.sampleRate);
        wave.Format.wBitsPerSample = container;
        wave.Format.nBlockAlign = static_cast<WORD>(wave.Format.nChannels * container / BitsPerByte);
        wave.Format.nAvgBytesPerSec = wave.Format.nSamplesPerSec * wave.Format.nBlockAlign;
        wave.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        wave.Samples.wValidBitsPerSample = static_cast<WORD>(format.validBits);
        wave.dwChannelMask = ChannelMask(shared, format.samples.channels);
        wave.SubFormat = format.samples.encoding == DeviceSampleEncoding::Float32 ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
                                                                                 : KSDATAFORMAT_SUBTYPE_PCM;
        return wave;
    }

    struct ChosenFormat
    {
        ExclusiveFormat format;
        WAVEFORMATEXTENSIBLE wave{};
    };

    // The first format the device takes when it is held alone; empty when it takes none at the rate.
    [[nodiscard]] std::optional<ChosenFormat> ChooseFormat(IAudioClient& client, const WAVEFORMATEX& shared, const int sampleRate)
    {
        for (const ExclusiveFormat& candidate : ExclusiveFormatCandidates(sampleRate, shared.nChannels))
        {
            const WAVEFORMATEXTENSIBLE wave = WaveFormat(candidate, shared);
            if (client.IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &wave.Format, nullptr) == S_OK)
                return ChosenFormat{candidate, wave};
        }
        return std::nullopt;
    }

    [[nodiscard]] HRESULT InitializeAlone(IAudioClient& client, const std::int64_t periodUnits, const WAVEFORMATEXTENSIBLE& wave) noexcept
    {
        // An exclusive stream that is woken by its event has a buffer of exactly one period.
        return client.Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, periodUnits, periodUnits,
                                 &wave.Format, nullptr);
    }
}

std::variant<std::unique_ptr<WasapiExclusiveStream>, std::string> WasapiExclusiveStream::Open(
    IMMDevice& device, const std::optional<int> sampleRate, const std::uint32_t blockFrames)
{
    auto activated = Activate(device);
    if (auto* const failed = std::get_if<std::string>(&activated))
        return std::move(*failed);
    ActivatedClient opened = std::move(std::get<ActivatedClient>(activated));
    const int rate = sampleRate.value_or(static_cast<int>(opened.shared->nSamplesPerSec));
    const std::optional<ChosenFormat> chosen = ChooseFormat(*opened.client.Get(), *opened.shared, rate);
    if (!chosen)
        return "WASAPI could not hold the audio device alone: it takes none of the engine's formats at " + std::to_string(rate) +
               " Hz that way.";

    REFERENCE_TIME defaultUnits{};
    REFERENCE_TIME leastUnits{};
    if (const HRESULT result = opened.client->GetDevicePeriod(&defaultUnits, &leastUnits); FAILED(result))
        return WasapiFailure("read the audio device's period", result);
    std::int64_t periodUnits = ExclusivePeriodUnits(blockFrames, rate, defaultUnits, leastUnits);
    HRESULT result = InitializeAlone(*opened.client.Get(), periodUnits, chosen->wave);
    if (result == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED)
    {
        // The device named the frames nearest to the period it can do: the period of exactly those opens, on a new
        // client, since one that failed to initialize cannot be tried again.
        UINT32 aligned{};
        if (const HRESULT sized = opened.client->GetBufferSize(&aligned); FAILED(sized))
            return WasapiFailure("hold the audio device alone", sized);
        periodUnits = AlignedPeriodUnits(aligned, rate);
        auto again = Activate(device);
        if (auto* const failed = std::get_if<std::string>(&again))
            return std::move(*failed);
        opened = std::move(std::get<ActivatedClient>(again));
        result = InitializeAlone(*opened.client.Get(), periodUnits, chosen->wave);
    }
    if (FAILED(result))
        return WasapiFailure("hold the audio device alone", result);

    Parts parts{.writer = DeviceSampleWriter(chosen->format.samples),
                .period = {WasapiCounterFrequency(), rate, 0},
                .ownBlockFrames = PeriodFrames(defaultUnits, rate),
                .blockLengths = {LeastPeriodFrames(std::min<std::int64_t>(leastUnits, defaultUnits), rate),
                                 PeriodFrames(defaultUnits, rate), 1}};
    // The wait that sees a tick takes it; a stop holds until the next Start.
    parts.tick.Reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    parts.stop.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!parts.tick || !parts.stop)
        return WasapiFailure("hold the audio device alone", HRESULT_FROM_WIN32(GetLastError()));
    parts.client = std::move(opened.client);
    UINT32 bufferFrames{};
    result = parts.client->SetEventHandle(parts.tick.Get());
    if (SUCCEEDED(result))
        result = parts.client->GetBufferSize(&bufferFrames);
    if (SUCCEEDED(result))
        result = parts.client->GetService(IID_PPV_ARGS(&parts.render));
    if (SUCCEEDED(result))
        result = parts.client->GetService(IID_PPV_ARGS(&parts.clock));
    if (SUCCEEDED(result))
        result = parts.clock->GetFrequency(&parts.clockFrequency);
    if (FAILED(result))
        return WasapiFailure("hold the audio device alone", result);
    if (bufferFrames == 0)
        return "WASAPI could not hold the audio device alone: the device gave a buffer without frames.";
    parts.period.blockFrames = bufferFrames;
    return std::make_unique<WasapiExclusiveStream>(std::move(parts));
}

WasapiExclusiveStream::WasapiExclusiveStream(Parts parts)
    : parts_(std::move(parts)), timeline_(parts_.period),
      mix_(static_cast<std::size_t>(parts_.period.blockFrames) * AudioOutputChannels)
{
}

WasapiExclusiveStream::~WasapiExclusiveStream()
{
    Stop();
}

std::optional<std::string> WasapiExclusiveStream::Start(IAudioOutputSource& source)
{
    if (thread_.joinable())
        FailContract("The audio stream is playing already.");
    ResetEvent(parts_.stop.Get());
    lost_.store(S_OK, std::memory_order_relaxed);
    timeline_.Restart();
    HRESULT result = WriteSilence();
    if (SUCCEEDED(result))
        result = parts_.client->Start();
    if (FAILED(result))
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

void WasapiExclusiveStream::Stop() noexcept
{
    if (!thread_.joinable())
        return;
    SetEvent(parts_.stop.Get());
    thread_.join();
    // A lost device refuses both; the stream only closes then.
    static_cast<void>(parts_.client->Stop());
    static_cast<void>(parts_.client->Reset());
}

std::optional<std::string> WasapiExclusiveStream::TakeLost()
{
    const HRESULT lost = lost_.exchange(S_OK, std::memory_order_acquire);
    if (SUCCEEDED(lost))
        return std::nullopt;
    return WasapiFailure("keep playing", lost);
}

void WasapiExclusiveStream::Run(IAudioOutputSource& source) noexcept
{
    const ComApartment apartment(COINIT_MULTITHREADED);
    const WasapiThreadPriority priority;
    for (Wake wake = Wait(); wake != Wake::Stop; wake = Wait())
    {
        // Without a signal nothing is written: the device has no buffer free. It is only asked whether it is there.
        UINT32 padding{};
        const HRESULT result = wake == Wake::Tick ? Fill(source) : parts_.client->GetCurrentPadding(&padding);
        if (FAILED(result))
        {
            lost_.store(result, std::memory_order_release);
            return;
        }
    }
}

WasapiExclusiveStream::Wake WasapiExclusiveStream::Wait() const noexcept
{
    const std::array<HANDLE, 2> events{parts_.stop.Get(), parts_.tick.Get()};
    constexpr DWORD StopSignalled = WAIT_OBJECT_0;
    constexpr DWORD TickSignalled = WAIT_OBJECT_0 + 1;
    const DWORD signalled =
        WaitForMultipleObjects(static_cast<DWORD>(events.size()), events.data(), FALSE, WasapiEventTimeoutMilliseconds);
    if (signalled == StopSignalled)
        return Wake::Stop;
    return signalled == TickSignalled ? Wake::Tick : Wake::Silent;
}

HRESULT WasapiExclusiveStream::Fill(IAudioOutputSource& source) noexcept
{
    const std::uint32_t frames = parts_.period.blockFrames;
    const std::int64_t counter = WasapiCounter();
    const std::uint64_t skipped = timeline_.Woke(counter);
    ReadPosition();
    source.Render({.samples = mix_,
                   .frames = frames,
                   .skippedFrames = skipped,
                   .performanceCounterTicks = counter,
                   .latencyFrames = timeline_.LatencyFrames(counter)});
    BYTE* buffer{};
    const HRESULT got = parts_.render->GetBuffer(frames, &buffer);
    // The device has no room: the block came too late for its period. It is left out and counted with the next wake.
    if (got == AUDCLNT_E_BUFFER_TOO_LARGE)
    {
        timeline_.Dropped();
        return S_OK;
    }
    if (FAILED(got))
        return got;
    const std::size_t bytes = frames * parts_.writer.FrameBytes();
    parts_.writer.Write(mix_, {reinterpret_cast<std::byte*>(buffer), bytes});
    return parts_.render->ReleaseBuffer(frames, 0);
}

void WasapiExclusiveStream::ReadPosition() noexcept
{
    UINT64 position{};
    UINT64 time{};
    const std::int64_t begin = WasapiCounter();
    // S_FALSE: the device was too busy for an exact answer.
    const bool exact = parts_.clock->GetPosition(&position, &time) == S_OK;
    if (!exact || WasapiCounter() - begin > parts_.period.counterFrequency / ReadsPerSecond)
        return;
    const double frame = static_cast<double>(position) * parts_.period.sampleRate / static_cast<double>(parts_.clockFrequency);
    const double counter = static_cast<double>(time) * static_cast<double>(parts_.period.counterFrequency) /
                           static_cast<double>(WasapiTimeUnitsPerSecond);
    timeline_.Played(static_cast<std::int64_t>(counter), frame);
}

HRESULT WasapiExclusiveStream::WriteSilence() noexcept
{
    const std::uint32_t frames = parts_.period.blockFrames;
    BYTE* buffer{};
    if (const HRESULT result = parts_.render->GetBuffer(frames, &buffer); FAILED(result))
        return result;
    return parts_.render->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
}

} // namespace PhantomAudio
