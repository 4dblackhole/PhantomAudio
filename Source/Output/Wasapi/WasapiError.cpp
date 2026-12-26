#include "Output/Wasapi/WasapiError.h"

#include <audioclient.h>

#include <algorithm>
#include <array>
#include <format>


namespace PhantomAudio
{
namespace
{
    struct KnownResult
    {
        HRESULT result;
        std::string_view meaning;
    };
    constexpr std::array KnownResults{
        KnownResult{AUDCLNT_E_DEVICE_INVALIDATED, "the device was removed, turned off or set to another format"},
        KnownResult{AUDCLNT_E_RESOURCES_INVALIDATED, "Windows took the stream's resources away"},
        KnownResult{AUDCLNT_E_DEVICE_IN_USE, "another program holds the device exclusively, or it plays for others and cannot be held alone"},
        KnownResult{AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED, "the device's settings let no program hold it alone"},
        KnownResult{AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED, "the device does not take a buffer of that length"},
        KnownResult{AUDCLNT_E_INVALID_DEVICE_PERIOD, "the device does not take that period"},
        KnownResult{AUDCLNT_E_ENDPOINT_CREATE_FAILED, "the device could not be started"},
        KnownResult{AUDCLNT_E_SERVICE_NOT_RUNNING, "the Windows audio service is not running"},
        KnownResult{AUDCLNT_E_UNSUPPORTED_FORMAT, "the device does not take the format"},
        KnownResult{HRESULT_FROM_WIN32(ERROR_NOT_FOUND), "there is no such device"},
        KnownResult{CO_E_NOTINITIALIZED, "COM is not running on this thread"},
        KnownResult{E_OUTOFMEMORY, "there is no memory left"},
    };
}

std::string WasapiFailure(const std::string_view action, const HRESULT result)
{
    const auto known = std::ranges::find(KnownResults, result, &KnownResult::result);
    const std::string_view meaning = known != KnownResults.end() ? known->meaning : "the call failed";
    return std::format("WASAPI could not {}: {} (0x{:08X})", action, meaning, static_cast<unsigned long>(result));
}

} // namespace PhantomAudio
