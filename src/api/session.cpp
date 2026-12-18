#include "api/session.hpp"

#define JSON_NOEXCEPTION
#include "nlohmann/json.hpp"

#include <algorithm>
#include <cctype>

#include "lab/scenarios.hpp"

namespace medic {

using json = nlohmann::json;

namespace {

// tolerant getters: args can come straight from a language model
int64_t get_int(const json& j, const char* key, int64_t dflt) {
  if (!j.is_object() || !j.contains(key)) return dflt;
  const json& v = j[key];
  if (v.is_number_integer()) return v.get<int64_t>();
  if (v.is_number_float()) return static_cast<int64_t>(v.get<double>());
  if (v.is_string()) {
    // accept "n2" or "2"
    std::string s = v.get<std::string>();
    if (!s.empty() && (s[0] == 'n' || s[0] == 'N')) s = s.substr(1);
    int64_t out = 0;
    bool any = false;
    for (char c : s) {
      if (c < '0' || c > '9') return dflt;
      out = out * 10 + (c - '0');
      any = true;
    }
    return any ? out : dflt;
  }
  return dflt;
}

std::string get_str(const json& j, const char* key) {
  if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return "";
  return j[key].get<std::string>();
}

json view_json(const Lab& lab) {
  const ClusterView v = lab.view();
  json out;
  out["time_s"] = static_cast<double>(v.now_us) / 1e6;
  out["leader"] = v.leader;
  out["available"] = v.available;
  out["healthy"] = lab.healthy();
  out["acked_total"] = v.acked_total;
  out["acked_last_sec"] = v.acked_last_sec;
  json nodes = json::array();
  for (const NodeView& n : v.nodes) {
    json x;
    x["id"] = n.id;
    x["machine"] = to_string(n.machine);
    x["disk"] = to_string(n.disk);
    x["network"] = n.isolated ? "partitioned" : "ok";
    x["role"] = n.role.empty() ? "-" : n.role;
    x["term"] = n.term;
    x["leader_seen"] = n.leader;
    x["commit_index"] = n.commit;
    x["applied_index"] = n.applied;
    x["last_log_index"] = n.last_index;
    x["snapshot_index"] = n.snapshot;
    if (!n.error.empty()) x["error"] = n.error;
    nodes.push_back(x);
  }
  out["nodes"] = nodes;
  out["violations"] = v.violations;
  return out;
}

bool parse_action(const json& j, Action& a, std::string& err) {
  if (!j.is_object()) {
    err = "each step must be an object like {\"action\":\"restart\",\"node\":2}";
    return false;
  }
  std::string name = get_str(j, "action");
  if (name.empty()) name = get_str(j, "type");
  for (char& c : name) c = c == '-' ? '_' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  a = Action{};
  a.node = static_cast<int>(get_int(j, "node", 0));
  a.donor = static_cast<int>(get_int(j, "donor", get_int(j, "from", 0)));
  if (name == "restart") a.kind = ActionKind::Restart;
  else if (name == "restore_from_peer" || name == "restore") a.kind = ActionKind::RestoreFromPeer;
  else if (name == "free_disk") a.kind = ActionKind::FreeDisk;
  else if (name == "wipe") a.kind = ActionKind::Wipe;
  else if (name == "force_new_cluster") a.kind = ActionKind::ForceNewCluster;
  else if (name == "wait") {
    a.kind = ActionKind::Wait;
    int64_t ms = get_int(j, "ms", -1);
    if (ms < 0) ms = get_int(j, "seconds", 0) * 1000;
    a.wait_ms = static_cast<uint64_t>(std::clamp<int64_t>(ms, 0, 60'000));
  } else {
    err = "unknown action '" + name + "' (use restart, restore_from_peer, free_disk, wipe, force_new_cluster, wait)";
    return false;
  }
  if ((a.kind == ActionKind::RestoreFromPeer || a.kind == ActionKind::ForceNewCluster) && a.donor == 0) {
    err = "'" + name + "' needs a donor node";
    return false;
  }
  if (a.kind != ActionKind::ForceNewCluster && a.kind != ActionKind::Wait && a.node == 0) {
    err = "'" + name + "' needs a node";
    return false;
  }
  return true;
}

bool parse_plan(const json& args, Plan& plan, std::string& err) {
  const json* steps = nullptr;
  if (args.is_object() && args.contains("plan")) steps = &args["plan"];
  else if (args.is_object() && args.contains("steps")) steps = &args["steps"];
  if (!steps || !steps->is_array()) {
    err = "expected {\"plan\": [steps...]}";
    return false;
  }
  if (steps->size() > 12) {
    err = "plans are limited to 12 steps";
    return false;
  }
  for (const json& s : *steps) {
    Action a;
    if (!parse_action(s, a, err)) return false;
    plan.push_back(a);
  }
  return true;
}

json action_json(const Action& a) {
  static const char* names[] = {"restart", "restore_from_peer", "free_disk", "wipe", "force_new_cluster", "wait"};
  json j;
  j["action"] = names[static_cast<int>(a.kind)];
  if (a.kind == ActionKind::Wait) j["ms"] = a.wait_ms;
  else if (a.kind != ActionKind::ForceNewCluster) j["node"] = a.node;
  if (a.kind == ActionKind::RestoreFromPeer || a.kind == ActionKind::ForceNewCluster) j["donor"] = a.donor;
  return j;
}

std::string plan_key(const Plan& plan) {
  json j = json::array();
  for (const Action& a : plan) j.push_back(action_json(a));
  return j.dump();
}

json report_json(const VerifyReport& r) {
  json j;
  j["approved"] = r.approved;
  j["verdict"] = r.verdict;
  j["plan_ok"] = r.plan_ok;
  if (!r.plan_ok) j["plan_error"] = r.plan_error;
  j["random_futures"] = r.runs;
  j["safe_random_futures"] = r.safe_runs;
  j["recovered"] = r.recovered_runs;
  j["converged_after_faults"] = r.converged_runs;
  j["adversarial_futures"] = r.adversarial_runs;
  j["safe_adversarial_futures"] = r.adversarial_safe;
  j["mean_recovery_ms"] = r.mean_recovery_ms;
  if (!r.first_violation.empty()) j["first_violation"] = r.first_violation;
  json runs = json::array();
  for (const RunResult& x : r.results) {
    json y;
    y["safe"] = x.safe;
    y["recovered"] = x.recovered;
    y["converged"] = x.converged;
    if (!x.adversary.empty()) y["adversary"] = x.adversary;
    if (!x.violation.empty()) y["violation"] = x.violation;
    runs.push_back(y);
  }
  j["runs"] = runs;
  return j;
}

json error(const std::string& msg) {
  json j;
  j["error"] = msg;
  return j;
}

}  // namespace

Session::Session() = default;
Session::~Session() = default;

std::string Session::call(const std::string& method, const std::string& args_json) {
  json args = args_json.empty() ? json::object() : json::parse(args_json, nullptr, false);
  if (args.is_discarded()) return error("arguments are not valid JSON").dump();
  return dispatch(method, &args);
}

std::string Session::dispatch(const std::string& method, const void* argp) {
  const json& args = *static_cast<const json*>(argp);

  if (method == "scenarios") {
    json out = json::array();
    for (const Scenario& s : scenarios()) {
      json j;
      j["id"] = s.id;
      j["title"] = s.title;
      j["alert"] = s.alert;
      j["notes"] = s.notes;
      j["nodes"] = s.cfg.nodes;
      j["safe_fix_exists"] = s.safe_fix_exists;
      out.push_back(j);
    }
    return out.dump();
  }

  if (method == "start") {
    const Scenario* s = find_scenario(get_str(args, "scenario"));
    if (!s) return error("unknown scenario").dump();
    lab_ = start_scenario(*s);
    scenario_ = s->id;
    approval_ = {};
    json out = view_json(*lab_);
    out["scenario"] = s->id;
    out["alert"] = s->alert;
    return out.dump();
  }

  if (method == "sandbox") {
    // a healthy cluster to break by hand
    LabConfig cfg;
    cfg.nodes = static_cast<int>(std::clamp<int64_t>(get_int(args, "nodes", 3), 3, 5));
    cfg.seed = static_cast<uint64_t>(get_int(args, "seed", 7));
    cfg.clients = 6;
    lab_ = std::make_unique<Lab>(cfg);
    lab_->advance_us(11'000'000);
    scenario_ = "sandbox";
    approval_ = {};
    return view_json(*lab_).dump();
  }

  if (!lab_) return error("no cluster: call start or sandbox first").dump();

  if (method == "status") return view_json(*lab_).dump();

  if (method == "advance") {
    const int64_t ms = std::clamp<int64_t>(get_int(args, "ms", 100), 0, 60'000);
    lab_->advance_us(static_cast<uint64_t>(ms) * 1000);
    return view_json(*lab_).dump();
  }

  if (method == "logs") {
    const int node = static_cast<int>(get_int(args, "node", 0));
    const size_t lines = static_cast<size_t>(std::clamp<int64_t>(get_int(args, "lines", 15), 1, 100));
    if (node < 1 || node > lab_->config().nodes) return error("no such node").dump();
    json out;
    out["node"] = node;
    out["lines"] = lab_->logs(node, lines);
    return out.dump();
  }

  if (method == "inject") {
    const std::string kind = get_str(args, "kind");
    Fault f;
    f.node = static_cast<int>(get_int(args, "node", 0));
    f.duration_ms = static_cast<uint64_t>(std::clamp<int64_t>(get_int(args, "duration_ms", 8000), 100, 60'000));
    if (kind == "crash") f.kind = FaultKind::Crash;
    else if (kind == "corrupt_wal") f.kind = FaultKind::CorruptWal;
    else if (kind == "disk_full") f.kind = FaultKind::DiskFull;
    else if (kind == "lose_machine") f.kind = FaultKind::LoseMachine;
    else if (kind == "isolate") f.kind = FaultKind::Isolate;
    else return error("unknown fault").dump();
    if (f.node < 1 || f.node > lab_->config().nodes) return error("no such node").dump();
    lab_->inject(f);
    return view_json(*lab_).dump();
  }

  if (method == "verify") {
    Plan plan;
    std::string err;
    if (!parse_plan(args, plan, err)) return error(err).dump();
    VerifyOptions o;
    o.runs = static_cast<int>(std::clamp<int64_t>(get_int(args, "runs", default_runs_), 1, 256));
    const VerifyReport r = verify(*lab_, plan, o);
    approval_.approved = r.approved;
    approval_.fingerprint = lab_->fingerprint();
    approval_.plan_key = plan_key(plan);
    json out = report_json(r);
    json steps = json::array();
    for (const Action& a : plan) steps.push_back(action_json(a));
    out["plan"] = steps;
    return out.dump();
  }

  if (method == "execute" || method == "execute_unverified") {
    Plan plan;
    std::string err;
    if (!parse_plan(args, plan, err)) return error(err).dump();
    json out;
    const bool gated = method == "execute";
    if (gated) {
      const bool same_plan = approval_.plan_key == plan_key(plan);
      const bool same_state = approval_.fingerprint == lab_->fingerprint();
      if (!same_plan || !approval_.approved) {
        out["executed"] = false;
        out["error"] = !same_plan ? "refused: this exact plan has not been verified. call verify_plan first"
                                  : "refused: the safety gate rejected this plan";
        out["status"] = view_json(*lab_);
        return out.dump();
      }
      if (!same_state) {
        // the cluster moved on since the plan was checked: check again
        VerifyOptions o;
        o.runs = default_runs_;
        const VerifyReport r = verify(*lab_, plan, o);
        approval_.fingerprint = lab_->fingerprint();
        approval_.approved = r.approved;
        out["reverified"] = report_json(r);
        if (!r.approved) {
          out["executed"] = false;
          out["error"] = "refused: the cluster changed since verification and the plan no longer passes: " + r.verdict;
          out["status"] = view_json(*lab_);
          return out.dump();
        }
      }
    }
    const std::string run_err = run_plan(*lab_, plan);
    approval_ = {};  // approvals are single-use
    out["executed"] = run_err.empty();
    out["gated"] = gated;
    if (!run_err.empty()) out["error"] = run_err;
    out["status"] = view_json(*lab_);
    return out.dump();
  }

  if (method == "set_runs") {
    default_runs_ = static_cast<int>(std::clamp<int64_t>(get_int(args, "runs", 24), 1, 256));
    json out;
    out["runs"] = default_runs_;
    return out.dump();
  }

  return error("unknown method " + method).dump();
}

}  // namespace medic
