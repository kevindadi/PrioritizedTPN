#include "common/diagnostics.h"

#include <algorithm>
#include <utility>

namespace ptpn
{

namespace
{

int category_rank(std::string_view category)
{
    if (category == "syntax")
    {
        return 5;
    }
    if (category == "validation")
    {
        return 4;
    }
    if (category == "unsupported")
    {
        return 3;
    }
    if (category == "analysis")
    {
        return 2;
    }
    if (category == "performance")
    {
        return 1;
    }
    return 0;
}

int exit_code_for_rank(int rank)
{
    switch (rank)
    {
    case 5:
        return 2;
    case 4:
        return 3;
    case 3:
        return 4;
    case 2:
        return 6;
    case 1:
        return 5;
    default:
        return 0;
    }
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
    if (entries_.size() >= kMaxDiagnostics)
    {
        truncated_ = true;
        return;
    }
    entries_.push_back(std::move(diagnostic));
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
    truncated_ = truncated_ || other.truncated_;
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
}

void Diagnostics::clear()
{
    entries_.clear();
    truncated_ = false;
    result_json_.reset();
}

int Diagnostics::exit_code() const
{
    int best_rank = 0;
    for (const Diagnostic &diagnostic : entries_)
    {
        if (diagnostic.category == "internal")
        {
            return 1;
        }
        if (diagnostic.category == "performance")
        {
            best_rank = std::max(best_rank, category_rank(diagnostic.category));
            continue;
        }
        if (diagnostic.severity != "error")
        {
            continue;
        }
        best_rank = std::max(best_rank, category_rank(diagnostic.category));
    }
    return exit_code_for_rank(best_rank);
}

} // namespace ptpn
