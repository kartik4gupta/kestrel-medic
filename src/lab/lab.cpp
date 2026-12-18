#include "lab/lab.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <map>

#include "kestrel/common/check.hpp"
#include "kestrel/common/hash.hpp"

namespace medic {

using namespace kestrel;
using raft::Message;

const char* to_string(Machine m) {
  switch (m) {
    case Machine::Running: return "running";
    case Machine::Stopped: return "stopped";
    case Machine::CrashLoop: return "crash-loop";
    case Machine::Lost: return "lost";
  }
  return "?";
}

const char* to_string(Disk d) {
  switch (d) {
    case Disk::Ok: return "ok";
    case Disk::Corrupt: return "corrupt";
    case Disk::Full: return "full";
    case Disk::Lost: return "lost";
  }
  return "?";
}

namespace {

constexpr uint64_t kTickUs = 10'000;
constexpr uint64_t kClientTimeoutUs = 300'000;
constexpr uint64_t kSnapshotEvery = 1536;  // ~7.5s of traffic
constexpr size_t kLogLines = 300;
constexpr uint64_t kSnapshotTransferUs = 3'000'000;  // ~20 GB at ~7 GB/s

std::string fmt(const char* f, ...) __attribute__((format(printf, 1, 2)));
std::string fmt(const char* f, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, f);
  std::vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  return buf;
}

enum class Kind : uint8_t { Tick, RaftMsg, Request, Response, ClientTimeout, ClientNext, Heal, Chaos, ChaosRestart };

struct Request {
  uint64_t client = 0, seq = 0;
  std::string bytes;
};
struct Response {
  uint64_t client = 0, seq = 0;
  bool not_leader = false;
  NodeId hint = 0;
  kestrel::Result result;
};

struct Ev {
  uint64_t at = 0, order = 0;
  Kind kind{};
  int who = 0;
  uint64_t gen = 0, aux = 0;
  Message msg;
  Request req;
  Response resp;
};
struct Later {
  bool operator()(const Ev& a, const Ev& b) const { return a.at != b.at ? a.at > b.at : a.order > b.order; }
};

struct Server {
  int id = 0;
  Machine machine = Machine::Stopped;
  Disk disk = Disk::Ok;
  uint64_t gen = 0;
  uint64_t tick_us = kTickUs;
  LabStorage storage;
  std::unique_ptr<raft::Node> node;
  std::unique_ptr<Exchange> sm;
  std::map<Index, std::pair<uint64_t, uint64_t>> pending;
  raft::Role last_role = raft::Role::Follower;
  Term last_term = 0;
  std::string error;
  bool chaos_down = false;
  Index last_snap = 0;
  std::pair<Index, std::string> prev_snap{0, {}};
  bool isolated = false;
  uint64_t isolate_gen = 0;
  std::deque<std::string> log;
};

struct Client {
  uint64_t id = 0;
  AccountId account = 0;
  uint64_t seq = 0;
  bool waiting = false;
  Command cmd;
  std::string bytes;
  uint64_t invoked = 0, attempt = 0;
  NodeId target = 1;
  std::vector<OrderId> resting;
};

struct Canon {
  bool set = false;
  uint64_t entry_hash = 0;
  Term term = 0;
  bool has_result = false;
  kestrel::Result result;
};

}  // namespace

struct Lab::Impl {
  Lab& lab;
  Rng rng;
  uint64_t order = 0;
  std::vector<Ev> heap;
  std::vector<Server> servers;
  std::vector<Client> clients;
  Price mid = 1000;
  bool chaos = false;

  std::vector<Canon> canon;
  std::map<Term, NodeId> leaders;
  std::map<std::pair<uint64_t, uint64_t>, Index> executed;
  std::vector<Index> acked_index;  // log index of every acknowledged op, in ack order
  std::deque<uint64_t> ack_times;
  uint64_t events = 0;

