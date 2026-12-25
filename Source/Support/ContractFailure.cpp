#include "Support/ContractFailure.h"

#include "PhantomAudio.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <system_error>

namespace PhantomAudio
{
namespace
{
    // A longer report is cut at the end.
    constexpr std::size_t ReportCapacity = 1024;

    // style-allow(global-mutable): one per process, as the crash handling it leads to; reached from any depth
    std::atomic<FailureHandler> failureHandler{};

    // Text of a fixed size that always ends with a zero. Allocates nothing.
    class Report
    {
    public:
        void Append(const std::string_view text) noexcept
        {
            const std::size_t count = std::min(text.size(), ReportCapacity - 1 - length_);
            text.copy(text_.data() + length_, count);
            length_ += count;
        }
        void Append(const std::uint_least32_t number) noexcept
        {
            std::array<char, 16> digits{};
            const auto [end, error] = std::to_chars(digits.data(), digits.data() + digits.size(), number);
            Append(error == std::errc{} ? std::string_view(digits.data(), end) : std::string_view("?"));
        }
        [[nodiscard]] const char* Text() const noexcept { return text_.data(); }

    private:
        std::array<char, ReportCapacity> text_{};
        std::size_t length_{};
    };

    void WriteReport(const char* const report) noexcept
    {
        std::fputs(report, stderr);
        std::fputs("\n", stderr);
        OutputDebugStringA(report);
        OutputDebugStringA("\n");
    }
}

void SetFailureHandler(const FailureHandler handler) noexcept
{
    failureHandler.store(handler, std::memory_order_release);
}

void FailContract(const std::string_view what, const std::source_location where) noexcept
{
    Report report;
    report.Append("contract failed: ");
    report.Append(what);
    report.Append(" at ");
    report.Append(where.file_name());
    report.Append("(");
    report.Append(where.line());
    report.Append(") in ");
    report.Append(where.function_name());

    const FailureHandler handler = failureHandler.load(std::memory_order_acquire);
    (handler != nullptr ? handler : &WriteReport)(report.Text());
    std::terminate();
}

} // namespace PhantomAudio
