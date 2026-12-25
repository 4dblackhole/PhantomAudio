#include "Support/ComApartment.h"
#include "Support/UniqueHandle.h"
#include "TestTable.h"

#include <objbase.h>

#include <thread>
#include <utility>

using namespace PhantomAudio;

namespace
{
    bool IsOpen(const HANDLE handle)
    {
        DWORD flags{};
        return GetHandleInformation(handle, &flags) != 0;
    }

    // What a handle's owner does when it gives the handle on.
    void Give(UniqueHandle& from, UniqueHandle& to)
    {
        to = std::move(from);
    }

    void TestHandles(Checks& check)
    {
        const HANDLE first = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        const HANDLE second = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        {
            UniqueHandle held(first);
            check(held && held.Get() == first, "a handle is held");
            UniqueHandle other(second);
            Give(held, other);
            check(!held && other.Get() == first, "a moved handle has one owner");
            check(!IsOpen(second), "what the target held is closed");
            check(IsOpen(first), "a moved handle stays open");
        }
        check(!IsOpen(first), "the owner's end closes the handle");
        check(!UniqueHandle(INVALID_HANDLE_VALUE), "INVALID_HANDLE_VALUE is no handle");
        DWORD before{};
        DWORD after{};
        GetProcessHandleCount(GetCurrentProcess(), &before);
        for (int round = 0; round < 10'000; ++round)
        {
            UniqueHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            event.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        }
        GetProcessHandleCount(GetCurrentProcess(), &after);
        // Windows' own threads come and go with a few handles.
        check(after <= before + 8, "twenty thousand handles leave none behind");
    }

    void TestApartment(Checks& check)
    {
        // COM is entered per thread; a thread of its own leaves this program's main thread as it was.
        std::jthread([&check] {
            {
                const ComApartment outer(COINIT_MULTITHREADED);
                check(outer.Result() == S_OK, "a thread enters an apartment");
                const ComApartment inner(COINIT_MULTITHREADED);
                check(inner.Result() == S_FALSE, "entering it again is counted");
                const ComApartment other(COINIT_APARTMENTTHREADED);
                check(other.Result() == RPC_E_CHANGED_MODE, "another model is refused, not entered");
            }
            const ComApartment again(COINIT_APARTMENTTHREADED);
            check(again.Result() == S_OK, "every entry was undone, and only those");
        }).join();
    }
}

int TestSupport()
{
    Checks check;
    TestHandles(check);
    TestApartment(check);
    return check.Failures();
}
