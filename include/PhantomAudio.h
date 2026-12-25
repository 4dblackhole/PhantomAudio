#pragma once

// PhantomAudio: an audio engine for Windows, as a static library. This header is all of it that a program sees.
//
// Only numbers, plain structs and function pointers cross from the program to the library and back, so the two may be
// compiled with different options. Nothing here needs Windows.h or another header.

namespace PhantomAudio
{
// Receives a broken contract: a call that only a bug in the calling program makes. `report` says which precondition
// broke and where, and lives only during the call. The function may end the process its own way (a crash dump); when it
// returns, the library calls std::terminate. It must not throw and should not allocate: the program may be in a bad
// state. Any thread can call it.
using FailureHandler = void (*)(const char* report) noexcept;

// Sets the function for the whole process, before the first other call to the library. Null, as at the start, writes
// the report to stderr and to the debugger.
void SetFailureHandler(FailureHandler handler) noexcept;

} // namespace PhantomAudio
