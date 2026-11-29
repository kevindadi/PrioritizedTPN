#ifndef APP_DESCRIBE_H
#define APP_DESCRIBE_H

#include <string>

#include "common/diagnostics.h"

namespace tdg {
class TDG;
}

namespace app {

struct DescribeOptions {
  std::string input_file;
  // Effective equal-priority tie mode (a command-line option, not a model
  // property), reported so the reader sees the semantics the analysis uses.
  std::string tie_mode = "fifo";
  // Optional policy override (`--policy`), applied before the description.
  std::string policy_override;
};

// Restates the model's actual semantics: cores and policy, per-task kind /
// core / priority / period / relative deadline / execution segments with lock
// nesting, release bindings, dependency edges (AND fork/join versus the
// token-consuming alternative/OR semantics of direct multi-edge wiring), lock
// usage, and validation notes.
std::string build_model_description(const tdg::TDG& tdg, const ptpn::Diagnostics& validation,
                                    const DescribeOptions& options = {});

// `ptpn describe -f model.json`: parse, validate, and print the semantic
// description. Returns the exit code to use when the diagnostics transport is
// not engaged.
int run_tdg_describe(const DescribeOptions& options, ptpn::Diagnostics* diagnostics);

}  // namespace app

#endif  // APP_DESCRIBE_H
