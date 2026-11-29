#include "app/check_cmd.h"

#include <cstddef>
#include <memory>
#include <string>

#include "cli/command.h"
#include "cli/option_groups.h"

namespace cli {
namespace {

class CheckCommand final : public Command {
 public:
  CLI::App* add_to(CLI::App& root) override {
    app_ = root.add_subcommand("check",
                               "Parse and validate a TDG JSON model (no lowering or analysis)");
    app_->add_option("-f,--file", options_.input_file, "Input TDG JSON file")->required(true);
    add_diagnostics_options(app_, options_.diagnostics);
    app_->footer(
        "Examples:\n"
        "  ptpn check -f model.json\n"
        "  ptpn check -f model.json --diagnostics json\n"
        "  ptpn check -f model.json --diagnostics-file diagnostics.json\n"
        "\n"
        "Successful checks report `pending_measurements` for tasks declared with\n"
        "`\"wcet_kind\": \"pending\"` and `\"time\": []`.");
    return app_;
  }

  [[nodiscard]] bool parsed() const override {
    return app_ != nullptr && app_->parsed();
  }

  [[nodiscard]] bool diagnostics_engaged() const override {
    return options_.diagnostics.engaged();
  }

  [[nodiscard]] bool diagnostics_stdout() const override {
    return options_.diagnostics.output == "json";
  }

  [[nodiscard]] const std::string& diagnostics_file() const override {
    return options_.diagnostics.file;
  }

  [[nodiscard]] bool debug_mode() const override {
    return false;
  }

  [[nodiscard]] bool logs_to_stderr() const override {
    return true;
  }

  int run(ptpn::Diagnostics* diagnostics, std::size_t /*initial_memory*/) override {
    return app::run_tdg_check(options_, diagnostics);
  }

 private:
  CLI::App* app_ = nullptr;
  app::CheckCommandOptions options_;
};

}  // namespace

std::unique_ptr<Command> make_check_command() {
  return std::make_unique<CheckCommand>();
}

}  // namespace cli
