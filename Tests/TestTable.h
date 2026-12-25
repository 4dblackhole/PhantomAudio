#pragma once

// What both test programs share: a named test, checks that go on after a failure, and running the table.

#include <Windows.h>
#include <crtdbg.h>

#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string_view>

struct NamedTest
{
    std::string_view name;
    // Runs the test and says how many checks failed.
    int (*run)();
};

// Counts the failures of one test.
class Checks final
{
public:
    void operator()(const bool condition, const std::string_view description)
    {
        if (condition)
            return;
        ++failures_;
        std::cerr << "FAILED: " << description << '\n';
    }
    [[nodiscard]] int Failures() const noexcept { return failures_; }

private:
    int failures_{};
};

// A failing test reports on stderr and through its exit code; it never waits on a window. Without this a Debug CRT
// assertion or abort() opens a modal box and the run stops until someone closes it.
inline void ReportFailuresWithoutWindows() noexcept
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    // Debug builds only; the macros are empty in Release.
    static_cast<void>(_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE));
    static_cast<void>(_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR));
    static_cast<void>(_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE));
    static_cast<void>(_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR));
}

inline bool Passes(const NamedTest& test)
{
    const int failures = test.run();
    if (failures == 0)
        std::cout << test.name << " passed.\n";
    else
        std::cerr << test.name << ": " << failures << " failed.\n";
    return failures == 0;
}

// The program's exit code. No argument runs every test, `--list` prints their names, a name runs that test.
inline int RunTests(const std::span<const NamedTest> tests, const int argc, const char* const* const argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "--list")
    {
        for (const NamedTest& test : tests)
            std::cout << test.name << '\n';
        return 0;
    }
    std::size_t ran = 0;
    std::size_t failed = 0;
    for (const NamedTest& test : tests)
    {
        if (argc > 1 && test.name != argv[1])
            continue;
        ++ran;
        failed += Passes(test) ? 0 : 1;
    }
    if (ran == 0)
        std::cerr << "There is no such test.\n";
    return ran != 0 && failed == 0 ? 0 : 1;
}
