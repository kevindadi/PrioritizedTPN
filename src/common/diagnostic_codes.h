// ============================================================================
// Module: common/diagnostic_codes.h
// Role:   Static metadata catalog of all supported diagnostic codes served by
//         `ptpn explain` and structured diagnostics documentation.
// Invariants:
//   - Every code emitted by `ptpn` has a corresponding catalog entry in
//     `common/diagnostic_codes.inc` with accurate category, severity, stage,
//     trigger, subject pattern, and fix guidance.
//   - Severities follow the canonical vocabulary (`"error"`, `"warning"`, `"hint"`).
// ============================================================================

#ifndef COMMON_DIAGNOSTIC_CODES_H
#define COMMON_DIAGNOSTIC_CODES_H

#include <string>
#include <vector>

namespace ptpn
{

// One row of the diagnostic catalog served by `ptpn explain`.
struct DiagnosticCodeInfo
{
    std::string code;     // e.g. "E-VAL-015"
    std::string category; // syntax, validation, unsupported, analysis, performance, internal
    std::string severity; // error, warning, hint
    std::string stage;    // which stage or command emits it
    std::string trigger;  // when it is emitted
    std::string subject;  // subject / location form
    std::string fix;      // suggested fix
    std::string group;    // catalog section it belongs to
};

/// Returns every documented diagnostic code in documentation order.
const std::vector<DiagnosticCodeInfo> &diagnostic_code_catalog();

/// Returns the catalog entry for `code`, or nullptr when `code` is unknown.
const DiagnosticCodeInfo *find_diagnostic_code(const std::string &code);

} // namespace ptpn

#endif // COMMON_DIAGNOSTIC_CODES_H
