#pragma once

// Audio feature: what the WASAPI streams, shared and exclusive, do alike on Windows: the counter, the format Windows
// hands out, and the thread's priority.

#include <Windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <objbase.h>

#include <cstdint>
#include <memory>

#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "ole32.lib")

namespace PhantomAudio
{
// Windows gives durations and position times in units of 100 ns.
inline constexpr std::int64_t WasapiTimeUnitsPerSecond = 10'000'000;
// How long a stream's thread waits for its event before it asks the device whether it is still there: a removed
// device stops signalling.
inline constexpr DWORD WasapiEventTimeoutMilliseconds = 200;

struct FreeTaskMemory
{
    void operator()(void* const memory) const noexcept { CoTaskMemFree(memory); }
};
// A format Windows allocated (IAudioClient::GetMixFormat).
using WasapiMixFormat = std::unique_ptr<WAVEFORMATEX, FreeTaskMemory>;

[[nodiscard]] inline std::int64_t WasapiCounter() noexcept
{
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

[[nodiscard]] inline std::int64_t WasapiCounterFrequency() noexcept
{
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart;
}

// Puts the thread in Windows' class for audio work, which runs before ordinary threads of every program. Without
// that service the thread takes the highest ordinary priority.
class WasapiThreadPriority final
{
public:
    WasapiThreadPriority() noexcept
    {
        DWORD task{};
        registration_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        if (registration_ == nullptr)
            static_cast<void>(SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL));
    }
    ~WasapiThreadPriority()
    {
        if (registration_ != nullptr)
            static_cast<void>(AvRevertMmThreadCharacteristics(registration_));
    }
    WasapiThreadPriority(const WasapiThreadPriority&) = delete;
    WasapiThreadPriority& operator=(const WasapiThreadPriority&) = delete;

private:
    HANDLE registration_{};
};

} // namespace PhantomAudio
