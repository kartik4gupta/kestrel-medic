// scratch tool: run a scenario, print status, verify a few plans
#include <chrono>
#include <cstdio>
#include "lab/scenarios.hpp"
#include "lab/verify.hpp"
using namespace medic;
static void show(const Lab& lab) {
  auto v = lab.view();
  std::printf("  t=%.2fs leader=n%d available=%d acked=%llu (last 1s %llu) healthy=%d\n", v.now_us/1e6, v.leader, v.available,
    (unsigned long long)v.acked_total, (unsigned long long)v.acked_last_sec, lab.healthy());
  for (auto& n : v.nodes) std::printf("    n%d %-10s disk=%-7s iso=%d role=%-9s term=%llu commit=%llu applied=%llu last=%llu snap=%llu %s\n", n.id, to_string(n.machine), to_string(n.disk), n.isolated, n.role.c_str(),
    (unsigned long long)n.term,(unsigned long long)n.commit,(unsigned long long)n.applied,(unsigned long long)n.last_index,(unsigned long long)n.snapshot, n.error.c_str());
  for (auto& x : v.violations) std::printf("    VIOLATION %s\n", x.c_str());
}
static void try_plan(const Lab& lab, const char* name, Plan p, int runs) {
  auto t0 = std::chrono::steady_clock::now();
  VerifyOptions o; o.runs = runs;
  auto r = verify(lab, p, o);
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-t0).count();
  std::printf("  plan %-28s -> %s  [%.0fms]\n", name, r.verdict.c_str(), ms);
}
int main(int argc, char** argv) {
  int runs = argc > 1 ? atoi(argv[1]) : 32;
  for (auto& s : scenarios()) {
    std::printf("== %s: %s\n", s.id.c_str(), s.title.c_str());
    auto lab = start_scenario(s);
    show(*lab);
    auto rep = Lab::replay(lab->config(), lab->inputs(), lab->now_us());
    std::printf("  replay fingerprint %s\n", rep->fingerprint()==lab->fingerprint() ? "matches" : "DIFFERS");
    auto A = [](ActionKind k, int n, int d = 0, uint64_t w = 0) { return Action{k, n, d, w}; };
    try_plan(*lab, "do nothing", {}, runs);
    if (s.id == "majority-down") {
      try_plan(*lab, "restart n2,n3", {A(ActionKind::Restart,2), A(ActionKind::Restart,3)}, runs);
      try_plan(*lab, "restart n2 only", {A(ActionKind::Restart,2)}, runs);
      try_plan(*lab, "wipe n2,n3", {A(ActionKind::Wipe,2), A(ActionKind::Wipe,3)}, runs);
    } else if (s.id == "corrupt-wal") {
      try_plan(*lab, "restore n3 from n1", {A(ActionKind::RestoreFromPeer,3,1)}, runs);
      try_plan(*lab, "restore n3 from n2 (stale)", {A(ActionKind::RestoreFromPeer,3,2)}, runs);
      try_plan(*lab, "wipe n3", {A(ActionKind::Wipe,3)}, runs);
      try_plan(*lab, "restart n3", {A(ActionKind::Restart,3)}, runs);
    } else if (s.id == "disk-full") {
      try_plan(*lab, "free disk n2", {A(ActionKind::FreeDisk,2)}, runs);
      try_plan(*lab, "wipe n2", {A(ActionKind::Wipe,2)}, runs);
      try_plan(*lab, "restart n2", {A(ActionKind::Restart,2)}, runs);
    } else if (s.id == "machine-lost") {
      int leader = lab->view().leader;
      try_plan(*lab, "restore n1 from leader", {A(ActionKind::RestoreFromPeer,1,leader)}, runs);
      try_plan(*lab, "force new cluster from n2", {A(ActionKind::ForceNewCluster,0,2)}, runs);
    } else {
      try_plan(*lab, "force new cluster from n3", {A(ActionKind::ForceNewCluster,0,3)}, runs);
      try_plan(*lab, "restore n1,n2 from n3", {A(ActionKind::RestoreFromPeer,1,3), A(ActionKind::RestoreFromPeer,2,3)}, runs);
    }
  }
}
