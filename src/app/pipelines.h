#ifndef APP_PIPELINES_H
#define APP_PIPELINES_H

#include <cstddef>
#include <string>

#include "app/analysis.h"
#include "app/common.h"

namespace ptpn {
class Diagnostics;
}

namespace app {

int run_tdg_pipeline(const std::string& input_file, PipelineOptions opts, size_t initial_memory,
                     ptpn::Diagnostics* diagnostics = nullptr);
int run_ptpn_pipeline(const std::string& input_file, const PipelineOptions& opts,
                      size_t initial_memory, ptpn::Diagnostics* diagnostics = nullptr);

}  // namespace app

#endif  // APP_PIPELINES_H
