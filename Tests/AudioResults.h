#pragma once
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>

// The audio API reports an expected failure as its result: a reason instead of the object or value, or a reason
// for a call that changes something. These helpers turn a result into what the tests check, keeping the reason in
// `error` (cleared on success) for their failure messages.
inline bool Done(std::optional<std::string> failure, std::string& error)
{
    error = failure ? std::move(*failure) : std::string{};
    return !failure;
}

template <class T>
std::unique_ptr<T> Made(std::variant<std::unique_ptr<T>, std::string> made, std::string& error)
{
    if (auto* const reason = std::get_if<std::string>(&made))
    {
        error = std::move(*reason);
        return nullptr;
    }
    error.clear();
    return std::get<std::unique_ptr<T>>(std::move(made));
}

template <class T>
std::optional<T> Value(std::variant<T, std::string> result, std::string& error)
{
    if (auto* const reason = std::get_if<std::string>(&result))
    {
        error = std::move(*reason);
        return std::nullopt;
    }
    error.clear();
    return std::get<T>(result);
}
