// ============================================================================
// Module: cli/commands.cpp
// Role:   CLI11 subcommand implementations (`analyze`/`tdg`, `check`,
//         `inspect`/`describe`, `allocate`, `explain`) bridging CLI flags to
//         `io/` readers/writers and `verify/` workflows.
// Invariants:
//   - Benchmark exit-code contract (`benchmarks/_common/runner.py`): when
//     neither `--diagnostics` nor `--diagnostics-file` is passed, `ptpn analyze`
//     returns exit code 0 after successfully completing analysis and writing
//     requested exports (even when the model is unschedulable or deadlocks).
//     Under diagnostics mode, exit codes follow `Diagnostics::exit_code()`.
//   - Stream hygiene: human-readable stdout output in `inspect` and `explain`
//     is suppressed ONLY when `diagnostics_stdout()` is true (`--diagnostics
//     json`), never merely when `--diagnostics-file` is specified.
//   - Flag conflicts (`--max-suspension-task` vs `--suspension-observer` on
//     different tasks; `--no-analysis` combined with analysis-requiring flags)
//     fail closed with `E-UNS-001` in diagnostics mode or exit code 1 in plain
//     CLI mode rather than silently ignoring user flags.
// ============================================================================

#include "cli/commands.h"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <memory>
#include <optional>
#include <spdlog/spdlog.h>
#include <sstream>
#include <string>
#include <vector>

#include "common/diagnostic_codes.h"
#include "common/diagnostics.h"
#include "common/platform.h"
#include "engine/explorer.h"
#include "io/dot_writers.h"
#include "io/json_writers.h"
#include "io/mermaid_writer.h"
#include "io/static_analysis_json.h"
#include "io/tdg_json_reader.h"
#include "model/ptpn/net.h"
#include "model/tdg/policy.h"
#include "model/tdg/validate.h"
#include "verify/allocation.h"
#include "verify/metrics.h"
#include "verify/workflows.h"

namespace ptpn::cli
{

namespace
{

struct DiagnosticsCliOptions
{
    std::string output;
    std::string file;

