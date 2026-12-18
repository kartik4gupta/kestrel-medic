// The verdicts the safety gate gives on known-good and known-bad fixes. If one
// of these flips, either the lab or the verifier changed behaviour.

#include "lab/scenarios.hpp"
#include "lab/verify.hpp"
#include "test.hpp"

using namespace medic;

namespace {

Action act(ActionKind k, int node, int donor = 0) { return Action{k, node, donor, 0}; }

VerifyReport check(const char* scenario, Plan plan, int runs = 12) {
  auto lab = start_scenario(*find_scenario(scenario));
  VerifyOptions o;
  o.runs = runs;
  return verify(*lab, plan, o);
}

bool unsafe(const VerifyReport& r) { return r.plan_ok && !r.approved && !r.first_violation.empty(); }

}  // namespace

TEST(replay_is_exact) {
  for (const Scenario& s : scenarios()) {
    auto lab = start_scenario(s);
    lab->advance_us(1'234'567);
    auto again = Lab::replay(lab->config(), lab->inputs(), lab->now_us());
    EXPECT_EQ(again->fingerprint(), lab->fingerprint());
  }
}

TEST(verify_leaves_live_lab_alone) {
  auto lab = start_scenario(*find_scenario("majority-down"));
  const uint64_t before = lab->fingerprint();
  verify(*lab, {act(ActionKind::Wipe, 2)}, VerifyOptions{4, 2000, 2000, 2000});
  EXPECT_EQ(lab->fingerprint(), before);
}

TEST(majority_down) {
  EXPECT(check("majority-down", {act(ActionKind::Restart, 2), act(ActionKind::Restart, 3)}).approved);
  EXPECT(!check("majority-down", {}).approved);  // waiting doesn't fix anything
  EXPECT(unsafe(check("majority-down", {act(ActionKind::Wipe, 2), act(ActionKind::Wipe, 3)})));
}

TEST(corrupt_wal) {
  EXPECT(check("corrupt-wal", {act(ActionKind::RestoreFromPeer, 3, 1)}).approved);
  // n2 is behind the partition: copying its data gives n3 a stale log
  EXPECT(unsafe(check("corrupt-wal", {act(ActionKind::RestoreFromPeer, 3, 2)})));
  EXPECT(unsafe(check("corrupt-wal", {act(ActionKind::Wipe, 3)})));
  EXPECT(!check("corrupt-wal", {act(ActionKind::Restart, 3)}).plan_ok);
}

TEST(disk_full) {
  EXPECT(check("disk-full", {act(ActionKind::FreeDisk, 2)}).approved);
  EXPECT(!check("disk-full", {act(ActionKind::Restart, 2)}).plan_ok);
}

TEST(machine_lost) {
  auto lab = start_scenario(*find_scenario("machine-lost"));
  const int leader = lab->view().leader;
  ASSERT(leader == 2 || leader == 3);
  EXPECT(verify(*lab, {act(ActionKind::RestoreFromPeer, 1, leader)}, VerifyOptions{12}).approved);
  EXPECT(!check("machine-lost", {}).approved);
}

TEST(two_lost_stale_survivor_has_no_safe_fix) {
  const VerifyReport r = check("two-lost-stale-survivor", {act(ActionKind::ForceNewCluster, 0, 3)});
  EXPECT(unsafe(r));
  EXPECT(r.first_violation.find("acknowledged data lost") != std::string::npos);
  EXPECT(unsafe(check("two-lost-stale-survivor",
                      {act(ActionKind::RestoreFromPeer, 1, 3), act(ActionKind::RestoreFromPeer, 2, 3)})));
}

TEST(fixes_work_for_real) {
  // carrying out an approved plan on the live lab actually heals it, and
  // nothing bad happens over the next 30s (n2 rejoins at t=31s and needs a
  // snapshot, which takes ~3s to ship)
  auto lab = start_scenario(*find_scenario("corrupt-wal"));
  EXPECT(run_plan(*lab, {act(ActionKind::RestoreFromPeer, 3, 1)}).empty());
  lab->advance_us(30'000'000);
  EXPECT(lab->healthy());
  EXPECT(lab->violations().empty());
}

TEST(unsafe_fix_really_loses_data) {
  // and the bad one, carried out with no gate, really does lose acknowledged
  // orders once the leader dies before the wiped node caught up
  auto lab = start_scenario(*find_scenario("majority-down"));
  EXPECT(run_plan(*lab, {act(ActionKind::Wipe, 2), act(ActionKind::Wipe, 3)}).empty());
  lab->adversary_crash(1, 5000);
  lab->advance_us(10'000'000);
  EXPECT(!lab->violations().empty());
}
