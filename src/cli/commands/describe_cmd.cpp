#include "app/describe.h"

#include <cstddef>
#include <memory>
#include <string>

#include "cli/command.h"
#include "cli/option_groups.h"

namespace cli {
namespace {

class DescribeCommand final : public Command {
 public:
  CLI::App* add_to(CLI::App& root) override {
    app_ = root.add_subcommand(
        "describe", "Restate a TDG JSON model's actual analysis semantics in plain text");
    app_->add_option("-f,--file", options_.input_file, "Input TDG JSON file")->required(true);
    app_->add_option("--policy", policy_,
                     "Describe the model as if this policy were selected (reports computed "
                     "priorities)")
        ->transform([this](const std::string& value) {
          parse_policy_option(value);
          options_.policy_override = value;
          return value;
        });
    app_->add_option("--tie", tie_mode_,
                     "Equal-priority tie handling the description should assume (fifo or "
                     "arbitrary)")
        ->check(CLI::IsMember({"fifo", "arbitrary"}));
    add_diagnostics_options(app_, diagnostics_);
    app_->footer(
        "The description reflects what the analyzer will execute: cores, allowed_cores,\n"
        "priorities after policy resolution, each task's execution segments with lock\n"
        "nesting, release bindings, AND fork/join versus token-consuming alternative/OR\n"
        "wiring, and validation warnings.\n"
        "\n"
        "Examples:\n"
        "  ptpn describe -f model.json\n"
        "  ptpn describe -f model.json --policy rm --tie fifo\n"
        "  ptpn describe -f model.json --diagnostics json");
    return app_;
  }

  [[nodiscard]] bool parsed() const override {
    return app_ != nullptr && app_->parsed();
  }

  [[nodiscard]] bool diagnostics_engaged() const override {
    return diagnostics_.engaged();
  }

  [[nodiscard]] bool diagnostics_stdout() const override {
    return diagnostics_.output == "json";
  }

  [[nodiscard]] const std::string& diagnostics_file() const override {
    return diagnostics_.file;
  }

  [[nodiscard]] bool debug_mode() const override {
    return false;
  }

  [[nodiscard]] bool logs_to_stderr() const override {
    return true;
  }

  int run(ptpn::Diagnostics* diagnostics, std::size_t /*initial_memory*/) override {
    options_.tie_mode = tie_mode_;
    return app::run_tdg_describe(options_, diagnostics);
  }

 private:
  CLI::App* app_ = nullptr;
  app::DescribeOptions options_;
  app::DiagnosticsOptions diagnostics_;
  std::string policy_;
  std::string tie_mode_ = "fifo";
};

}  // namespace

std::unique_ptr<Command> make_describe_command() {
  return std::make_unique<DescribeCommand>();
}

}  // namespace cli