    [[nodiscard]] bool engaged() const noexcept
    {
        return !output.empty() || !file.empty();
    }
};

void add_diagnostics_flags(CLI::App *cmd, DiagnosticsCliOptions &opts)
{
    cmd->add_option("--diagnostics", opts.output, "Emit versioned diagnostics JSON envelope on stdout (json)")
        ->check(CLI::IsMember({"json"}));
    cmd->add_option("--diagnostics-file", opts.file, "Write versioned diagnostics JSON envelope to PATH");
}

tdg::SchedulePolicy parse_policy_flag(const std::string &value)
{
    const tdg::SchedulePolicy parsed = tdg::parse_schedule_policy(value);
    if (parsed == tdg::SchedulePolicy::Unknown)
    {
        throw CLI::ValidationError(
            value, "Expected fixed, fixed_prior_with_restart, fixed_prior_with_resume, fifo, rm, dm, edf, "
                   "llf, pip, pcp, or srp");
    }
    return parsed;
}

engine::CanonicalizationMode parse_canonicalization_flag(const std::string &value)
{
    if (value == "max-lower")
    {
        return engine::CanonicalizationMode::MaxLowerBound;
    }
    if (value == "intersection")
    {
        return engine::CanonicalizationMode::Intersection;
    }
    return engine::CanonicalizationMode::Equality;
}

verify::WorkflowReduction parse_reduction_flag(const std::string &value)
{
    if (value == "upper-bound")
    {
        return verify::WorkflowReduction::UpperBound;
    }
    if (value == "cone")
    {
        return verify::WorkflowReduction::Cone;
    }
    if (value == "symmetry")
    {
        return verify::WorkflowReduction::Symmetry;
    }
    if (value == "screen")
    {
        return verify::WorkflowReduction::Screen;
    }
    return verify::WorkflowReduction::None;
}

verify::AllocationObjective parse_objective_flag(const std::string &value)
{
    if (value == "max-utilization")
    {
        return verify::AllocationObjective::MaxUtilization;
    }
    if (value == "max-load")
    {
        return verify::AllocationObjective::MaxLoad;
    }
    return verify::AllocationObjective::MaxWcrt;
}

int emit_write_failure(Diagnostics *diagnostics, const std::string &label, const std::string &path)
{
    spdlog::warn("[OUTPUT] Failed to write {} to {}", label, path);
    std::cerr << "ERROR: Failed to write " << label << ": " << path << '\n';
    if (diagnostics != nullptr)
    {
        diagnostics->add("E-INT-002", "failed to write " + label + ": " + path, "output:" + path, std::nullopt,
                         "check that the output path is writable");
        return diagnostics->exit_code();
    }
    return 1;
}

// --- analyze (alias: tdg) --------------------------------------------------

class AnalyzeCommand final : public CommandHandler
{
  public:
    CLI::App *register_on(CLI::App &root) override
    {
        app_ = root.add_subcommand("analyze", "Lower and analyze a TDG JSON model");
        app_->alias("tdg");

        app_->add_option("-f,--file", input_file_, "Input TDG JSON file")->required(true);
        app_->add_option("-m,--max-states", max_states_, "Maximum number of state classes (default: 10000)");
        app_->add_flag("--no-analysis", skip_analysis_, "Skip state-class reachability analysis");
        app_->add_flag("--certify-periodic", certify_periodic_,
                       "Search for a concrete positive-time periodic noncompletion witness");
        app_->add_flag("--debug", debug_, "Enable debug logging");
        app_->add_option("--canonicalization", canonicalization_,
                         "Canonicalization mode: equality, max-lower, intersection")
            ->check(CLI::IsMember({"equality", "max-lower", "intersection"}));
        app_->add_option("--reduction", reduction_, "Reduction: none, upper-bound, cone, symmetry, screen")
            ->check(CLI::IsMember({"none", "upper-bound", "cone", "symmetry", "screen"}));
        app_->add_flag("--extrapolation", extrapolation_, "Enable k-extrapolation of clock zones");
        app_->add_flag("--keep-suspension-clocks", keep_suspension_clocks_,
                       "Keep suspension clocks w_t in the state-class DBM");
        app_->add_flag("--check-max-suspension", check_max_suspension_,
                       "Evaluate max continuous post-service suspension intervals and threshold verdicts");
        app_->add_option("--max-suspension-threshold", max_suspension_threshold_,
                         "Strict threshold theta for continuous suspension violation (> theta)")
            ->check(CLI::NonNegativeNumber);
        app_->add_option("--max-suspension-task", max_suspension_task_,
                         "Restrict continuous suspension check to a single task");
        app_->add_option("--suspension-observer", suspension_observer_task_,
                         "Track passive post-service suspension clock for a target task in the DBM");
        app_->add_option("--lp-budget", lp_query_budget_, "Maximum path-LP queries per window/episode analysis");
        recovery_cost_opt_ =
            app_->add_option("--recovery-cost", recovery_cost_,
                             "Fixed preemptible recovery service cost delta per true preemption resumption")
                ->check(CLI::NonNegativeNumber);
        app_->add_option("--horizon", time_horizon_, "WCRT time horizon bound")->check(CLI::NonNegativeNumber);
        tie_opt_ = app_->add_option("--tie", tie_mode_, "Equal-priority tie handling: fifo or arbitrary")
                       ->check(CLI::IsMember({"fifo", "arbitrary"}));
        app_->add_flag("--no-exact-wcrt", no_exact_wcrt_, "Disable completion observation; use dwell-DP WCRT bounds");
        app_->add_flag("--stop-on-miss", stop_on_miss_, "Stop exploration on the first certified miss or deadlock");
        app_->add_option("--timeout", timeout_seconds_, "Exploration wall-clock budget (seconds)")
            ->check(CLI::PositiveNumber);
        app_->add_option("--max-memory", max_memory_mb_, "Exploration RSS ceiling (MiB)")->check(CLI::PositiveNumber);

        const CLI::Validator non_empty(
            [](std::string &s) { return s.empty() ? std::string("Expected a task name") : std::string{}; }, "TASK");
        auto *prio_wcrt = app_->add_option("--priority-wcrt", priority_wcrt_task_,
                                           "Analyze one startup job, pruning independent lower-priority "
                                           "work")
                              ->check(non_empty);
        app_->add_option("--response-dominance", response_dominance_task_, "Analyze one job using age dominance")
            ->check(non_empty)
            ->excludes(prio_wcrt);

        app_->add_option("--policy", policy_str_, "Override TDG scheduling policy")
            ->transform([this](const std::string &v) {
                policy_override_ = parse_policy_flag(v);
                return v;
            });

        add_diagnostics_flags(app_, diagnostics_);
        app_->add_option("--export-tdg,--mermaid", export_tdg_, "Write TDG Mermaid flowchart (.mmd) to PATH");
        app_->add_option("--export-wcet", export_wcet_, "Write per-task WCET summary JSON to PATH");
        app_->add_option("--export-ptpn,--dot", export_ptpn_, "Write PTPN structure Graphviz DOT to PATH");
        app_->add_option("--export-scg,--scg-dot", export_scg_, "Write state-class reachability graph DOT to PATH");
        app_->add_option("--export-metrics,--metrics", export_metrics_, "Write performance metrics JSON to PATH");
        app_->add_option("--export-report", export_report_,
                         "Write dedicated static-analysis report JSON (schema ptpn.static-analysis v1) to PATH");
        app_->add_option("--export-telemetry", export_telemetry_, "Write detailed R3 telemetry JSON to PATH");
        app_->add_option("--ablate-target-task", ablate_target_task_,
                         "Run isolated DBM vs local-LP vs full-LP ablation on TASK");

        return app_;
    }

