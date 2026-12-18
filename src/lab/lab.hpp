#pragma once

// The cluster lab: a kestrel cluster (the real raft::Node + Exchange code)
// running inside a deterministic simulator, with client load, operational
// faults, and the repair actions an on-call engineer -- or an agent -- can take.
//
// Everything that happens is a function of (config, seed, list of timestamped
// inputs). That is what makes the safety gate possible: to try a plan, the
// verifier rebuilds the present by replaying the inputs, applies the plan, and
// then lets many different random futures play out.

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "kestrel/common/rng.hpp"
#include "kestrel/engine/exchange.hpp"
#include "kestrel/raft/node.hpp"
#include "lab/lab_storage.hpp"

namespace medic {

using kestrel::raft::Index;
using kestrel::raft::NodeId;
using kestrel::raft::Term;

enum class Machine : uint8_t { Running, Stopped, CrashLoop, Lost };
enum class Disk : uint8_t { Ok, Corrupt, Full, Lost };

const char* to_string(Machine m);
const char* to_string(Disk d);

enum class FaultKind : uint8_t {
  Crash,        // machine stops; disk intact; nothing restarts it
  CorruptWal,   // crash + the write-ahead log fails its checksum on startup
  DiskFull,     // crash on fsync ENOSPC; restarts keep failing until space is freed
  LoseMachine,  // machine and its disk are gone for good
  Isolate,      // network partition around one node for `duration_ms`
};

struct Fault {
  FaultKind kind = FaultKind::Crash;
  int node = 0;
  uint64_t duration_ms = 0;  // Isolate only
};

enum class ActionKind : uint8_t {
  Restart,          // start the process again on the same disk
  RestoreFromPeer,  // replace this node's data with a copy of `donor`'s (provisions a new machine if lost)
  FreeDisk,         // clear space on a full disk (node still needs a restart)
  Wipe,             // delete the node's data and start it empty -- the classic dangerous "fix"
  ForceNewCluster,  // rebuild every node from `donor`'s data, replacing lost machines
  Wait,             // do nothing for `wait_ms`
};

struct Action {
  ActionKind kind = ActionKind::Wait;
  int node = 0;
  int donor = 0;
  uint64_t wait_ms = 0;
};
using Plan = std::vector<Action>;

struct LabConfig {
  int nodes = 3;
  uint64_t seed = 1;
  int clients = 3;
};

// one recorded external input
struct Input {
  uint64_t at = 0;
  bool is_fault = true;
  Fault fault;
  Action action;
};

struct NodeView {
  int id = 0;
  Machine machine = Machine::Stopped;
  Disk disk = Disk::Ok;
  bool isolated = false;
  std::string role;  // "" when not running
  Term term = 0;
  int leader = 0;
  Index commit = 0;
  Index applied = 0;
  Index last_index = 0;
  Index snapshot = 0;
  std::string error;
};

struct ClusterView {
  uint64_t now_us = 0;
  int leader = 0;
  bool available = false;   // a client op was acknowledged in the last second
  uint64_t acked_total = 0;
  uint64_t acked_last_sec = 0;
  std::vector<NodeView> nodes;
  std::vector<std::string> violations;
};

class Lab {
 public:
  explicit Lab(const LabConfig& cfg);
  ~Lab();
  Lab(const Lab&) = delete;
  Lab& operator=(const Lab&) = delete;

  // rebuild the exact state at time `until` from the inputs
  static std::unique_ptr<Lab> replay(const LabConfig& cfg, const std::vector<Input>& inputs, uint64_t until);

  void advance_us(uint64_t us);
  uint64_t now_us() const { return now_; }

  void inject(const Fault& f);
  // returns an error message if the action can't be carried out
  std::string apply(const Action& a);

  // random background faults (crashes that come back, short partitions), used
  // by the verifier to explore futures; off by default
  void set_chaos(bool on);
  // switch the lab's randomness to an independent stream; histories replayed
  // before this point are unaffected
  void fork_rng(uint64_t salt);
  // restart everything chaos broke and heal every partition
  void end_chaos();
  // verifier adversaries: crash a node right now (it comes back after
  // `downtime_ms`), or heal every partition right now
  void adversary_crash(int node, uint64_t downtime_ms);
  void heal_partitions();

  ClusterView view() const;
  std::vector<std::string> logs(int node, size_t max) const;
  const std::vector<std::string>& violations() const { return violations_; }
  // all surviving nodes up and caught up, a leader, client ops flowing
  bool healthy() const;

  const LabConfig& config() const { return cfg_; }
  const std::vector<Input>& inputs() const { return inputs_; }
  uint64_t fingerprint() const;
  uint64_t acked_total() const { return acked_total_; }

 private:
  struct Impl;
  LabConfig cfg_;
  uint64_t now_ = 0;
  std::vector<Input> inputs_;
  std::vector<std::string> violations_;
  uint64_t acked_total_ = 0;
  std::unique_ptr<Impl> impl_;
  friend struct Impl;
};

}  // namespace medic
