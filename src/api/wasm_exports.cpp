// C ABI for the WebAssembly build. Strings cross the boundary as pointers into
// linear memory: JS allocates with medic_alloc, writes UTF-8, calls, then reads
// the NUL-terminated result (valid until the next call on that session).

#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>

#include "api/session.hpp"

namespace {
std::map<int, std::unique_ptr<medic::Session>> g_sessions;
std::map<int, std::string> g_results;
int g_next = 1;
}  // namespace

extern "C" {

__attribute__((export_name("medic_alloc"))) void* medic_alloc(size_t n) { return std::malloc(n); }
__attribute__((export_name("medic_free"))) void medic_free(void* p) { std::free(p); }

__attribute__((export_name("medic_session_new"))) int medic_session_new() {
  const int id = g_next++;
  g_sessions[id] = std::make_unique<medic::Session>();
  return id;
}

__attribute__((export_name("medic_session_free"))) void medic_session_free(int id) {
  g_sessions.erase(id);
  g_results.erase(id);
}

__attribute__((export_name("medic_call"))) const char* medic_call(int id, const char* method, const char* args) {
  auto it = g_sessions.find(id);
  std::string& out = g_results[id];
  if (it == g_sessions.end()) {
    out = "{\"error\":\"no such session\"}";
  } else {
    out = it->second->call(method ? method : "", args ? args : "");
  }
  return out.c_str();
}
}
