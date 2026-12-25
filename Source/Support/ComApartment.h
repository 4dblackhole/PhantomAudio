#pragma once

namespace PhantomAudio
{
// COM on the calling thread for as long as this lives: CoUninitialize at the end matches a CoInitializeEx that
// succeeded, and nothing is undone for one that failed. On a thread of the program that already is in an apartment it
// changes nothing but the count, so the program's COM stays as the program set it up. This header does not include
// Windows.h: the model is the COINIT flags as a DWORD (unsigned long) and the result an HRESULT (long).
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
