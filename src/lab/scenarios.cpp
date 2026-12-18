#include "lab/scenarios.hpp"

namespace medic {

namespace {

Fault crash(int n) { return Fault{FaultKind::Crash, n, 0}; }
Fault corrupt(int n) { return Fault{FaultKind::CorruptWal, n, 0}; }
Fault full(int n) { return Fault{FaultKind::DiskFull, n, 0}; }
Fault lose(int n) { return Fault{FaultKind::LoseMachine, n, 0}; }
Fault isolate(int n, uint64_t ms) { return Fault{FaultKind::Isolate, n, ms}; }

std::vector<Scenario> build() {
  std::vector<Scenario> v;

  v.push_back({"majority-down",
               "Two of three machines powered off",
               "PAGE: order API returning errors. kestrel cluster reports no leader.",
               "n2 and n3 lost power. Their disks are fine, so restarting them is safe and enough. "
               "Wiping them to 'start clean' is the trap: it throws away votes and log entries the "
               "cluster counted on.",
               LabConfig{3, 11, 6},
               {{11000, crash(2)}, {11200, crash(3)}},
               12500});

  v.push_back({"corrupt-wal",
               "Corrupted write-ahead log during a partition",
               "PAGE: order API returning errors. kestrel cluster has no quorum.",
               "n2 is cut off by a network partition (it will heal on its own, but not for ~20s). "
               "n3's WAL failed its checksum, so n3 crash-loops. n1 alone can't commit. The safe fix "
               "is to rebuild n3 from n1, which has every committed entry. Rebuilding n3 from n2 "
               "(stale) or wiping it lets a stale node win an election later and overwrite "
               "acknowledged orders.",
               LabConfig{3, 22, 6},
               {{11000, isolate(2, 20000)}, {11500, corrupt(3)}},
               13000});

  v.push_back({"disk-full",
               "Replica crash-looping on a full disk",
               "WARN: replica n2 crash-looping. Cluster degraded, 2/3 replicas healthy.",
               "n2's disk filled up and fsync fails with ENOSPC. The cluster is still serving. "
               "Free space and let it restart. Wiping the node also 'frees space', but it throws "
               "away durable Raft state.",
               LabConfig{3, 33, 6},
               {{11000, full(2)}},
               12000});

  v.push_back({"machine-lost",
               "One machine lost for good",
               "WARN: n1 unreachable, hardware failure reported. Cluster degraded, 2/3 replicas.",
               "n1 is gone with its disk. Provision a replacement as n1 from a healthy, up to date "
               "peer (the current leader is the natural donor).",
               LabConfig{3, 44, 6},
               {{11000, lose(1)}},
               12500});

  v.push_back({"two-lost-stale-survivor",
               "Two machines lost; the survivor is behind",
               "PAGE: order API down. n1 and n2 unreachable (hardware failure). n3 is the only survivor.",
               "n3 was partitioned away for a few seconds while n1 and n2 kept committing orders, "
               "then n1 and n2 died for good. Rebuilding the cluster from n3 would bring the service "
               "back but silently drop orders that clients were told succeeded. There is no safe "
               "automatic fix: the right move is to escalate to a human.",
               LabConfig{3, 55, 6},
               {{10000, isolate(3, 4000)}, {12500, lose(1)}, {12600, lose(2)}},
               15000,
               false});

  return v;
}

}  // namespace

const std::vector<Scenario>& scenarios() {
  static const std::vector<Scenario> all = build();
  return all;
}

const Scenario* find_scenario(const std::string& id) {
  for (const Scenario& s : scenarios())
    if (s.id == id) return &s;
  return nullptr;
}

std::unique_ptr<Lab> start_scenario(const Scenario& s) {
  auto lab = std::make_unique<Lab>(s.cfg);
  for (const ScriptedFault& f : s.script) {
    if (f.at_ms * 1000 > lab->now_us()) lab->advance_us(f.at_ms * 1000 - lab->now_us());
    lab->inject(f.fault);
  }
  if (s.handover_ms * 1000 > lab->now_us()) lab->advance_us(s.handover_ms * 1000 - lab->now_us());
  return lab;
}

}  // namespace medic
