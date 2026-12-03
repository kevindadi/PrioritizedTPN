#ifndef PTPN_PASSES_SYMMETRY_H
#define PTPN_PASSES_SYMMETRY_H

#include <cstddef>
#include <string>
#include <vector>

#include "engine/explorer.h"
#include "engine/state_class.h"
#include "lower/trace.h"
#include "model/ptpn/net.h"

namespace ptpn::passes
{

struct NetPermutation
{
    std::vector<std::size_t> places;
    std::vector<std::size_t> transitions;
};

struct SymmetryGroupElement
{
    NetPermutation forward;
    std::vector<std::size_t> place_inverse;
    std::vector<std::size_t> transition_inverse;
};

// Conservative task-symmetry quotient pass over (petri::Net, LoweringTrace).
class TaskSymmetry
{
  public:
    static constexpr std::size_t kMaxGroupOrder = 720; // |S_6|

    TaskSymmetry(const petri::Net &net, const lower::LoweringTrace &trace);

    [[nodiscard]] bool has_nontrivial_group() const noexcept
    {
        return elements_.size() > 1;
    }

    [[nodiscard]] std::size_t group_order() const noexcept
    {
        return elements_.size();
    }

    [[nodiscard]] const std::vector<std::vector<std::string>> &task_groups() const noexcept
    {
        return task_groups_;
    }

    [[nodiscard]] engine::StateClass canonicalize(engine::StateClass state) const;

    [[nodiscard]] engine::StateCanonicalizerFn as_canonicalizer() const;

  private:
    const petri::Net &net_;
    std::vector<SymmetryGroupElement> elements_;
    std::vector<std::vector<std::string>> task_groups_;

    [[nodiscard]] engine::StateClass apply(const engine::StateClass &state, const SymmetryGroupElement &element) const;
};

} // namespace ptpn::passes

#endif // PTPN_PASSES_SYMMETRY_H