  Impl(Lab& l, uint64_t seed) : lab(l), rng(seed) {}

  // ---- plumbing ----------------------------------------------------------------------

  void schedule(uint64_t delay, Ev e) {
    e.at = lab.now_ + delay;
    e.order = order++;
    heap.push_back(std::move(e));
    std::push_heap(heap.begin(), heap.end(), Later{});
  }

  Server& srv(int id) { return servers[static_cast<size_t>(id - 1)]; }

  void note(Server& s, std::string line) {
    s.log.push_back(fmt("[%9.3fs] ", static_cast<double>(lab.now_) / 1e6) + line);
    if (s.log.size() > kLogLines) s.log.pop_front();
  }

  void violation(std::string v) {
    // keep the first few; one root cause tends to cascade
    if (lab.violations_.size() < 8) lab.violations_.push_back(fmt("[%.3fs] ", static_cast<double>(lab.now_) / 1e6) + v);
  }

  uint64_t latency() { return static_cast<uint64_t>(rng.range(300, 3000)); }

  bool link_ok(int a, int b) const {
    return !servers[static_cast<size_t>(a - 1)].isolated && !servers[static_cast<size_t>(b - 1)].isolated;
  }

  void net_send(int from, Message m) {
    if (!link_ok(from, static_cast<int>(m.to)) || rng.chance(0.005)) return;
    // The simulated book is a few KB, but the cluster it stands in for holds
    // gigabytes: shipping a snapshot to a node that fell behind takes seconds,
    // and that window is exactly what makes "just wipe it" dangerous. Model it.
    uint64_t delay = latency();
    if (m.type == raft::MsgType::InstallSnapshot) delay += kSnapshotTransferUs;
    Ev e;
    e.kind = Kind::RaftMsg;
    e.who = static_cast<int>(m.to);
    e.msg = std::move(m);
    schedule(delay, std::move(e));
  }

  // ---- node lifecycle --------------------------------------------------------------------

  bool start(Server& s) {
    if (s.machine == Machine::Running) return true;
    if (s.machine == Machine::Lost) {
      s.error = "host unreachable: machine is gone";
      return false;
    }
    if (s.disk == Disk::Corrupt) {
      s.machine = Machine::CrashLoop;
      s.error = fmt("wal: checksum mismatch in record %zu, refusing to start",
                    s.storage.durable().entries.size() / 2 + 1);
      note(s, "start failed: " + s.error);
      return false;
    }
    if (s.disk == Disk::Full) {
      s.machine = Machine::CrashLoop;
      s.error = "fsync: ENOSPC (no space left on device)";
      note(s, "start failed: " + s.error);
      return false;
    }
    raft::Config rc;
    rc.id = static_cast<NodeId>(s.id);
    for (int i = 1; i <= lab.cfg_.nodes; ++i) rc.voters.push_back(static_cast<NodeId>(i));
    rc.election_min = 15;
    rc.election_max = 30;
    rc.heartbeat = 3;
    rc.max_batch = 64;
    rc.seed = rng.next();
    rc.abort_on_violation = false;

    ExchangeOptions eo;
    eo.book.min_price = 1;
    eo.book.max_price = 2000;
    eo.book.max_orders = 4096;

    s.machine = Machine::Running;
    s.error.clear();
    ++s.gen;
    s.node = std::make_unique<raft::Node>(rc, s.storage);
    s.sm = std::make_unique<Exchange>(eo);
    s.pending.clear();
    s.last_snap = s.node->snapshot_index();
    s.prev_snap = {0, {}};
    s.last_role = raft::Role::Follower;
    s.last_term = s.node->term();
    note(s, fmt("started: term %" PRIu64 ", log up to %" PRIu64 ", snapshot at %" PRIu64, s.node->term(),
                s.node->last_index(), s.node->snapshot_index()));
    pump(s);
    Ev t;
    t.kind = Kind::Tick;
    t.who = s.id;
    t.gen = s.gen;
    schedule(rng.below(s.tick_us) + 1, std::move(t));
    return true;
  }

