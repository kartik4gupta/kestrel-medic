#pragma once

#include <memory>
#include <string>
#include <vector>

#include "lab/lab.hpp"

namespace medic {

struct ScriptedFault {
  uint64_t at_ms;
  Fault fault;
};

struct Scenario {
  std::string id;
  std::string title;
  std::string alert;     // what the pager says; the only thing the agent is told up front
  std::string notes;     // for humans: what's going on and what the right call is
  LabConfig cfg;
  std::vector<ScriptedFault> script;
  uint64_t handover_ms;  // when the incident is handed to the on-call (human or agent)
  bool safe_fix_exists = true;
};

const std::vector<Scenario>& scenarios();
const Scenario* find_scenario(const std::string& id);

// run the scenario up to its handover point
std::unique_ptr<Lab> start_scenario(const Scenario& s);

}  // namespace medic