    [[nodiscard]] bool parsed() const override
    {
        return app_ != nullptr && app_->parsed();
    }
    [[nodiscard]] bool diagnostics_engaged() const override
    {
        return diagnostics_.engaged();
    }
    [[nodiscard]] bool diagnostics_stdout() const override
    {
        return diagnostics_.output == "json";
    }
    [[nodiscard]] const std::string &diagnostics_file() const override
    {
        return diagnostics_.file;
    }
    [[nodiscard]] bool debug_mode() const override
    {
        return debug_;
    }

    int execute(Diagnostics *diagnostics) override
    {
        if (!max_suspension_task_.empty() && !suspension_observer_task_.empty() &&
            max_suspension_task_ != suspension_observer_task_)
        {
            const std::string msg = "conflicting target tasks: --max-suspension-task ('" + max_suspension_task_ +
                                    "') differs from --suspension-observer ('" + suspension_observer_task_ + "')";
            if (diagnostics != nullptr)
            {
                diagnostics->add("E-UNS-001", msg, "option:max-suspension-task", std::nullopt,
                                 "specify the same task for both options or omit one of them");
                return diagnostics->exit_code();
            }
            std::cerr << "ERROR: " << msg << '\n';
            return 1;
        }

        if (skip_analysis_)
        {
            std::vector<std::string> conflicts;
            if (!export_scg_.empty())
            {
                conflicts.push_back("--export-scg");
            }
            if (!export_metrics_.empty())
            {
                conflicts.push_back("--export-metrics");
            }
            if (!export_report_.empty())
            {
                conflicts.push_back("--export-report");
            }
            if (!export_telemetry_.empty())
            {
                conflicts.push_back("--export-telemetry");
            }
            if (certify_periodic_)
            {
                conflicts.push_back("--certify-periodic");
            }
            if (!priority_wcrt_task_.empty())
            {
                conflicts.push_back("--priority-wcrt");
            }
            if (!response_dominance_task_.empty())
            {
                conflicts.push_back("--response-dominance");
            }
            if (!ablate_target_task_.empty())
            {
                conflicts.push_back("--ablate-target-task");
            }
            if (!conflicts.empty())
            {
                std::string joined;
                for (const std::string &flag : conflicts)
                {
                    if (!joined.empty())
                    {
                        joined += ", ";
                    }
                    joined += flag;
                }
                const std::string msg =
                    "--no-analysis cannot be combined with analysis-requiring option(s): " + joined;
                if (diagnostics != nullptr)
                {
                    diagnostics->add("E-UNS-001", msg, "option:no-analysis", std::nullopt,
                                     "remove --no-analysis or drop the analysis-requiring export/mode options");
                    return diagnostics->exit_code();
                }
                std::cerr << "ERROR: " << msg << '\n';
                return 1;
            }
        }

        Diagnostics report_diagnostics;
        Diagnostics *effective_diag =
            diagnostics != nullptr ? diagnostics : (!export_report_.empty() ? &report_diagnostics : nullptr);

        io::TdgReadOptions read_opts;
        read_opts.allow_pending_time = false;
        read_opts.policy_override = policy_override_;

        auto loaded = io::read_tdg_json_file(input_file_, read_opts, effective_diag);
        if (!loaded)
        {
            if (diagnostics == nullptr)
            {
                std::cerr << "ERROR: " << loaded.error() << '\n';
                return 1;
            }
            return diagnostics->exit_code();
        }
        const tdg::Graph graph = std::move(loaded).take();

        if (!export_tdg_.empty() && !io::write_tdg_mermaid(graph, export_tdg_))
        {
            return emit_write_failure(diagnostics, "TDG Mermaid", export_tdg_);
        }
        if (!export_wcet_.empty() && !io::write_wcet_json(graph, export_wcet_))
        {
            return emit_write_failure(diagnostics, "WCET JSON", export_wcet_);
        }

        const bool run_analysis = !skip_analysis_;
        const bool need_ptpn = run_analysis || !export_ptpn_.empty();
        if (!need_ptpn)
        {
            if (diagnostics != nullptr)
            {
                diagnostics->set_result_json(io::build_skipped_analysis_diagnostics_result_json(graph).dump());
                return diagnostics->exit_code();
            }
            return 0;
        }

        verify::AnalysisOptions opts;
        opts.run_analysis = run_analysis;
        opts.check_max_suspension = check_max_suspension_ || max_suspension_threshold_.has_value() ||
                                    !max_suspension_task_.empty() || !suspension_observer_task_.empty();
        opts.compute_metrics = !export_metrics_.empty() || !export_report_.empty() || !export_telemetry_.empty() ||
                               diagnostics != nullptr || !priority_wcrt_task_.empty() ||
                               !response_dominance_task_.empty() || !ablate_target_task_.empty() ||
                               certify_periodic_ || opts.check_max_suspension;
        opts.build_scg_graph = !export_scg_.empty();
        opts.canonicalization = parse_canonicalization_flag(canonicalization_);
        opts.reduction = parse_reduction_flag(reduction_);
        opts.tie_mode = petri::parse_tie_mode(tie_mode_);
        opts.tie_mode_explicit = (tie_opt_ != nullptr && tie_opt_->count() > 0);
        opts.extrapolation = extrapolation_;
        opts.project_suspension_clocks = !keep_suspension_clocks_;
        opts.max_suspension_threshold = max_suspension_threshold_;
        opts.max_suspension_task = max_suspension_task_;
        opts.suspension_observer_task = suspension_observer_task_;
        opts.lp_query_budget = lp_query_budget_;
        opts.recovery_cost = recovery_cost_;
        opts.recovery_cost_explicit = (recovery_cost_opt_ != nullptr && recovery_cost_opt_->count() > 0);
        opts.completion_observation = !no_exact_wcrt_;
        opts.stop_on_miss = stop_on_miss_;
        opts.certify_periodic = certify_periodic_;
        opts.time_horizon = time_horizon_;
        opts.max_states = max_states_;
        opts.budget.timeout_seconds = timeout_seconds_;
        opts.budget.max_memory_mb = max_memory_mb_;
        opts.priority_wcrt_task = priority_wcrt_task_;
        opts.response_dominance_task = response_dominance_task_;
        opts.ablate_target_task = ablate_target_task_;

        if (!export_telemetry_.empty())
        {
            tdg::Graph warm;
            warm.name = "r3_warmup";
            warm.platform.num_cpus = 1;
            warm.policy = tdg::SchedulePolicy::FixedResume;
            warm.has_policy = true;

            tdg::TaskSpec h;
            h.id = "W_H";
            h.core = 0;
            h.has_core = true;
            h.priority = 2;
            h.has_priority = true;
            h.time.push_back(tdg::TimeSegment{1, 1, true, std::nullopt});
            warm.add_task(std::move(h));

            tdg::TaskSpec l;
            l.id = "W_L";
            l.core = 0;
            l.has_core = true;
            l.priority = 1;
            l.has_priority = true;
            l.time.push_back(tdg::TimeSegment{2, 3, true, std::nullopt});
            warm.add_task(std::move(l));

            warm.start_bindings.push_back(tdg::StartBinding{"W_L", 1});
            warm.periodic_bindings.push_back(tdg::PeriodicBinding{"W_H", 5, 1, 0, false});

            verify::AnalysisOptions warm_opts;
            warm_opts.run_analysis = true;
            warm_opts.compute_metrics = true;
            warm_opts.canonicalization = engine::CanonicalizationMode::Equality;
            warm_opts.completion_observation = true;
            warm_opts.certify_periodic = true;
            warm_opts.max_states = 100;
            (void)verify::run_analysis_workflow(warm, warm_opts, nullptr);
        }

        auto wf = verify::run_analysis_workflow(graph, opts, effective_diag);
        if (!wf)
        {
            if (diagnostics == nullptr)
            {
                std::cerr << "ERROR: " << wf.error() << '\n';
                return 1;
            }
            return diagnostics->exit_code();
        }
        const auto &result = wf.value();

        if (debug_)
        {
            std::cout << result.system.net.to_string();
        }

        if (!export_ptpn_.empty() && !io::write_ptpn_dot(result.system.net, export_ptpn_, &result.system.trace))
        {
            return emit_write_failure(diagnostics, "PTPN DOT", export_ptpn_);
        }
        if (!export_scg_.empty() && result.graph.has_value() &&
            !io::write_scg_dot(*result.graph, result.system.net, export_scg_))
        {
            return emit_write_failure(diagnostics, "SCG DOT", export_scg_);
        }
        if (!export_metrics_.empty() && result.report.has_value() &&
            !io::write_metrics_json(*result.report, export_metrics_))
        {
            return emit_write_failure(diagnostics, "metrics JSON", export_metrics_);
        }
        if (!export_report_.empty() && result.report.has_value() &&
            !io::write_static_analysis_json(result, export_report_, effective_diag))
        {
            return emit_write_failure(diagnostics, "static analysis report JSON", export_report_);
        }
        if (!export_telemetry_.empty() && result.report.has_value() &&
            !io::write_telemetry_json(*result.report, export_telemetry_))
        {
            return emit_write_failure(diagnostics, "telemetry JSON", export_telemetry_);
        }

        if (diagnostics != nullptr)
        {
            if (result.report.has_value())
            {
                io::populate_analysis_diagnostics_result(*diagnostics, result);
            }
            else
            {
                // Under `--no-analysis --export-ptpn --diagnostics json`, populate the
                // skipped-analysis payload directly because `populate_analysis_diagnostics_result`
                // in `io/json_writers.cpp` currently returns early when `report` is empty.
                diagnostics->set_result_json(io::build_analysis_diagnostics_result_json(result).dump());
            }
            return diagnostics->exit_code();
        }
        // Benchmark & CLI contract (verified against benchmarks/_common/runner.py):
        // When `--diagnostics` / `--diagnostics-file` is NOT passed, `ptpn analyze`
        // returns exit code 0 after successfully completing analysis and writing
        // requested exports, even for unschedulable or deadlocking models.
        return 0;
    }

