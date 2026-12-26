// =============================================================================
// file: src/model/ptpn/interval.cpp
// Human-readable formatting for `ptpn::petri::TimeInterval`.
// =============================================================================
#include "model/ptpn/interval.h"

#include <sstream>

namespace ptpn::petri
{

/// Formats `<earliest, latest>` using `[` / `(` and `]` / `)` delimiters,
/// rendering `kInfTime` as the UTF-8 infinity symbol `∞`.
std::string TimeInterval::to_string() const
{
    std::ostringstream oss;
    oss << (left_open ? "(" : "[") << earliest << ", ";
    if (latest == kInfTime)
    {
        oss << "∞";
    }
    else
    {
        oss << latest;
    }
    oss << (right_open ? ")" : "]");
    return oss.str();
}

} // namespace ptpn::petri