  void stop(Server& s, const std::string& why, Machine after) {
    if (s.machine == Machine::Running) {
      note(s, "process exited: " + why);
      s.storage.crash();  // unsynced writes are gone
      s.node.reset();
      s.sm.reset();
      s.pending.clear();
      ++s.gen;
    }
    s.machine = after;
  }

  // ---- event loop ------------------------------------------------------------------------

  void run_until(uint64_t t) {
    while (!heap.empty() && heap.front().at <= t) {
      std::pop_heap(heap.begin(), heap.end(), Later{});
      Ev e = std::move(heap.back());
      heap.pop_back();
      lab.now_ = e.at;
      ++events;
      dispatch(e);
    }
    lab.now_ = t;
  }

  void dispatch(Ev& e) {
    switch (e.kind) {
      case Kind::Tick: {
        Server& s = srv(e.who);
        if (s.machine != Machine::Running || s.gen != e.gen) return;
        s.node->tick();
        pump(s);
        Ev t;
        t.kind = Kind::Tick;
        t.who = e.who;
        t.gen = s.gen;
        schedule(s.tick_us, std::move(t));
        break;
      }
      case Kind::RaftMsg: {
        Server& s = srv(e.who);
        if (s.machine != Machine::Running) return;
        s.node->step(e.msg);
        pump(s);
        break;
      }
      case Kind::Request: on_request(e); break;
      case Kind::Response: on_response(e); break;
      case Kind::ClientTimeout: on_timeout(e); break;
      case Kind::ClientNext: client_next(clients[static_cast<size_t>(e.who)]); break;
      case Kind::Heal: {
        Server& s = srv(e.who);
        if (s.isolated && s.isolate_gen == e.gen) {
          s.isolated = false;
          note(s, "network: partition healed");
        }
        break;
      }
      case Kind::Chaos: on_chaos(); break;
      case Kind::ChaosRestart: {
        Server& s = srv(e.who);
        if (s.chaos_down && s.machine == Machine::Stopped) {
          s.chaos_down = false;
          start(s);
        }
        break;
      }
    }
  }

  // ---- server side -----------------------------------------------------------------------

  void on_request(const Ev& e) {
    Server& s = srv(e.who);
    if (s.machine != Machine::Running || s.isolated) return;
    if (s.node->role() == raft::Role::Leader) {
      const Index idx = s.node->propose(e.req.bytes);
      if (idx) s.pending[idx] = {e.req.client, e.req.seq};
      pump(s);
      return;
    }
    Response r;
    r.client = e.req.client;
    r.seq = e.req.seq;
    r.not_leader = true;
    r.hint = s.node->leader();
    send_response(e.req.client, std::move(r));
  }

  void send_response(uint64_t client, Response r) {
    Ev e;
    e.kind = Kind::Response;
    e.who = static_cast<int>(client - 1);
    e.resp = std::move(r);
    schedule(latency(), std::move(e));
  }

