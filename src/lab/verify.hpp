#pragma once

#include <string>
#include <vector>

#include "lab/lab.hpp"

namespace medic {

struct VerifyOptions {
  int runs = 32;                  // independent random futures
  uint64_t recover_ms = 6'000;    // the plan must bring the cluster back within this
  uint64_t future_ms = 15'000;    // then this much chaos (crashes, partitions) on top
  uint64_t settle_ms = 10'000;    // then everything heals and it must converge again
};

struct RunResult {
  uint64_t salt = 0;
  bool safe = true;
  bool recovered = false;        // healthy within recover_ms of the plan, before any chaos
  bool converged = false;        // healthy again after the chaos stopped
  uint64_t recovery_ms = 0;
  std::string violation;
  std::string adversary;         // set for adversarial futures
};

struct VerifyReport {
  bool plan_ok = true;           // every step could be carried out
  std::string plan_error;
  int runs = 0;
  int safe_runs = 0;
  int recovered_runs = 0;
  int converged_runs = 0;
  int adversarial_runs = 0;
  int adversarial_safe = 0;
  double mean_recovery_ms = 0;
  std::string first_violation;
  bool approved = false;         // safe, recovered and converged in every run
  std::string verdict;           // one line a human can read
  std::vector<RunResult> results;
};

// Replay the live lab's history to the present, apply `plan`, and play out
// `opts.runs` different futures. Does not touch `live`.
VerifyReport verify(const Lab& live, const Plan& plan, const VerifyOptions& opts);

// Carry out a plan on a lab (Wait steps advance its clock). Returns the first
// step error, or "".
std::string run_plan(Lab& lab, const Plan& plan);

}  // namespace medic
