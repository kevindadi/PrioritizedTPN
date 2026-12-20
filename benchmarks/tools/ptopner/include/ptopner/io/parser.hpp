#pragma once

#include <optional>
#include <string>

#include "ptopner/core/config.hpp"
#include "ptopner/model/ptopn_model.hpp"

namespace ptopner {

struct ParseFailure {
  std::string message;
};

std::optional<PtopnModel> parse_ppn_file(const std::string& path,
                                         const RuntimeConfig& config = {});

}  // namespace ptopner
