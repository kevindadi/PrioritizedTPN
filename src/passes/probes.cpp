#include "passes/probes.h"

namespace ptpn::passes {

std::vector<engine::JobClockProbe> build_job_probes(const petri::Net& /*net*/,
                                                  const lower::LoweringTrace& trace) {
  std::vector<engine::JobClockProbe> probes;
  probes.reserve(trace.tasks.size());
  for (const lower::TaskTrace& task : trace.tasks) {
    engine::JobClockProbe probe;
    probe.name = task.name;
    probe.core = task.core;
    probe.deadline = task.deadline;
    probe.period = task.period;
    probe.wcet = task.wcet;
    probe.entry_place = task.entry_place;
    probe.exit_place = task.exit_place;
    probe.in_flight_places = task.in_flight_places;
    probe.admitted_places = task.admitted_places;
    probe.probe_transitions = task.all_transitions;
    probe.exec_transitions = task.exec_transitions;
    probes.push_back(std::move(probe));
  }
  return probes;
}

}  // namespace ptpn::passes