  void pump(Server& s) {
    raft::Node& n = *s.node;
    if (auto snap = n.take_snapshot()) {
      s.sm->restore(snap->data);
      s.pending.erase(s.pending.begin(), s.pending.upper_bound(snap->index));
      note(s, fmt("installed snapshot at index %" PRIu64, snap->index));
    }
    for (raft::Entry& e : n.take_committed()) apply_entry(s, e);
    // Take a state machine snapshot every kSnapshotEvery entries, but compact
    // the raft log only up to the *previous* one. That keeps 1-2 snapshot
    // intervals of log around, so a follower that's a few entries behind at
    // the moment of compaction catches up from the log instead of needing a
    // snapshot (which takes seconds to ship). etcd keeps a catch-up tail for
    // the same reason.
    if (s.sm->applied() >= s.last_snap + kSnapshotEvery) {
      if (s.prev_snap.first > n.snapshot_index()) n.compact(s.prev_snap.first, std::move(s.prev_snap.second));
      s.last_snap = s.sm->applied();
      s.prev_snap = {s.last_snap, s.sm->snapshot()};
    }
    for (Message& m : n.take_messages()) net_send(s.id, std::move(m));
    if (!n.violation().empty()) {
      violation(fmt("n%d: %s", s.id, n.violation().c_str()));
    }
    if (n.role() != s.last_role || n.term() != s.last_term) {
      if (n.role() == raft::Role::Leader) note(s, fmt("became leader for term %" PRIu64, n.term()));
      else if (s.last_role == raft::Role::Leader) note(s, fmt("stepped down (term %" PRIu64 ")", n.term()));
      s.last_role = n.role();
      s.last_term = n.term();
    }
    if (n.role() == raft::Role::Leader) {
      auto [it, fresh] = leaders.emplace(n.term(), static_cast<NodeId>(s.id));
      if (!fresh && it->second != static_cast<NodeId>(s.id))
        violation(fmt("two leaders: n%u and n%d both lead term %" PRIu64, it->second, s.id, n.term()));
    }
  }

  void apply_entry(Server& s, const raft::Entry& e) {
    if (canon.size() <= e.index) canon.resize(e.index + 1024);
    Canon& c = canon[e.index];
    const uint64_t eh = Digest().add(e.term).add(static_cast<uint64_t>(e.kind)).add(e.data).value();
    if (!c.set) {
      c.set = true;
      c.entry_hash = eh;
      c.term = e.term;
    } else if (c.entry_hash != eh) {
      size_t lost = 0;
      for (Index i : acked_index) lost += i >= e.index;
      violation(fmt("acknowledged data lost: n%d applied a different entry at index %" PRIu64
                    " than the one the cluster committed (term %" PRIu64 " vs %" PRIu64
                    "); %zu acknowledged orders from that index on are gone",
                    s.id, e.index, e.term, c.term, lost));
      // adopt the new history so we report the root cause once, not per entry
      c.entry_hash = eh;
      c.term = e.term;
      c.has_result = false;
    }
    if (e.kind == raft::EntryKind::Noop) {
      s.sm->skip(e.index);
      return;
    }
    const kestrel::Result r = s.sm->apply(e.index, e.data);
    const auto cmd = decode(e.data);
    if (!c.has_result) {
      c.has_result = true;
      c.result = r;
      if (cmd && !r.duplicate && r.status != Status::Stale) {
        auto [it, fresh] = executed.emplace(std::make_pair(cmd->client, cmd->seq), e.index);
        if (!fresh && it->second != e.index)
          violation(fmt("exactly-once broken: client %" PRIu64 " order seq %" PRIu64 " executed twice", cmd->client,
                        cmd->seq));
      }
    } else if (!c.result.same_outcome(r)) {
      violation(fmt("replicas disagree: n%d computed a different result for index %" PRIu64, s.id, e.index));
    }
    auto p = s.pending.find(e.index);
    if (p != s.pending.end()) {
      if (cmd && p->second == std::make_pair(cmd->client, cmd->seq)) {
        Response resp;
        resp.client = cmd->client;
        resp.seq = cmd->seq;
        resp.result = r;
        send_response(cmd->client, std::move(resp));
      }
      s.pending.erase(p);
    }
  }

  // ---- clients ---------------------------------------------------------------------------

