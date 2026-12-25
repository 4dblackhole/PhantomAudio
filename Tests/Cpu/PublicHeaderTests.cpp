// First and alone: the header must compile without anything before it.
#include "PhantomAudio.h"

#ifdef _WINDOWS_
#error PhantomAudio.h must not bring Windows.h into the programs that use it.
#endif

#include "TestTable.h"

#include <type_traits>

int TestPublicHeader()
{
    Checks check;
    check(std::is_trivially_copyable_v<PhantomAudio::FailureHandler>, "only plain values cross the library's border");
    // Linked from the library, not from this program.
    PhantomAudio::SetFailureHandler(nullptr);
    return check.Failures();
}
