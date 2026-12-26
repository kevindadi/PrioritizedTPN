// ============================================================================
// Module: cli/main.cpp
// Role:   CLI entry point for the `ptpn` executable. Dispatches parsed CLI11
//         subcommands, manages stdout/stderr stream hygiene, and emits the
//         versioned `ptpn-diagnostics` JSON envelope when requested.
// Invariants:
//   - `std::cout` is redirected to `std::cerr` ONLY when `diagnostics_stdout()`
//     is true (`--diagnostics json`), preserving normal stdout output when
//     only `--diagnostics-file PATH` is passed.
//   - Uncaught `std::exception` / unknown exceptions never leak uncaught out
//     of `main()`; in diagnostics mode they record `E-INT-001` into the JSON
//     envelope and return exit code 1.
//   - In diagnostics mode, any nonzero subcommand return code with an empty/ok
//     diagnostics collector synthesizes a fallback `E-INT-001` diagnostic so
//     envelope `ok`/`exit_code` never contradict the process exit code.
// ============================================================================

#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <string>
#include <vector>

#include <CLI/CLI.hpp>

#include "cli/commands.h"
#include "common/diagnostics.h"
#include "io/json_writers.h"

namespace
{

class ScopedCoutRedirect
{
  public:
    explicit ScopedCoutRedirect(bool enable) noexcept
    {
        if (enable)
        {
            saved_ = std::cout.rdbuf(std::cerr.rdbuf());
        }
    }

    ~ScopedCoutRedirect()
    {
        restore();
    }

    void restore() noexcept
    {
        if (saved_ != nullptr)
        {
            std::cout.rdbuf(saved_);
            saved_ = nullptr;
        }
    }

    ScopedCoutRedirect(const ScopedCoutRedirect &) = delete;
    ScopedCoutRedirect &operator=(const ScopedCoutRedirect &) = delete;

  private:
    std::streambuf *saved_ = nullptr;
};

void configure_logging(bool debug_mode, bool stderr_sink)
{
    auto sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
    if (!stderr_sink)
    {
        // Normal CLI mode keeps existing stdout logs unless diagnostics JSON uses stdout.
        auto out_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("ptpn", std::move(out_sink)));
    }
    else
    {
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("ptpn", std::move(sink)));
    }
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");
    spdlog::set_level(debug_mode ? spdlog::level::debug : spdlog::level::info);
}

int emit_diagnostics_envelope(ptpn::Diagnostics &diagnostics, bool to_stdout, const std::string &file_path,
                              int fallback_exit_code)
{
    if (!file_path.empty() && !ptpn::io::write_diagnostics_json(diagnostics, file_path))
    {
        std::cerr << "ERROR: Failed to write diagnostics file: " << file_path << '\n';
        diagnostics.add("E-INT-002", "failed to write diagnostics file: " + file_path, "output:" + file_path,
                        std::nullopt, "check that the output path is writable");
    }
    if (to_stdout)
    {
        const std::string rendered = ptpn::io::format_diagnostics_json(diagnostics, true);
        std::cout << rendered;
        std::cout.flush();
        if (!std::cout.good())
        {
            std::cerr << "ERROR: E-INT-002: failed to write diagnostics JSON to stdout\n";
            return 1;
        }
    }
    const int diag_exit = diagnostics.exit_code();
    return diag_exit != 0 ? diag_exit : fallback_exit_code;
}

} // namespace

int main(int argc, char **argv)
{
    CLI::App app{"PrioritizedTPN (ptpn) — Priority Time Petri Net Scheduler Analyzer"};
    app.require_subcommand(1);

    std::vector<std::unique_ptr<ptpn::cli::CommandHandler>> commands;
    ptpn::cli::register_all_commands(app, commands);

    CLI11_PARSE(app, argc, argv);

    ptpn::cli::CommandHandler *active = nullptr;
    for (const auto &cmd : commands)
    {
        if (cmd->parsed())
        {
            active = cmd.get();
            break;
        }
    }
    if (active == nullptr)
    {
        return 1;
    }

    const bool to_stdout = active->diagnostics_stdout();
    configure_logging(active->debug_mode(), to_stdout || active->logs_to_stderr());

    if (active->diagnostics_engaged())
    {
        ptpn::Diagnostics diagnostics;
        int rc = 1;
        {
            ScopedCoutRedirect redirect(to_stdout);
            try
            {
                rc = active->execute(&diagnostics);
            }
            catch (const std::exception &ex)
            {
                diagnostics.add("E-INT-001", std::string("uncaught exception: ") + ex.what(), "system:internal",
                                std::nullopt, "report this as an internal error");
                rc = 1;
            }
            catch (...)
            {
                diagnostics.add("E-INT-001", "unknown uncaught exception", "system:internal", std::nullopt,
                                "report this as an internal error");
                rc = 1;
            }
        }
        if (rc != 0 && diagnostics.exit_code() == 0)
        {
            diagnostics.add("E-INT-001",
                            "command failed with exit code " + std::to_string(rc) + " without a diagnostic",
                            "system:internal", std::nullopt, "report this failure; it has no specific diagnostic");
        }
        return emit_diagnostics_envelope(diagnostics, to_stdout, active->diagnostics_file(), rc);
    }

    try
    {
        return active->execute(nullptr);
    }
    catch (const std::exception &ex)
    {
        std::cerr << "ERROR: E-INT-001: uncaught exception: " << ex.what() << '\n';
        return 1;
    }
    catch (...)
    {
        std::cerr << "ERROR: E-INT-001: unknown uncaught exception\n";
        return 1;
    }
}