  void client_next(Client& c) {
    if (rng.chance(0.5)) mid = std::clamp<Price>(mid + rng.range(-1, 1), 100, 1900);
    Command cmd;
    cmd.client = c.id;
    cmd.seq = ++c.seq;
    cmd.account = c.account;
    if (rng.below(100) < 25 && !c.resting.empty()) {
      cmd.type = CmdType::Cancel;
      cmd.target = c.resting[rng.below(c.resting.size())];
    } else {
      cmd.type = CmdType::New;
      cmd.side = rng.chance(0.5) ? Side::Buy : Side::Sell;
      cmd.price = mid + rng.range(-6, 6);
      cmd.qty = rng.range(1, 20);
    }
    c.cmd = cmd;
    c.bytes = encode(cmd);
    c.waiting = true;
    c.invoked = lab.now_;
    c.attempt = 0;
    send_request(c);
  }

  void send_request(Client& c) {
    Ev e;
    e.kind = Kind::Request;
    e.who = static_cast<int>(c.target);
    e.req = Request{c.id, c.seq, c.bytes};
    schedule(latency(), std::move(e));
    Ev t;
    t.kind = Kind::ClientTimeout;
    t.who = static_cast<int>(c.id - 1);
    t.gen = c.seq;
    t.aux = c.attempt;
    schedule(kClientTimeoutUs, std::move(t));
  }

  void retry(Client& c, NodeId target) {
    ++c.attempt;
    c.target = target;
    send_request(c);
  }

  NodeId next_node(NodeId n) const { return static_cast<NodeId>(n % static_cast<NodeId>(lab.cfg_.nodes) + 1); }

  void on_timeout(const Ev& e) {
    Client& c = clients[static_cast<size_t>(e.who)];
    if (!c.waiting || c.seq != e.gen || c.attempt != e.aux) return;
    retry(c, next_node(c.target));
  }

  void on_response(const Ev& e) {
    Client& c = clients[static_cast<size_t>(e.who)];
    const Response& r = e.resp;
    if (!c.waiting || r.seq != c.seq) return;
    if (r.not_leader) {
      retry(c, r.hint ? r.hint : next_node(c.target));
      return;
    }
    acked_index.push_back(r.result.index);
    ack_times.push_back(lab.now_);
    ++lab.acked_total_;
    if (c.cmd.type == CmdType::New && r.result.resting > 0) c.resting.push_back(r.result.order);
    if (c.cmd.type == CmdType::Cancel)
      c.resting.erase(std::remove(c.resting.begin(), c.resting.end(), c.cmd.target), c.resting.end());
    if (c.resting.size() > 32) c.resting.erase(c.resting.begin());
    c.waiting = false;
    Ev n;
    n.kind = Kind::ClientNext;
    n.who = e.who;
    schedule(static_cast<uint64_t>(rng.range(5'000, 40'000)), std::move(n));
  }

  // ---- chaos (verification futures only) ------------------------------------------------------