  private:
    CLI::App *app_ = nullptr;
    std::string input_file_;
    std::size_t max_states_ = 10000;
    bool skip_analysis_ = false;
    bool certify_periodic_ = false;
    bool debug_ = false;
    std::string canonicalization_ = "equality";
    std::string reduction_ = "none";
    bool extrapolation_ = false;
    bool keep_suspension_clocks_ = false;
    bool check_max_suspension_ = false;
    std::optional<double> max_suspension_threshold_;
    std::string max_suspension_task_;
    std::string suspension_observer_task_;
    std::size_t lp_query_budget_ = 4096;
    int recovery_cost_ = 0;
    CLI::Option *recovery_cost_opt_ = nullptr;
    std::optional<int> time_horizon_;
    std::string tie_mode_ = "fifo";
    CLI::Option *tie_opt_ = nullptr;
    bool no_exact_wcrt_ = false;
    bool stop_on_miss_ = false;
    std::optional<double> timeout_seconds_;
    std::optional<std::size_t> max_memory_mb_;
    std::string priority_wcrt_task_;
    std::string response_dominance_task_;
    std::string policy_str_;
    std::optional<tdg::SchedulePolicy> policy_override_;
    DiagnosticsCliOptions diagnostics_;
    std::string export_tdg_;
    std::string export_wcet_;
    std::string export_ptpn_;
    std::string export_scg_;
    std::string export_metrics_;
    std::string export_report_;
    std::string export_telemetry_;
    std::string ablate_target_task_;
};

// --- check ------------------------------------------------------------------

class CheckCommand final : public CommandHandler
{
  public:
    CLI::App *register_on(CLI::App &root) override
    {
        app_ = root.add_subcommand("check", "Parse and validate a TDG JSON model");
        app_->add_option("-f,--file", input_file_, "Input TDG JSON file")->required(true);
        add_diagnostics_flags(app_, diagnostics_);
        return app_;
    }

