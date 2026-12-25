#pragma once

namespace PhantomAudio
{
// COM on the calling thread for as long as this lives: CoUninitialize at the end matches a CoInitializeEx that
// succeeded, and nothing is undone for one that failed. The library enters an apartment only on threads of its own; on
// the program's threads COM is the program's. This header does not include Windows.h: the model is the COINIT flags as
// a DWORD (unsigned long) and the result an HRESULT (long).
class ComApartment final
{
public:
    explicit ComApartment(unsigned long concurrencyModel) noexcept;
    ~ComApartment();
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;

    // What CoInitializeEx said: S_OK or S_FALSE when the thread is in the apartment, RPC_E_CHANGED_MODE when it already
    // is in one of another model and stays there.
    [[nodiscard]] long Result() const noexcept { return result_; }

private:
    long result_{};
};

} // namespace PhantomAudio
