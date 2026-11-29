#ifndef APP_CHECK_CMD_H
#define APP_CHECK_CMD_H

#include <string>

#include "app/common.h"

namespace ptpn {
class Diagnostics;
}

namespace app {

struct CheckCommandOptions {
  std::string input_file;
  DiagnosticsOptions diagnostics;
};

// Runs the TDG JSON front-end only: parse -> validate (allowing pending
// timing declarations). No lowering or analysis is performed; `ptpn tdg` owns
// the full pipeline.
//
// When `diagnostics` is null (no envelope engaged) failures are printed to
// stderr in the legacy format and the function returns 0/1. When a collector
// is provided, the collector carries the versioned outcome (syntax 2,
// validation 3) and a successful check stores `result.pending_measurements`
// for tasks declaring `"wcet_kind": "pending"` with `"time": []`.
int run_tdg_check(const CheckCommandOptions& opts, ptpn::Diagnostics* diagnostics);

}  // namespace app

#endif  // APP_CHECK_CMD_H