    [[nodiscard]] bool parsed() const override
    {
        return app_ != nullptr && app_->parsed();
    }
    [[nodiscard]] bool diagnostics_engaged() const override
    {
        return diagnostics_.engaged();
    }
    [[nodiscard]] bool diagnostics_stdout() const override
    {
        return diagnostics_.output == "json";
    }
    [[nodiscard]] const std::string &diagnostics_file() const override
    {
        return diagnostics_.file;
    }
    [[nodiscard]] bool debug_mode() const override
    {
        return false;
    }
    [[nodiscard]] bool logs_to_stderr() const override
    {
        return true;
    }

    int execute(Diagnostics *diagnostics) override
    {
        Diagnostics local;
        Diagnostics &collector = diagnostics != nullptr ? *diagnostics : local;

        io::TdgReadOptions opts;
        opts.allow_pending_time = true;
        opts.validate = false;
        auto loaded = io::read_tdg_json_file(input_file_, opts, &collector);
        if (!loaded)
        {
            if (diagnostics == nullptr)
            {
                std::cerr << "ERROR: Failed to parse JSON file: " << loaded.error() << '\n';
                return 1;
            }
            return collector.exit_code();
        }

        const tdg::ValidationResult validation =
            tdg::validate_graph(loaded.value(), /*allow_pending_time=*/true, &collector);
        if (!validation.success && collector.ok())
        {
            const std::string msg = !validation.errors.empty()
                                        ? validation.errors.front()
                                        : "TDG validation failed without emitting a structured diagnostic";
            collector.add("E-VAL-033", msg, "system:validation", std::nullopt,
                          "check every model field and structural constraint");
        }
        const std::size_t task_count = loaded.value().tasks().size();
        const std::size_t edge_count = loaded.value().edges.size();
        const bool ok = validation.success && collector.ok();
        if (ok)
        {
            io::populate_check_diagnostics_result(collector, loaded.value());
        }

        if (diagnostics == nullptr)
        {
            std::cerr << io::format_diagnostics_text(collector);
        }
        std::cerr << "TDG check: " << task_count << " tasks, " << edge_count << " edges, " << (ok ? "ok" : "failed")
                  << '\n';

        return diagnostics != nullptr ? collector.exit_code() : (ok ? 0 : 1);
    }

