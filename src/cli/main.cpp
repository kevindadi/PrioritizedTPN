#include <iostream>
#include <memory>
#include <optional>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <vector>

#include <CLI/CLI.hpp>

#include "cli/commands.h"
#include "common/diagnostics.h"
#include "io/json_writers.h"

namespace
{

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

    configure_logging(active->debug_mode(), active->diagnostics_engaged() || active->logs_to_stderr());

    if (active->diagnostics_engaged())
    {
        ptpn::Diagnostics diagnostics;
        std::streambuf *saved_cout = std::cout.rdbuf(std::cerr.rdbuf());
        int rc = 1;
        try
        {
            rc = active->execute(&diagnostics);
        }
        catch (...)
        {
            std::cout.rdbuf(saved_cout);
            throw;
        }
        std::cout.rdbuf(saved_cout);
        return emit_diagnostics_envelope(diagnostics, active->diagnostics_stdout(), active->diagnostics_file(), rc);
    }

    return active->execute(nullptr);
}
