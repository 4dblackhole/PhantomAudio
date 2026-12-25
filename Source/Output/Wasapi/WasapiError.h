#pragma once

// Audio feature: a failed WASAPI call as the reason text the outputs report.

#include <Windows.h>

#include <string>
#include <string_view>


namespace PhantomAudio
{
// "WASAPI could not <action>: <what the code means> (0x88890004)".
[[nodiscard]] std::string WasapiFailure(std::string_view action, HRESULT result);

} // namespace PhantomAudio
