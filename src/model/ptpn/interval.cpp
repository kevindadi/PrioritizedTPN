#include "model/ptpn/interval.h"

#include <sstream>

namespace ptpn::petri
{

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
