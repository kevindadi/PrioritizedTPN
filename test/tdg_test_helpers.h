#ifndef PTPN_TEST_TDG_TEST_HELPERS_H
#define PTPN_TEST_TDG_TEST_HELPERS_H

#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <string_view>

#include "engine/explorer.h"
#include "io/tdg_json_reader.h"
#include "lower/lower.h"
#include "lower/trace.h"
#include "model/tdg/graph.h"
#include "passes/ext_schedulers/factory.h"
#include "passes/probes.h"
#include "verify/metrics.h"

namespace ptpn_test
{

inline ptpn::tdg::Graph load_tdg(const std::string &path, const ptpn::io::TdgReadOptions &opts = {})
{
    ptpn::Diagnostics diag;
    auto res = ptpn::io::read_tdg_json_file(path, opts, &diag);
    if (!res)
    {
        ADD_FAILURE() << "Failed to load TDG JSON file '" << path << "': " << res.error();
        return {};
    }
    return std::move(res).take();
}

inline ptpn::tdg::Graph parse_tdg(std::string_view json_text, const ptpn::io::TdgReadOptions &opts = {})
{
    ptpn::Diagnostics diag;
    auto res = ptpn::io::read_tdg_json_string(json_text, "<inline>", opts, &diag);
    if (!res)
    {
        ADD_FAILURE() << "Failed to parse TDG JSON: " << res.error();
        return {};
    }
    return std::move(res).take();
}

inline ptpn::lower::LoweredSystem lower_tdg_json(std::string_view json_text,
                                                 ptpn::petri::TieMode tie_mode = ptpn::petri::TieMode::Fifo)
{
    ptpn::io::TdgReadOptions read_opts;
    read_opts.validate = false;
    const ptpn::tdg::Graph graph = parse_tdg(json_text, read_opts);
    ptpn::lower::LowerOptions opts;
    opts.tie_mode = tie_mode;
    return ptpn::lower::lower_tdg(graph, opts);
}

inline ptpn::lower::LoweredSystem lower_tdg_file(const std::string &path,
                                                 ptpn::petri::TieMode tie_mode = ptpn::petri::TieMode::Fifo)
{
    const ptpn::tdg::Graph graph = load_tdg(path);
    ptpn::lower::LowerOptions opts;
    opts.tie_mode = tie_mode;
    return ptpn::lower::lower_tdg(graph, opts);
}

inline ptpn::engine::StateClassExplorer make_explorer(const ptpn::lower::LoweredSystem &sys,
                                                      ptpn::engine::ExplorationConfig config = {},
                                                      ptpn::engine::StateCanonicalizerFn canonicalizer = {})
{
    return ptpn::engine::StateClassExplorer(
        sys.net, config, ptpn::passes::ext::make_scheduler_rule(sys.trace.policy, sys.net, &sys.trace),
        ptpn::passes::build_job_probes(sys.net, sys.trace), std::move(canonicalizer));
}

inline ptpn::verify::MetricsAnalyzer make_metrics_analyzer(const ptpn::engine::StateClassExplorer &explorer,
                                                           const ptpn::lower::LoweredSystem &sys, bool exact,
                                                           bool wcrt_lb_valid = true)
{
    ptpn::verify::MetricsAnalyzer analyzer(explorer.graph(), sys.net, explorer.initial_vertices(), &sys.trace, exact,
                                           wcrt_lb_valid);
    analyzer.set_completion_observation(explorer.observation_active(),
                                        /*saturate=*/true);
    analyzer.set_graph_truncated(explorer.statistics().truncated);
    analyzer.set_certified_deadlock_vertex(explorer.statistics().certified_deadlock_vertex);
    analyzer.set_overflowed_places(explorer.statistics().overflowed_places);
    return analyzer;
}

} // namespace ptpn_test

#endif // PTPN_TEST_TDG_TEST_HELPERS_H
