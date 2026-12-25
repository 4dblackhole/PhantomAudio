#include "Support/ContractFailure.h"

#include "PhantomAudio.h"
#include "TestTable.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>

namespace
{
    constexpr std::string_view Broken = "The test broke this contract.";
    constexpr std::string_view HandlerLine = "the program's handler got: ";
    // What the C runtime ends an aborted process with.
    constexpr int AbortExitCode = 3;

    void ReportToTest(const char* const report) noexcept
    {
        std::fputs(HandlerLine.data(), stderr);
        std::fputs(report, stderr);
        std::fputs("\n", stderr);
    }

    struct Ended
    {
        int exitCode{};
        // Its stdout and stderr.
        std::string output;
    };
    // Runs this program again as the child; empty when it does not start.
    std::optional<Ended> RunChild(const std::string_view kind)
    {
        std::array<wchar_t, 4096> path{};
        if (GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())) == 0)
            return std::nullopt;
        // cmd takes the outermost pair of quotes away.
        const std::wstring command = L"\"\"" + std::wstring(path.data()) + L"\" --contract-child " +
                                     std::wstring(kind.begin(), kind.end()) + L" 2>&1\"";
        std::FILE* const pipe = _wpopen(command.c_str(), L"rt");
        if (pipe == nullptr)
            return std::nullopt;
        Ended ended;
        std::array<char, 256> piece{};
        while (std::fgets(piece.data(), static_cast<int>(piece.size()), pipe) != nullptr)
            ended.output += piece.data();
        ended.exitCode = _pclose(pipe);
        return ended;
    }
    bool Says(const std::optional<Ended>& ended, const std::string_view text)
    {
        return ended && ended->output.find(text) != std::string::npos;
    }
}

int RunContractChild(const std::string_view kind)
{
    if (kind == "handler")
        PhantomAudio::SetFailureHandler(&ReportToTest);
    if (kind == "long")
        PhantomAudio::FailContract(std::string(5000, 'x'));
    if (kind != "none")
        PhantomAudio::FailContract(Broken);
    return 0;
}

int TestContractFailure()
{
    Checks check;
    const auto plain = RunChild("default");
    check(plain && plain->exitCode == AbortExitCode, "a broken contract ends the process");
    check(Says(plain, "contract failed: The test broke this contract. at "), "the report says what broke");
    check(Says(plain, "ContractFailureTests.cpp("), "the report says where");
    check(Says(plain, "RunContractChild"), "the report says in which function");
    const auto handled = RunChild("handler");
    check(handled && handled->exitCode == AbortExitCode, "the process ends after the program's handler returned");
    check(Says(handled, std::string(HandlerLine) + "contract failed: "), "the program's handler gets the report");
    const auto cut = RunChild("long");
    check(cut && cut->exitCode == AbortExitCode && cut->output.size() < 1100, "a report too long for its room is cut");
    const auto clean = RunChild("none");
    check(clean && clean->exitCode == 0 && clean->output.empty(), "a kept contract reports nothing");
    return check.Failures();
}
