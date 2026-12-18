#pragma once

#include <functional>
#include <vector>

#include "kestrel/common/check.hpp"
#include "kestrel/raft/storage.hpp"

namespace medic {

// Like kestrel's MemStorage (writes are lost on crash unless synced), plus the
// operations an operator performs on a disk: copy it, replace it, wipe it.
class LabStorage final : public kestrel::raft::Storage {
 public:
  using State = kestrel::raft::Storage::State;

  State load() override { return durable_; }

  void save_hard_state(const kestrel::raft::HardState& hs) override {
    pending_.push_back([hs](State& s) { s.hard = hs; });
  }

  void append(const std::vector<kestrel::raft::Entry>& entries) override {
    pending_.push_back([entries](State& s) {
      for (const auto& e : entries) {
        KESTREL_CHECK(e.index == s.snapshot.index + s.entries.size() + 1);
        s.entries.push_back(e);
      }
    });
  }

  void truncate_from(kestrel::raft::Index index) override {
    pending_.push_back([index](State& s) {
      if (index <= s.snapshot.index) {
        s.entries.clear();
        return;
      }
      const size_t keep = static_cast<size_t>(index - s.snapshot.index - 1);
      if (keep < s.entries.size()) s.entries.resize(keep);
    });
  }

  void save_snapshot(const kestrel::raft::Snapshot& snap) override {
    pending_.push_back([snap](State& s) {
      if (snap.index <= s.snapshot.index) return;
      std::vector<kestrel::raft::Entry> rest;
      if (snap.index <= s.snapshot.index + s.entries.size())
        for (auto& e : s.entries)
          if (e.index > snap.index) rest.push_back(std::move(e));
      s.entries = std::move(rest);
      s.snapshot = snap;
    });
  }

  void sync() override {
    for (auto& op : pending_) op(durable_);
    pending_.clear();
  }

  void crash() { pending_.clear(); }
  void wipe() {
    pending_.clear();
    durable_ = State{};
  }
  void replace(const State& s) {
    pending_.clear();
    durable_ = s;
  }
  const State& durable() const { return durable_; }

 private:
  State durable_;
  std::vector<std::function<void(State&)>> pending_;
};

}  // namespace medic
