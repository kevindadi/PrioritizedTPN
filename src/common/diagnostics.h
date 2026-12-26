// ============================================================================
// Module: common/diagnostics.h
// Role:   Pure C++ structured diagnostics collector shared across parsing,
//         validation, lowering, verification, and CLI orchestration.
// Invariants:
//   - Retained entries are capped at `kMaxDiagnostics` using severity-priority
//     eviction (`internal` > `error` > `performance` > `warning` > `hint`),
//     keeping critical errors visible when lower-severity entries arrive first.
//   - Exit-code precedence (`exit_code()` / `ok()`) is tracked across ALL
//     accepted (non-tainted) diagnostics independently of the display cap, so
//     truncation can never mask a failing exit code.
//   - `remove_category()` clears both retained entries and exit-code buckets
//     for that category; `clear()` resets entries, tainting, exit counts,
//     truncation state, and attached result payload.
// Boundaries:
//   - Pure C++ value types only; JSON and text formatting live in `io/`.
// ============================================================================

#ifndef PTPN_COMMON_DIAGNOSTICS_H
#define PTPN_COMMON_DIAGNOSTICS_H

#include <array>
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

/// Returns the default severity (`"error"`, `"warning"`, or `"hint"`) for a category.
std::string severity_for_category(std::string_view category);

/// Pure C++ structured diagnostics collector (JSON serialization lives in `io/`).
///
/// Retains at most `kMaxDiagnostics` entries for display while tracking
/// untruncated exit-code buckets across all accepted (non-tainted) diagnostics.
class Diagnostics
{
  public:
    static constexpr std::size_t kMaxDiagnostics = 10;

    /// Adds a diagnostic after normalizing empty code/category/severity fields.
    /// Diagnostics whose subject is tainted are suppressed. When at display
    /// capacity, evicts the last lowest-priority retained entry if the incoming
    /// diagnostic has strictly higher retention priority.
    void add(Diagnostic diagnostic);

    void add(std::string code, std::string message, std::optional<std::string> subject = std::nullopt,
             std::optional<SourceLocation> location = std::nullopt, std::optional<std::string> fix = std::nullopt);

    void add_warning(std::string code, std::string message, std::optional<std::string> subject = std::nullopt,
                     std::optional<SourceLocation> location = std::nullopt,
                     std::optional<std::string> fix = std::nullopt);

    /// Marks `subject` as tainted so subsequent cascaded diagnostics for the
    /// same subject are suppressed until `clear()` is called.
    void mark_tainted(const std::string &subject);
    [[nodiscard]] bool is_tainted(const std::string &subject) const;

    /// Appends all retained diagnostics and untruncated exit-code state from `other`.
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

    /// Removes all retained diagnostics in `category` and clears that category's
    /// tracked exit-code count.
    void remove_category(std::string_view category);

    /// Resets entries, taint set, tracked exit counts, truncation flag, and result payload.
    void clear();

    /// Returns the highest-precedence CLI exit code across all accepted diagnostics
    /// (`1` internal > `2` syntax > `3` validation > `4` unsupported > `6` analysis
    /// > `5` performance > `0` ok), independent of display-cap truncation.
    [[nodiscard]] int exit_code() const;

    [[nodiscard]] bool ok() const
    {
        return exit_code() == 0;
    }

  private:
    static constexpr std::size_t kExitBucketCount = 6;

    std::vector<Diagnostic> entries_;
    std::set<std::string> tainted_;
    std::array<std::size_t, kExitBucketCount> exit_counts_{};
    bool truncated_ = false;
    std::optional<std::string> result_json_;
};

} // namespace ptpn

#endif // PTPN_COMMON_DIAGNOSTICS_H
