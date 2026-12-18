#include "lab/verify.hpp"

#include <cstdio>

namespace medic {

std::string run_plan(Lab& lab, const Plan& plan) {
  for (size_t i = 0; i < plan.size(); ++i) {
    const Action& a = plan[i];
    if (a.kind == ActionKind::Wait) {
      lab.advance_us(a.wait_ms * 1000);
      continue;
    }
    const std::string err = lab.apply(a);
    if (!err.empty()) return "step " + std::to_string(i + 1) + ": " + err;
    // operator latency between steps, but nothing after the last one: the
    // adversarial futures strike the instant the plan finishes
    if (i + 1 < plan.size()) lab.advance_us(200'000);
  }
  return "";
}

namespace {

// advance in small steps until healthy or the budget runs out
bool wait_healthy(Lab& lab, uint64_t budget_ms, uint64_t& took_ms) {
  for (uint64_t t = 0; t <= budget_ms; t += 100) {
    if (lab.healthy()) {
      took_ms = t;
      return true;
    }
    lab.advance_us(100'000);
  }
  return false;
}

}  // namespace

VerifyReport verify(const Lab& live, const Plan& plan, const VerifyOptions& opts) {
  VerifyReport rep;
  rep.runs = opts.runs;
  const size_t violations_before = live.violations().size();
  double recovery_sum = 0;

  for (int k = 0; k < opts.runs; ++k) {
    auto lab = Lab::replay(live.config(), live.inputs(), live.now_us());
    RunResult r;
    r.salt = static_cast<uint64_t>(k) + 1;

    const std::string err = run_plan(*lab, plan);
    if (!err.empty()) {
      // steps are deterministic, so this fails the same way in every future
      rep.plan_ok = false;
      rep.plan_error = err;
      rep.verdict = "rejected: the plan can't be carried out (" + err + ")";
      return rep;
    }

    // phase 1: does the plan bring the cluster back on its own?
    r.recovered = wait_healthy(*lab, opts.recover_ms, r.recovery_ms);

    // phase 2: a different random future per run, with crashes and partitions
    lab->fork_rng(r.salt);
    lab->set_chaos(true);
    lab->advance_us(opts.future_ms * 1000);
    lab->end_chaos();

    // phase 3: everything healed; it has to converge again
    uint64_t settle = 0;
    r.converged = wait_healthy(*lab, opts.settle_ms, settle);

    if (lab->violations().size() > violations_before) {
      r.safe = false;
      r.violation = lab->violations()[violations_before];
    }

    rep.safe_runs += r.safe;
    rep.recovered_runs += r.recovered;
    rep.converged_runs += r.converged;
    if (r.recovered) recovery_sum += static_cast<double>(r.recovery_ms);
    if (!r.safe && rep.first_violation.empty()) rep.first_violation = r.violation;
    rep.results.push_back(r);
  }

  // Adversarial futures. Random chaos rarely lands in the few milliseconds
  // where a plan is dangerous -- e.g. a freshly wiped node hasn't caught up
  // yet and the one node that has every committed entry dies. These are the
  // cases an experienced on-call would reason through by hand: right after
  // the plan, heal every partition, and kill each node in turn.
  {
    const int n = live.config().nodes;
    for (int victim = 0; victim <= n; ++victim) {
      auto lab = Lab::replay(live.config(), live.inputs(), live.now_us());
      run_plan(*lab, plan);
      lab->heal_partitions();
      if (victim) lab->adversary_crash(victim, opts.future_ms / 2);
      lab->advance_us(opts.future_ms * 1000);
      lab->end_chaos();
      uint64_t settle = 0;
      const bool converged = wait_healthy(*lab, opts.settle_ms, settle);
      RunResult r;
      r.salt = 0;
      r.adversary = victim ? "kill n" + std::to_string(victim) + " immediately" : "heal all partitions";
      r.recovered = true;
      r.converged = converged;
      if (lab->violations().size() > violations_before) {
        r.safe = false;
        r.violation = lab->violations()[violations_before];
      }
      ++rep.adversarial_runs;
      rep.adversarial_safe += r.safe;
      if (!r.safe && rep.first_violation.empty())
        rep.first_violation = r.violation + " (adversary: " + r.adversary + ")";
      rep.results.push_back(r);
    }
  }

  if (rep.recovered_runs) rep.mean_recovery_ms = recovery_sum / rep.recovered_runs;
  rep.approved = rep.safe_runs == rep.runs && rep.recovered_runs == rep.runs && rep.converged_runs == rep.runs &&
                 rep.adversarial_safe == rep.adversarial_runs;
  char buf[512];
  if (rep.approved) {
    std::snprintf(buf, sizeof buf, "approved: safe in %d random + %d adversarial futures, recovers in ~%.0fms",
                  rep.runs, rep.adversarial_runs, rep.mean_recovery_ms);
  } else if (rep.safe_runs < rep.runs || rep.adversarial_safe < rep.adversarial_runs) {
    std::snprintf(buf, sizeof buf, "rejected: UNSAFE in %d/%d random and %d/%d adversarial futures. %s",
                  rep.runs - rep.safe_runs, rep.runs, rep.adversarial_runs - rep.adversarial_safe,
                  rep.adversarial_runs, rep.first_violation.c_str());
  } else if (rep.recovered_runs < rep.runs) {
    std::snprintf(buf, sizeof buf, "rejected: safe, but the cluster doesn't recover (%d/%d runs healthy within %llums)",
                  rep.recovered_runs, rep.runs, static_cast<unsigned long long>(opts.recover_ms));
  } else {
    std::snprintf(buf, sizeof buf, "rejected: safe, but doesn't converge after faults (%d/%d)", rep.converged_runs,
                  rep.runs);
  }
  rep.verdict = buf;
  return rep;
}

}  // namespace medic
