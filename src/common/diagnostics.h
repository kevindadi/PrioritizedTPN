#ifndef PTPN_COMMON_DIAGNOSTICS_H
#define PTPN_COMMON_DIAGNOSTICS_H

#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ptpn
{

inline constexpr const char *kDiagnosticsProtocol = "ptpn-diagnostics";
inline constexpr int kDiagnosticsVersion = 1;

// Optional 1-based source position. Zero means unknown.
struct SourceLocation
{
    std::string file;
    int line = 0;
    int column = 0;
    int span = 0;
};

/// Structured diagnostic record emitted during parsing, validation, lowering,
/// exploration, or verification. Codes follow `<E|R>-<STAGE>-<NNN>` conventions.
struct Diagnostic
{
    std::string code;
    std::string category;
    std::string severity;
    std::optional<SourceLocation> location;
    std::optional<std::string> subject;
    std::string message;
    std::optional<std::string> fix;
};

/// Maps a diagnostic code prefix (`E-SYN-*`, `E-VAL-*`, `E-UNS-*`, `R-ANA-*`,
/// `E-PERF-*`, `E-INT-*`) to its logical category name.
std::string category_for_code(std::string_view code);

/// Returns the default severity (`"error"`, `"warning"`, or `"info"`) for a category.
std::string severity_for_category(std::string_view category);

// Pure C++ structured diagnostics collector (JSON serialization lives in io/).
class Diagnostics
{
  public:
    static constexpr std::size_t kMaxDiagnostics = 10;

    void add(Diagnostic diagnostic);

    void add(std::string code, std::string message, std::optional<std::string> subject = std::nullopt,
             std::optional<SourceLocation> location = std::nullopt, std::optional<std::string> fix = std::nullopt);

    void add_warning(std::string code, std::string message, std::optional<std::string> subject = std::nullopt,
                     std::optional<SourceLocation> location = std::nullopt,
                     std::optional<std::string> fix = std::nullopt);

    void mark_tainted(const std::string &subject);
    [[nodiscard]] bool is_tainted(const std::string &subject) const;

    void append(const Diagnostics &other);

    // Pre-serialized JSON payload string attached as `result` when emitted by io/.
    void set_result_json(std::string json_text);
    [[nodiscard]] const std::optional<std::string> &result_json() const noexcept
    {
        return result_json_;
    }

    [[nodiscard]] const std::vector<Diagnostic> &entries() const noexcept
    {
        return entries_;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return entries_.empty();
    }

    [[nodiscard]] std::size_t size() const noexcept
    {
        return entries_.size();
    }

    [[nodiscard]] bool truncated() const noexcept
    {
        return truncated_;
    }

    void mark_truncated() noexcept
    {
        truncated_ = true;
    }

    void remove_category(std::string_view category);
    void clear();

    [[nodiscard]] int exit_code() const;

    [[nodiscard]] bool ok() const
    {
        return exit_code() == 0;
    }

  private:
    std::vector<Diagnostic> entries_;
    std::set<std::string> tainted_;
    bool truncated_ = false;
    std::optional<std::string> result_json_;
};

} // namespace ptpn

#endif // PTPN_COMMON_DIAGNOSTICS_H
