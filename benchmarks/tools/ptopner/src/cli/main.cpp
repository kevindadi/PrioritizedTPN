#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>

#include "ptopner/core/config.hpp"
#include "ptopner/graph/state_graph.hpp"
#include "ptopner/io/parser.hpp"
#include "ptopner/io/reporter.hpp"
#include "ptopner/verify/verifier.hpp"

namespace {

struct CliOptions {
  std::string command = "verify";
  std::string model_path;
  bool json = false;
  bool quiet = false;
  bool legacy_compat = false;
  ptopner::RuntimeConfig config;
};

void print_usage() {
  std::printf("Usage:\n");
  std::printf("  ptopner verify <model.ppn> [--json] [--quiet]\n");
  std::printf("  ptopner graph <model.ppn> [--quiet]\n");
  std::printf("  ptopner <model.ppn>              (deprecated, runs verify)\n");
  std::printf("Options:\n");
  std::printf("  --max-markings N   Maximum markings (default %d)\n",
              ptopner::kDefaultMaxMarkings);
}

CliOptions parse_cli(int argc, char** argv) {
  CliOptions options;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "verify") == 0 || std::strcmp(argv[i], "graph") == 0) {
      options.command = argv[i];
      continue;
    }
    if (std::strcmp(argv[i], "--json") == 0) {
      options.json = true;
      continue;
    }
    if (std::strcmp(argv[i], "--quiet") == 0) {
      options.quiet = true;
      continue;
    }
    if (std::strncmp(argv[i], "--max-markings=", 15) == 0) {
      options.config.max_markings = std::atoi(argv[i] + 15);
      continue;
    }
    if (options.model_path.empty()) {
      options.model_path = argv[i];
      options.legacy_compat = true;
    }
  }

  if (options.model_path.empty()) {
    static char buffer[512] = {};
    std::printf("Input a file storing a PToPN and some (at most three) formulas: ");
    if (std::scanf("%511s", buffer) == 1) {
      options.model_path = buffer;
      options.legacy_compat = true;
    }
  }

  return options;
}

int run_verify(const CliOptions& options) {
  const auto model = ptopner::parse_ppn_file(options.model_path, options.config);
  if (!model.has_value()) {
    std::printf("Failed to parse model: %s\n", options.model_path.c_str());
    return 1;
  }

  if (model->formulas().empty()) {
    std::printf("No formulas found in model file: %s\n", options.model_path.c_str());
    std::printf("Use `ptopner graph` to export the reachability graph only.\n");
    return 1;
  }

  const ptopner::StateGraph graph = ptopner::StateGraph::build(*model, options.config);
  if (graph.hit_marking_limit()) {
    std::printf("The number of states exceeded max-markings=%d\n", options.config.max_markings);
    return 1;
  }

  ptopner::VerifyReport report;
  report.model_path = options.model_path;
  report.graph = graph;
  report.verdicts = ptopner::verify_model(options.model_path, *model, graph);

  if (options.json) {
    ptopner::print_verify_json(report);
  } else if (!options.quiet) {
    ptopner::print_verify_text(report);
  }

  return 0;
}

int run_graph(const CliOptions& options) {
  const auto model = ptopner::parse_ppn_file(options.model_path, options.config);
  if (!model.has_value()) {
    std::printf("Failed to parse model: %s\n", options.model_path.c_str());
    return 1;
  }

  const ptopner::StateGraph graph = ptopner::StateGraph::build(*model, options.config);
  if (!options.quiet) {
    ptopner::print_graph_text(graph, *model);
  }
  return graph.hit_marking_limit() ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  const CliOptions options = parse_cli(argc, argv);
  if (options.model_path.empty()) {
    print_usage();
    return 1;
  }

  if (options.legacy_compat && argc >= 2 && std::strcmp(argv[1], "verify") != 0 &&
      std::strcmp(argv[1], "graph") != 0) {
    std::printf(
        "Note: `ptopner <file>` is deprecated. Use `ptopner verify <file>` instead.\n");
  }

  if (options.command == "graph") {
    return run_graph(options);
  }
  return run_verify(options);
}