  private:
    CLI::App *app_ = nullptr;
    std::string input_file_;
    DiagnosticsCliOptions diagnostics_;
};

// --- inspect (alias: describe) ----------------------------------------------

class InspectCommand final : public CommandHandler
{
  public:
    CLI::App *register_on(CLI::App &root) override
    {
        app_ = root.add_subcommand("inspect", "Describe a TDG JSON model's effective semantics");
        app_->alias("describe");
        app_->add_option("-f,--file", input_file_, "Input TDG JSON file")->required(true);
        app_->add_option("--policy", policy_str_, "Override scheduling policy")
            ->transform([this](const std::string &v) {
                policy_override_ = parse_policy_flag(v);
                return v;
            });
        inspect_tie_opt_ = app_->add_option("--tie", tie_mode_, "Equal-priority tie handling (fifo or arbitrary)")
                               ->check(CLI::IsMember({"fifo", "arbitrary"}));
        add_diagnostics_flags(app_, diagnostics_);
        return app_;
    }

    [[nodiscard]] bool parsed() const override
    {
        return app_ != nullptr && app_->parsed();
    }
    [[nodiscard]] bool diagnostics_engaged() const override
    {
        return diagnostics_.engaged();
    }
    [[nodiscard]] bool diagnostics_stdout() const override
    {
        return diagnostics_.output == "json";
    }
    [[nodiscard]] const std::string &diagnostics_file() const override
    {
        return diagnostics_.file;
    }
    [[nodiscard]] bool debug_mode() const override
    {
        return false;
    }
    [[nodiscard]] bool logs_to_stderr() const override
    {
        return true;
    }

    int execute(Diagnostics *diagnostics) override
    {
        Diagnostics local;
        Diagnostics &collector = diagnostics != nullptr ? *diagnostics : local;

        io::TdgReadOptions opts;
        opts.allow_pending_time = true;
        opts.policy_override = policy_override_;
        auto loaded = io::read_tdg_json_file(input_file_, opts, &collector);
        if (!loaded)
        {
            if (diagnostics == nullptr)
            {
                std::cerr << io::format_diagnostics_text(collector);
                return 1;
            }
            return collector.exit_code();
        }
        const tdg::Graph &graph = loaded.value();
        const std::string effective_tie_str =
            (inspect_tie_opt_ != nullptr && inspect_tie_opt_->count() > 0)
                ? tie_mode_
                : (graph.platform.tie_mode.has_value() ? tdg::to_string(*graph.platform.tie_mode) : tie_mode_);
        const auto pending = tdg::collect_pending_measurements(graph);
        const std::string text = !pending.empty()
                                     ? io::format_pending_measurements_text(graph, pending, input_file_)
                                     : io::format_tdg_description(graph, collector, effective_tie_str, policy_str_);

        if (diagnostics != nullptr)
        {
            io::populate_inspect_diagnostics_result(collector, text);
            if (collector.exit_code() != 0)
            {
                return collector.exit_code();
            }
            if (diagnostics_stdout())
            {
                return 0;
            }
        }
        std::cout << text;
        return 0;
    }

