// ============================================================================
// Module: common/result.h
// Role:   Lightweight `Result<T>` / `Result<void>` value-or-error container
//         and `UnsupportedClassError` exception for fail-closed semantic
//         class boundaries.
// ============================================================================

#ifndef PTPN_COMMON_RESULT_H
#define PTPN_COMMON_RESULT_H

#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace ptpn
{

// Expected-like result container carrying either a value or an error string.
template <typename T> class Result
{
  public:
    static Result success(T value)
    {
        return Result(std::move(value), {});
    }

    static Result failure(std::string error)
    {
        return Result(std::nullopt, std::move(error));
    }

    [[nodiscard]] bool ok() const noexcept
    {
        return value_.has_value();
    }

    explicit operator bool() const noexcept
    {
        return ok();
    }

    [[nodiscard]] const T &value() const &
    {
        return *value_;
    }

    [[nodiscard]] T &value() &
    {
        return *value_;
    }

    [[nodiscard]] T &&take() &&
    {
        return std::move(*value_);
    }

    [[nodiscard]] T &&take() &
    {
        return std::move(*value_);
    }

    [[nodiscard]] const std::string &error() const noexcept
    {
        return error_;
    }

  private:
    Result(std::optional<T> value, std::string error) : value_(std::move(value)), error_(std::move(error))
    {
    }

    std::optional<T> value_;
    std::string error_;
};

template <> class Result<void>
{
  public:
    static Result success()
    {
        return Result(true, {});
    }

    static Result failure(std::string error)
    {
        return Result(false, std::move(error));
    }

    [[nodiscard]] bool ok() const noexcept
    {
        return ok_;
    }

    explicit operator bool() const noexcept
    {
        return ok_;
    }

    [[nodiscard]] const std::string &error() const noexcept
    {
        return error_;
    }

  private:
    Result(bool ok, std::string error) : ok_(ok), error_(std::move(error))
    {
    }

    bool ok_ = false;
    std::string error_;
};

// Thrown when a model or option combination falls outside an explicitly
// supported semantic class.
class UnsupportedClassError : public std::invalid_argument
{
  public:
    explicit UnsupportedClassError(std::string message, std::optional<std::string> subject = std::nullopt)
        : std::invalid_argument(std::move(message)), subject_(std::move(subject))
    {
    }

    [[nodiscard]] const std::optional<std::string> &subject() const noexcept
    {
        return subject_;
    }

  private:
    std::optional<std::string> subject_;
};

} // namespace ptpn

#endif // PTPN_COMMON_RESULT_H