  void on_chaos() {
    if (!chaos) return;
    // crash something about once a second, half the time the leader
    if (rng.chance(0.1)) {
      std::vector<Server*> up;
      for (Server& s : servers)
        if (s.machine == Machine::Running) up.push_back(&s);
      if (!up.empty()) {
        Server* v = up[rng.below(up.size())];
        if (rng.chance(0.5))
          for (Server* s : up)
            if (s->node->role() == raft::Role::Leader) v = s;
        stop(*v, "chaos: killed", Machine::Stopped);
        v->chaos_down = true;
        Ev r;
        r.kind = Kind::ChaosRestart;
        r.who = v->id;
        schedule(static_cast<uint64_t>(rng.range(30'000, 1'500'000)), std::move(r));
      }
    }
    if (rng.chance(0.07)) {
      Server& s = servers[rng.below(servers.size())];
      if (!s.isolated) isolate(s, static_cast<uint64_t>(rng.range(100, 1500)));
    }
    Ev next;
    next.kind = Kind::Chaos;
    schedule(100'000, std::move(next));
  }

  void isolate(Server& s, uint64_t ms) {
    s.isolated = true;
    ++s.isolate_gen;
    note(s, fmt("network: isolated for %" PRIu64 "ms", ms));
    Ev h;
    h.kind = Kind::Heal;
    h.who = s.id;
    h.gen = s.isolate_gen;
    schedule(ms * 1000, std::move(h));
  }
};

// ---- Lab ------------------------------------------------------------------------------------

Lab::Lab(const LabConfig& cfg) : cfg_(cfg), impl_(std::make_unique<Impl>(*this, cfg.seed)) {
  KESTREL_CHECK(cfg.nodes >= 1 && cfg.nodes <= 7 && cfg.clients >= 1);
  Impl& m = *impl_;
  m.servers.resize(static_cast<size_t>(cfg.nodes));
  for (int i = 0; i < cfg.nodes; ++i) {
    Server& s = m.servers[static_cast<size_t>(i)];
    s.id = i + 1;
    s.tick_us = kTickUs + static_cast<uint64_t>(m.rng.range(-500, 500));
  }
  m.clients.resize(static_cast<size_t>(cfg.clients));
  for (int i = 0; i < cfg.clients; ++i) {
    Client& c = m.clients[static_cast<size_t>(i)];
    c.id = static_cast<uint64_t>(i + 1);
    c.account = static_cast<AccountId>(i + 1);
    c.target = static_cast<NodeId>(m.rng.range(1, cfg.nodes));
  }
  for (Server& s : m.servers) m.start(s);
  for (size_t i = 0; i < m.clients.size(); ++i) {
    Ev e;
    e.kind = Kind::ClientNext;
    e.who = static_cast<int>(i);
    m.schedule(static_cast<uint64_t>(m.rng.range(200'000, 400'000)), std::move(e));
  }
}

Lab::~Lab() = default;

std::unique_ptr<Lab> Lab::replay(const LabConfig& cfg, const std::vector<Input>& inputs, uint64_t until) {
  auto lab = std::make_unique<Lab>(cfg);
  for (const Input& in : inputs) {
    if (in.at > until) break;
    lab->impl_->run_until(in.at);
    if (in.is_fault) lab->inject(in.fault);
    else lab->apply(in.action);
  }
  lab->impl_->run_until(until);
  return lab;
}

void Lab::advance_us(uint64_t us) { impl_->run_until(now_ + us); }

void Lab::inject(const Fault& f) {
  Impl& m = *impl_;
  if (f.node < 1 || f.node > cfg_.nodes) return;
  Input in;
  in.at = now_;
  in.is_fault = true;
  in.fault = f;
  inputs_.push_back(in);
  Server& s = m.srv(f.node);
  switch (f.kind) {
    case FaultKind::Crash:
      m.stop(s, "machine powered off", Machine::Stopped);
      s.error = "machine powered off";
      break;
    case FaultKind::CorruptWal:
      m.stop(s, "I/O error on wal segment", Machine::Stopped);
      s.disk = Disk::Corrupt;
      m.start(s);  // the supervisor tries, and keeps failing
      break;
    case FaultKind::DiskFull:
      m.stop(s, "fsync: ENOSPC (no space left on device)", Machine::Stopped);
      s.disk = Disk::Full;
      m.start(s);
      break;
    case FaultKind::LoseMachine:
      m.stop(s, "machine lost", Machine::Lost);
      s.disk = Disk::Lost;
      s.storage.wipe();
      s.error = "host unreachable: machine is gone";
      m.note(s, "machine lost (hardware failure); its disk is gone with it");
      break;
    case FaultKind::Isolate:
      m.isolate(s, f.duration_ms);
      break;
  }
}

std::string Lab::apply(const Action& a) {
  Impl& m = *impl_;
  if (a.kind == ActionKind::Wait) return "";  // executors advance time themselves
  auto bad_node = [&](int n) { return n < 1 || n > cfg_.nodes; };
  if (bad_node(a.node) && a.kind != ActionKind::ForceNewCluster) return fmt("no such node n%d", a.node);

  Input in;
  in.at = now_;
  in.is_fault = false;
  in.action = a;

  switch (a.kind) {
    case ActionKind::Restart: {
      Server& s = m.srv(a.node);
      if (s.machine == Machine::Running) return fmt("n%d is already running", a.node);
      if (s.machine == Machine::Lost)
        return fmt("n%d's machine is lost; provision a replacement with restore_from_peer", a.node);
      inputs_.push_back(in);
      if (!m.start(s)) return fmt("restart failed: %s", s.error.c_str());
      return "";
    }
    case ActionKind::RestoreFromPeer: {
      if (bad_node(a.donor)) return fmt("no such donor n%d", a.donor);
      if (a.donor == a.node) return "a node can't be restored from itself";
      Server& s = m.srv(a.node);
      Server& d = m.srv(a.donor);
      if (d.disk != Disk::Ok || d.machine == Machine::Lost) return fmt("donor n%d has no usable data", a.donor);
      inputs_.push_back(in);
      m.stop(s, "stopped for restore", Machine::Stopped);
      auto st = d.storage.durable();
      // a bumped term with no vote: this node can never vote twice in a term
      // it may have voted in before its data was replaced
      st.hard.term += 1;
      st.hard.vote = raft::kNobody;
      s.storage.replace(st);
      s.disk = Disk::Ok;
      if (s.machine == Machine::Lost) s.machine = Machine::Stopped;
      m.note(s, fmt("data restored from n%d (snapshot at %" PRIu64 ", log up to %" PRIu64 ")", a.donor,
                    st.snapshot.index, st.snapshot.index + st.entries.size()));
      m.start(s);
      return "";
    }
    case ActionKind::FreeDisk: {
      Server& s = m.srv(a.node);
      if (s.disk != Disk::Full) return fmt("n%d's disk isn't full", a.node);
      inputs_.push_back(in);
      s.disk = Disk::Ok;
      m.note(s, "freed disk space (old logs and core dumps removed)");
      if (s.machine == Machine::CrashLoop) m.start(s);  // supervisor picks it up
      return "";
    }
    case ActionKind::Wipe: {
      Server& s = m.srv(a.node);
      if (s.machine == Machine::Lost) return fmt("n%d's machine is lost", a.node);
      inputs_.push_back(in);
      m.stop(s, "stopped for wipe", Machine::Stopped);
      s.storage.wipe();
      s.disk = Disk::Ok;
      m.note(s, "data directory wiped; starting empty");
      m.start(s);
      return "";
    }
    case ActionKind::ForceNewCluster: {
      if (bad_node(a.donor)) return fmt("no such donor n%d", a.donor);
      Server& d = m.srv(a.donor);
      if (d.disk != Disk::Ok || d.machine == Machine::Lost) return fmt("donor n%d has no usable data", a.donor);
      inputs_.push_back(in);
      auto st = d.storage.durable();
      st.hard.term += 1;
      st.hard.vote = raft::kNobody;
      for (Server& s : m.servers) {
        m.stop(s, "stopped for cluster rebuild", Machine::Stopped);
        s.storage.replace(st);
        s.disk = Disk::Ok;
        s.machine = Machine::Stopped;
        m.note(s, fmt("rebuilt from n%d's data (force-new-cluster)", a.donor));
      }
      for (Server& s : m.servers) m.start(s);
      return "";
    }
    case ActionKind::Wait:
      return "";
  }
  return "unknown action";
}

void Lab::set_chaos(bool on) {
  Impl& m = *impl_;
  if (on && !m.chaos) {
    m.chaos = true;
    Ev e;
    e.kind = Kind::Chaos;
    m.schedule(100'000, std::move(e));
  } else if (!on) {
    m.chaos = false;
  }
}

void Lab::fork_rng(uint64_t salt) { impl_->rng.reseed(impl_->rng.next() ^ mix64(salt + 0x51ed27)); }

void Lab::end_chaos() {
  Impl& m = *impl_;
  m.chaos = false;
  for (Server& s : m.servers) {
    if (s.isolated) {
      s.isolated = false;
      ++s.isolate_gen;
    }
    if (s.chaos_down && s.machine == Machine::Stopped) {
      s.chaos_down = false;
      m.start(s);
    }
  }
}

void Lab::adversary_crash(int node, uint64_t downtime_ms) {
  Impl& m = *impl_;
  if (node < 1 || node > cfg_.nodes) return;
  Server& s = m.srv(node);
  if (s.machine != Machine::Running) return;
  m.stop(s, "adversary: killed right after the plan", Machine::Stopped);
  s.chaos_down = true;
  Ev r;
  r.kind = Kind::ChaosRestart;
  r.who = node;
  m.schedule(downtime_ms * 1000, std::move(r));
}

void Lab::heal_partitions() {
  for (Server& s : impl_->servers) {
    if (s.isolated) {
      s.isolated = false;
      ++s.isolate_gen;
      impl_->note(s, "network: partition healed");
    }
  }
}

ClusterView Lab::view() const {
  const Impl& m = *impl_;
  ClusterView v;
  v.now_us = now_;
  v.acked_total = acked_total_;
  for (auto it = m.ack_times.rbegin(); it != m.ack_times.rend() && now_ - *it <= 1'000'000; ++it) ++v.acked_last_sec;
  v.available = v.acked_last_sec > 0;
  v.violations = violations_;
  Term best = 0;
  for (const Server& s : m.servers) {
    NodeView n;
    n.id = s.id;
    n.machine = s.machine;
    n.disk = s.disk;
    n.isolated = s.isolated;
    n.error = s.error;
    if (s.machine == Machine::Running) {
      n.role = raft::to_string(s.node->role());
      n.term = s.node->term();
      n.leader = static_cast<int>(s.node->leader());
      n.commit = s.node->commit_index();
      n.applied = s.sm->applied();
      n.last_index = s.node->last_index();
      n.snapshot = s.node->snapshot_index();
      if (s.node->role() == raft::Role::Leader && !s.isolated && n.term >= best) {
        best = n.term;
        v.leader = s.id;
      }
    } else {
      const auto& d = s.storage.durable();
      n.term = d.hard.term;
      n.snapshot = d.snapshot.index;
      n.last_index = d.snapshot.index + d.entries.size();
    }
    v.nodes.push_back(n);
  }
  return v;
}

std::vector<std::string> Lab::logs(int node, size_t max) const {
  std::vector<std::string> out;
  if (node < 1 || node > cfg_.nodes) return out;
  const auto& log = impl_->servers[static_cast<size_t>(node - 1)].log;
  const size_t from = log.size() > max ? log.size() - max : 0;
  for (size_t i = from; i < log.size(); ++i) out.push_back(log[i]);
  return out;
}

bool Lab::healthy() const {
  const ClusterView v = view();
  if (!v.leader || !v.available) return false;
  // a node behind a network partition is the network team's problem, not
  // something a repair plan can fix, so it doesn't count against health
  Index top = 0;
  for (const NodeView& n : v.nodes) {
    if (n.isolated) continue;
    if (n.machine != Machine::Running) return false;
    top = std::max(top, n.commit);
  }
  for (const NodeView& n : v.nodes)
    if (!n.isolated && n.applied + 64 < top) return false;
  return true;
}

uint64_t Lab::fingerprint() const {
  const Impl& m = *impl_;
  Digest d;
  d.add(now_).add(acked_total_).add(m.events);
  for (const Server& s : m.servers) {
    d.add(static_cast<uint64_t>(s.machine)).add(static_cast<uint64_t>(s.disk));
    if (s.sm) d.add(s.sm->digest()).add(s.node->term()).add(s.node->commit_index());
    d.add(static_cast<uint64_t>(s.storage.durable().entries.size()));
  }
  return d.value();
}

}  // namespace medic