  private:
    CLI::App *app_ = nullptr;
    std::string input_file_;
    std::string policy_str_;
    std::optional<tdg::SchedulePolicy> policy_override_;
    std::string tie_mode_ = "fifo";
    CLI::Option *inspect_tie_opt_ = nullptr;
    DiagnosticsCliOptions diagnostics_;
};

// --- allocate ---------------------------------------------------------------

class AllocateCommand final : public CommandHandler
{
  public:
    CLI::App *register_on(CLI::App &root) override
    {
        app_ = root.add_subcommand("allocate", "Search deterministic core allocations with exact PTPN analysis");
        app_->add_option("-f,--file", input_file_, "Input TDG JSON file")->required(true);
        app_->add_option("-o,--output", output_file_, "Output allocation report JSON")->required(true);
        app_->add_option("--objective", objective_str_,
                         "Objective: max-wcrt, max-utilization, max-load (default: max-wcrt)")
            ->check(CLI::IsMember({"max-wcrt", "max-utilization", "max-load"}))
            ->transform([this](const std::string &v) {
                objective_ = parse_objective_flag(v);
                return v;
            });
        app_->add_option("--max-candidates", max_candidates_, "Maximum candidate evaluations (default: 64)")
            ->check(CLI::Range(std::size_t{1}, std::size_t{1000000}));
        app_->add_option("--candidate-max-states", candidate_max_states_,
                         "State-class limit per candidate (default: 200000)")
            ->check(CLI::PositiveNumber);
        app_->add_flag("--require-certified-wcet", require_certified_wcet_,
                       "Require certified WCET provenance for best allocation");
        app_->add_flag("--debug", debug_, "Enable debug logging");
        add_diagnostics_flags(app_, diagnostics_);
        app_->add_option("--policy", policy_str_, "Override scheduling policy")
            ->transform([this](const std::string &v) {
                policy_override_ = parse_policy_flag(v);
                return v;
            });
        return app_;
    }

    [[nodiscard]] bool parsed() const override
    {
        return app_ != nullptr && app_->parsed();
    }
    [[nodiscard]] bool diagnostics_engaged() const override
    {
        return diagnostics_.engaged();
    }
    [[nodiscard]] bool diagnostics_stdout() const override
    {
        return diagnostics_.output == "json";
    }
    [[nodiscard]] const std::string &diagnostics_file() const override
    {
        return diagnostics_.file;
    }
    [[nodiscard]] bool debug_mode() const override
    {
        return debug_;
    }

    int execute(Diagnostics *diagnostics) override
    {
        io::TdgReadOptions read_opts;
        read_opts.allow_pending_time = false;
        read_opts.policy_override = policy_override_;
        auto loaded = io::read_tdg_json_file(input_file_, read_opts, diagnostics);
        if (!loaded)
        {
            if (diagnostics == nullptr)
            {
                std::cerr << "ERROR: " << loaded.error() << '\n';
                return 1;
            }
            return diagnostics->exit_code();
        }

        verify::AllocationOptions alloc_opts;
        alloc_opts.max_candidates = max_candidates_;
        alloc_opts.candidate_max_states = candidate_max_states_;
        alloc_opts.objective = objective_;
        alloc_opts.require_certified_wcet = require_certified_wcet_;

        const spdlog::level::level_enum previous = spdlog::get_level();
        if (!debug_)
        {
            spdlog::set_level(spdlog::level::warn);
        }
        const verify::AllocationReport report = verify::search_allocations(loaded.value(), alloc_opts);
        spdlog::set_level(previous);

        if (diagnostics != nullptr)
        {
            if (report.feasible_count == 0 || !report.best.has_value())
            {
                const std::string msg =
                    !report.reason.empty() ? report.reason : "no feasible core allocation found";
                diagnostics->add("R-ANA-008", msg, "system:allocation", std::nullopt,
                                 "widen task allowed_cores, relax deadlines or constraints, increase "
                                 "--max-candidates/--candidate-max-states, or certify task WCETs");
            }
            io::populate_allocation_diagnostics_result(*diagnostics, report);
        }

        if (!io::write_allocation_json(report, output_file_))
        {
            return emit_write_failure(diagnostics, "allocation report", output_file_);
        }

        return diagnostics != nullptr ? diagnostics->exit_code() : 0;
    }

