#pragma once

// A broken contract: a caller broke the precondition of the code it called, which only a bug in the program does. Such
// a failure is not reported as a value (an expected failure is) and not thrown: FailContract hands it to the program's
// FailureHandler (PhantomAudio.h) and ends the process, so the stack at the bug is what a crash dump shows.

#include <source_location>
#include <string_view>

namespace PhantomAudio
{
// `what` says which precondition broke (plain text, no secrets or user paths).
[[noreturn]] void FailContract(std::string_view what,
                               std::source_location where = std::source_location::current()) noexcept;

} // namespace PhantomAudio
