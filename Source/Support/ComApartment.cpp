#include "Support/ComApartment.h"

#include <Windows.h>
#include <objbase.h>

#include <type_traits>

#pragma comment(lib, "ole32.lib")

namespace PhantomAudio
{
static_assert(std::is_same_v<DWORD, unsigned long> && std::is_same_v<HRESULT, long>,
              "ComApartment keeps the COINIT model and the HRESULT without Windows.h");

ComApartment::ComApartment(const unsigned long concurrencyModel) noexcept
    : result_(CoInitializeEx(nullptr, concurrencyModel))
{
}

ComApartment::~ComApartment()
{
    if (SUCCEEDED(result_))
        CoUninitialize();
}

} // namespace PhantomAudio