  private:
    CLI::App *app_ = nullptr;
    std::string input_file_;
    std::string output_file_;
    std::string objective_str_ = "max-wcrt";
    verify::AllocationObjective objective_ = verify::AllocationObjective::MaxWcrt;
    std::size_t max_candidates_ = 64;
    std::size_t candidate_max_states_ = 200000;
    bool require_certified_wcet_ = false;
    bool debug_ = false;
    std::string policy_str_;
    std::optional<tdg::SchedulePolicy> policy_override_;
    DiagnosticsCliOptions diagnostics_;
};

// --- explain ----------------------------------------------------------------

std::string shorten_text(const std::string &text, std::size_t limit)
{
    if (text.size() <= limit)
    {
        return text;
    }
    std::size_t cut = text.rfind(' ', limit);
    if (cut == std::string::npos || cut < limit / 2)
    {
        cut = limit;
    }
    return text.substr(0, cut) + "...";
}

std::string detail_text(const DiagnosticCodeInfo &info)
{
    std::ostringstream out;
    out << info.code << "  [" << info.category << "/" << info.severity << "]\n";
    out << "  stage:   " << info.stage << "\n";
    out << "  trigger: " << info.trigger << "\n";
    out << "  subject: " << info.subject << "\n";
    out << "  fix:     " << info.fix << "\n";
    out << "  group:   " << info.group << "\n";
    return out.str();
}

class ExplainCommand final : public CommandHandler
{
  public:
    CLI::App *register_on(CLI::App &root) override
    {
        app_ = root.add_subcommand("explain", "Explain diagnostic codes (no code: list the catalog)");
        app_->add_option("codes", codes_, "Diagnostic code(s), e.g. E-VAL-015 R-ANA-002");
        add_diagnostics_flags(app_, diagnostics_);
        return app_;
    }

    [[nodiscard]] bool parsed() const override
    {
        return app_ != nullptr && app_->parsed();
    }
    [[nodiscard]] bool diagnostics_engaged() const override
    {
        return diagnostics_.engaged();
    }
    [[nodiscard]] bool diagnostics_stdout() const override
    {
        return diagnostics_.output == "json";
    }
    [[nodiscard]] const std::string &diagnostics_file() const override
    {
        return diagnostics_.file;
    }
    [[nodiscard]] bool debug_mode() const override
    {
        return false;
    }
    [[nodiscard]] bool logs_to_stderr() const override
    {
        return true;
    }

    int execute(Diagnostics *diagnostics) override
    {
        const std::vector<DiagnosticCodeInfo> &catalog = diagnostic_code_catalog();
        if (codes_.empty())
        {
            if (diagnostics != nullptr)
            {
                io::populate_explain_diagnostics_result(*diagnostics, catalog);
                if (diagnostics_stdout())
                {
                    return diagnostics->exit_code();
                }
            }
            std::ostringstream listing;
            std::string group;
            for (const DiagnosticCodeInfo &info : catalog)
            {
                if (info.group != group)
                {
                    group = info.group;
                    listing << "\n" << group << "\n";
                }
                listing << "  " << info.code << "  [" << info.category << "/" << info.severity << "]  "
                        << shorten_text(info.trigger, 78) << "\n";
            }
            std::cout << "diagnostic codes; 'ptpn explain CODE' for details\n" << listing.str();
            return diagnostics != nullptr ? diagnostics->exit_code() : 0;
        }

        std::vector<DiagnosticCodeInfo> entries;
        std::vector<std::string> unknown;
        for (const std::string &code : codes_)
        {
            if (const DiagnosticCodeInfo *info = find_diagnostic_code(code))
            {
                entries.push_back(*info);
            }
            else
            {
                unknown.push_back(code);
            }
        }

        if (!unknown.empty())
        {
            std::string joined;
            for (const std::string &code : unknown)
            {
                if (!joined.empty())
                {
                    joined += ", ";
                }
                joined += code;
            }
            if (diagnostics != nullptr)
            {
                diagnostics->add("E-SYN-003", "unknown diagnostic code(s): " + joined, "argument:" + unknown.front(),
                                 std::nullopt, "run 'ptpn explain' for the full catalog");
                return diagnostics->exit_code();
            }
            std::cerr << "ERROR: E-SYN-003: unknown diagnostic code(s): " << joined << '\n'
                      << "  fix: run 'ptpn explain' for the full catalog\n";
            return 2;
        }

        if (diagnostics != nullptr)
        {
            io::populate_explain_diagnostics_result(*diagnostics, entries);
            if (diagnostics_stdout())
            {
                return diagnostics->exit_code();
            }
        }
        for (const auto &info : entries)
        {
            std::cout << detail_text(info);
        }
        return diagnostics != nullptr ? diagnostics->exit_code() : 0;
    }

  private:
    CLI::App *app_ = nullptr;
    std::vector<std::string> codes_;
    DiagnosticsCliOptions diagnostics_;
};

} // namespace

void register_all_commands(CLI::App &root, std::vector<std::unique_ptr<CommandHandler>> &handlers)
{
    handlers.push_back(std::make_unique<AnalyzeCommand>());
    handlers.push_back(std::make_unique<CheckCommand>());
    handlers.push_back(std::make_unique<InspectCommand>());
    handlers.push_back(std::make_unique<AllocateCommand>());
    handlers.push_back(std::make_unique<ExplainCommand>());
    for (auto &cmd : handlers)
    {
        cmd->register_on(root);
    }
}

} // namespace ptpn::cli
