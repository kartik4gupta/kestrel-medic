#pragma once

// JSON-in, JSON-out interface to one lab. This is the whole surface the web UI
// and the agents see (the wasm build exports exactly this), so the safety gate
// lives here, below anything an agent can talk its way around: `execute` only
// runs a plan the verifier approved against the cluster as it is right now.

#include <memory>
#include <string>

#include "lab/lab.hpp"
#include "lab/verify.hpp"

namespace medic {

class Session {
 public:
  Session();
  ~Session();
  std::string call(const std::string& method, const std::string& args_json);

 private:
  std::string dispatch(const std::string& method, const void* args);

  std::unique_ptr<Lab> lab_;
  std::string scenario_;
  // the last plan the gate approved, and the exact cluster state it was approved for
  struct Approval {
    bool approved = false;
    uint64_t fingerprint = 0;
    std::string plan_key;
  } approval_;
  int default_runs_ = 24;
};

}  // namespace medic
