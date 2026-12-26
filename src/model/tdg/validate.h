// ============================================================================
// Module: model/tdg/validate.h
// Role:   Static structural and semantic validator for TDG graphs prior to
//         lowering, allocation, or inspection.
// ============================================================================

#ifndef PTPN_MODEL_TDG_VALIDATE_H
#define PTPN_MODEL_TDG_VALIDATE_H

#include <string>
#include <vector>

#include "common/diagnostics.h"
#include "model/tdg/graph.h"

namespace ptpn::tdg
{

/// Outcome of static TDG structural and semantic validation.
struct ValidationResult
{
    bool success = true;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;

    void add_error(std::string err)
    {
        success = false;
        errors.push_back(std::move(err));
    }

    void add_warning(std::string warn)
    {
        warnings.push_back(std::move(warn));
    }
};

/// Describes a task whose WCET intervals are marked `"pending"` and await measurement.
struct PendingMeasurement
{
    std::string task;
    int expected_segments = 1;
    std::vector<std::string> locks;
    std::string wcet_method;
    std::string wcet_artifact;
};

/// Returns the required segment count `2 * lock_count + 1` for a task holding `lock_count` locks.
[[nodiscard]] constexpr int expected_time_segment_count(std::size_t lock_count) noexcept
{
    return static_cast<int>(2 * lock_count + 1);
}

/// Validates platform configuration, scheduling policies, resource declarations,
/// task intervals, edges, bindings, and end-to-end chains.
ValidationResult validate_graph(const Graph &graph, bool allow_pending_time = false,
                                Diagnostics *diagnostics = nullptr);

/// Collects all tasks currently carrying `"pending"` WCET intervals.
std::vector<PendingMeasurement> collect_pending_measurements(const Graph &graph);

} // namespace ptpn::tdg

#endif // PTPN_MODEL_TDG_VALIDATE_H
