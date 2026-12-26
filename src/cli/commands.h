// ============================================================================
// Module: cli/commands.h
// Role:   Subcommand interface and registration entry point for the `ptpn`
//         CLI (`analyze`/`tdg`, `check`, `inspect`/`describe`, `allocate`,
//         `explain`).
// Invariants:
//   - `diagnostics_engaged()` is true whenever either `--diagnostics json` or
//     `--diagnostics-file PATH` was specified; `diagnostics_stdout()` is true
//     ONLY when `--diagnostics json` claims stdout for the JSON envelope.
//   - Subcommands suppress human-readable stdout output ONLY when
//     `diagnostics_stdout()` is true.
// ============================================================================

#ifndef PTPN_CLI_COMMANDS_H
#define PTPN_CLI_COMMANDS_H

#include <CLI/CLI.hpp>

#include "common/diagnostics.h"

namespace ptpn::cli
{

/// Abstract handler for a CLI11 subcommand (`check`, `inspect`, `analyze`,
/// `allocate`, `explain`).
class CommandHandler
{
  public:
    virtual ~CommandHandler() = default;
    virtual CLI::App *register_on(CLI::App &root) = 0;
    [[nodiscard]] virtual bool parsed() const = 0;
    [[nodiscard]] virtual bool diagnostics_engaged() const = 0;
    [[nodiscard]] virtual bool diagnostics_stdout() const = 0;
    [[nodiscard]] virtual const std::string &diagnostics_file() const = 0;
    [[nodiscard]] virtual bool debug_mode() const = 0;
    [[nodiscard]] virtual bool logs_to_stderr() const
    {
        return false;
    }
    virtual int execute(Diagnostics *diagnostics) = 0;
};

/// Registers all `ptpn` subcommands on `root` and appends their handlers.
void register_all_commands(CLI::App &root, std::vector<std::unique_ptr<CommandHandler>> &handlers);

} // namespace ptpn::cli

#endif // PTPN_CLI_COMMANDS_H
