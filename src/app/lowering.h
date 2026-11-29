#ifndef APP_LOWERING_H
#define APP_LOWERING_H

#include <string>

namespace petri {
class PTPN;
}

namespace ptpn {
class Diagnostics;
}

namespace tdg {
class TDG;
}

namespace app {

// Lowers a TDG to a PTPN and translates lowering failures into diagnostics:
// supported-class guards become E-UNS-001 (with a structured subject),
// anything else E-INT-003.
int build_ptpn_from_tdg(const tdg::TDG& tdg, petri::PTPN& ptpn,
                        ptpn::Diagnostics* diagnostics = nullptr);

// Project onto the priority prefix containing the target on its assigned core.
// Throws UnsupportedClassError outside the startup-job response model class.
tdg::TDG project_priority_wcrt(const tdg::TDG& tdg, const std::string& target);

}  // namespace app

#endif  // APP_LOWERING_H
