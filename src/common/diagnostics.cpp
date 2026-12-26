// ============================================================================
// Module: common/diagnostics.cpp
// Role:   Implementation of severity-preserving `Diagnostics` collection,
//         category/severity classification, priority eviction, and untruncated
//         exit-code computation.
// Invariants:
//   - Every non-tainted diagnostic increments its corresponding exit bucket
//     even when dropped by `kMaxDiagnostics`, ensuring `exit_code()` and `ok()`
//     remain exact under truncation.
//   - Display eviction strictly prefers `internal` > `error` > `performance`
//     > `warning` > `hint`, evicting the last lowest-priority retained entry
//     to preserve chronological order among equal-priority entries.
//   - `append()` transfers both retained entries and already-dropped exit
//     counts from the source collector without double-counting.
// ============================================================================

#include "common/diagnostics.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>

namespace ptpn
{

namespace
{

enum ExitBucket : std::size_t
{
    kBucketInternal = 0,
    kBucketSyntax = 1,
    kBucketValidation = 2,
    kBucketUnsupported = 3,
    kBucketAnalysis = 4,
    kBucketPerformance = 5,
};

// Maps a category name to its exit-code bucket (regardless of severity).
std::optional<std::size_t> category_bucket_for(std::string_view category) noexcept
{
    if (category == "internal")
    {
        return kBucketInternal;
    }
    if (category == "syntax")
    {
        return kBucketSyntax;
    }
    if (category == "validation")
    {
        return kBucketValidation;
    }
    if (category == "unsupported")
    {
        return kBucketUnsupported;
    }
    if (category == "analysis")
    {
        return kBucketAnalysis;
    }
    if (category == "performance")
    {
        return kBucketPerformance;
    }
    return std::nullopt;
}

// Returns the exit-code bucket contributed by a (category, severity) pair,
// or nullopt when the diagnostic does not induce a nonzero exit code.
std::optional<std::size_t> exit_bucket_for(std::string_view category, std::string_view severity) noexcept
{
    if (category == "internal")
    {
        return kBucketInternal;
    }
    if (category == "performance")
    {
        return kBucketPerformance;
    }
    if (severity != "error")
    {
        return std::nullopt;
    }
    return category_bucket_for(category);
}

// Display retention priority: internal (5) > error (4) > performance (3) > warning (2) > hint (1).
int retention_priority(const Diagnostic &diagnostic) noexcept
{
    if (diagnostic.category == "internal")
    {
        return 5;
    }
    if (diagnostic.severity == "error")
    {
        return 4;
    }
    if (diagnostic.category == "performance")
    {
        return 3;
    }
    if (diagnostic.severity == "warning")
    {
        return 2;
    }
    return 1;
}

} // namespace

std::string category_for_code(std::string_view code)
{
    if (code.starts_with("E-SYN-"))
    {
        return "syntax";
    }
    if (code.starts_with("E-VAL-"))
    {
        return "validation";
    }
    if (code.starts_with("E-UNS-"))
    {
        return "unsupported";
    }
    if (code.starts_with("E-PERF-"))
    {
        return "performance";
    }
    if (code.starts_with("R-ANA-"))
    {
        return "analysis";
    }
    if (code.starts_with("E-INT-"))
    {
        return "internal";
    }
    return "internal";
}

std::string severity_for_category(std::string_view category)
{
    return category == "performance" ? "warning" : "error";
}

void Diagnostics::add(Diagnostic diagnostic)
{
    if (diagnostic.code.empty())
    {
        diagnostic.code = "E-INT-000";
    }
    if (diagnostic.category.empty())
    {
        diagnostic.category = category_for_code(diagnostic.code);
    }
    if (diagnostic.severity.empty())
    {
        diagnostic.severity = severity_for_category(diagnostic.category);
    }
    if (diagnostic.subject.has_value() && is_tainted(diagnostic.subject.value()))
    {
        return;
    }

    if (const auto bucket = exit_bucket_for(diagnostic.category, diagnostic.severity))
    {
        ++exit_counts_[*bucket];
    }

    if (entries_.size() < kMaxDiagnostics)
    {
        entries_.push_back(std::move(diagnostic));
        return;
    }

    truncated_ = true;
    const int incoming_prio = retention_priority(diagnostic);
    std::size_t evict_idx = 0;
    int lowest_prio = retention_priority(entries_.front());
    for (std::size_t i = 1; i < entries_.size(); ++i)
    {
        const int prio = retention_priority(entries_[i]);
        // Use `<=` so ties evict the last lowest-priority entry, preserving earlier FIFO order.
        if (prio <= lowest_prio)
        {
            lowest_prio = prio;
            evict_idx = i;
        }
    }
    if (incoming_prio > lowest_prio)
    {
        entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(evict_idx));
        entries_.push_back(std::move(diagnostic));
    }
}

void Diagnostics::add(std::string code, std::string message, std::optional<std::string> subject,
                      std::optional<SourceLocation> location, std::optional<std::string> fix)
{
    Diagnostic diagnostic;
    diagnostic.code = std::move(code);
    diagnostic.message = std::move(message);
    diagnostic.subject = std::move(subject);
    diagnostic.location = std::move(location);
    diagnostic.fix = std::move(fix);
    add(std::move(diagnostic));
}

void Diagnostics::add_warning(std::string code, std::string message, std::optional<std::string> subject,
                              std::optional<SourceLocation> location, std::optional<std::string> fix)
{
    Diagnostic diagnostic;
    diagnostic.code = std::move(code);
    diagnostic.message = std::move(message);
    diagnostic.subject = std::move(subject);
    diagnostic.location = std::move(location);
    diagnostic.fix = std::move(fix);
    diagnostic.severity = "warning";
    add(std::move(diagnostic));
}

void Diagnostics::mark_tainted(const std::string &subject)
{
    tainted_.insert(subject);
}

bool Diagnostics::is_tainted(const std::string &subject) const
{
    return tainted_.contains(subject);
}

void Diagnostics::append(const Diagnostics &other)
{
    if (this == &other)
    {
        return;
    }
    truncated_ = truncated_ || other.truncated_;

    // Carry forward exit-code counts for diagnostics dropped before `other` was appended.
    std::array<std::size_t, kExitBucketCount> retained_counts{};
    for (const Diagnostic &diagnostic : other.entries_)
    {
        if (const auto bucket = exit_bucket_for(diagnostic.category, diagnostic.severity))
        {
            ++retained_counts[*bucket];
        }
    }
    for (std::size_t i = 0; i < kExitBucketCount; ++i)
    {
        if (other.exit_counts_[i] > retained_counts[i])
        {
            exit_counts_[i] += (other.exit_counts_[i] - retained_counts[i]);
        }
    }

    for (const Diagnostic &diagnostic : other.entries_)
    {
        add(diagnostic);
    }
}

void Diagnostics::set_result_json(std::string json_text)
{
    result_json_ = std::move(json_text);
}

void Diagnostics::remove_category(std::string_view category)
{
    std::erase_if(entries_, [&](const Diagnostic &diagnostic) { return diagnostic.category == category; });
    if (const auto bucket = category_bucket_for(category))
    {
        exit_counts_[*bucket] = 0;
    }
}

void Diagnostics::clear()
{
    entries_.clear();
    tainted_.clear();
    exit_counts_.fill(0);
    truncated_ = false;
    result_json_.reset();
}

int Diagnostics::exit_code() const
{
    if (exit_counts_[kBucketInternal] > 0)
    {
        return 1;
    }
    if (exit_counts_[kBucketSyntax] > 0)
    {
        return 2;
    }
    if (exit_counts_[kBucketValidation] > 0)
    {
        return 3;
    }
    if (exit_counts_[kBucketUnsupported] > 0)
    {
        return 4;
    }
    if (exit_counts_[kBucketAnalysis] > 0)
    {
        return 6;
    }
    if (exit_counts_[kBucketPerformance] > 0)
    {
        return 5;
    }
    return 0;
}

} // namespace ptpn
