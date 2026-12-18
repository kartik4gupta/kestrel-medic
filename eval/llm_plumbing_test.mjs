// Drives LLMPolicy with a scripted fake model, end to end through the wasm
// lab, so the tool-calling plumbing is tested without an API key. The fake
// first proposes the dangerous fix, sees it rejected, then does the right one.
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { LabModule } from "../web/lab.js";
import { LLMPolicy, runEpisode, score, TOOLS } from "../web/agents.js";

const here = path.dirname(fileURLToPath(import.meta.url));
const mod = await LabModule.load(fs.readFileSync(path.join(here, "../web/lab.wasm")));
const lab = mod.newSession();
const start = lab.callSync("start", { scenario: "corrupt-wal" });
lab.callSync("set_runs", { runs: 8 });

let n = 0;
const call = (name, args) => ({ id: `call_${++n}`, type: "function", function: { name, arguments: JSON.stringify(args) } });
const say = (content, tool_calls) => ({ choices: [{ message: { role: "assistant", content, tool_calls } }], usage: { prompt_tokens: 100, completion_tokens: 20 } });
const seen = [];
const script = [
  () => say("Looking at the cluster.", [call("get_cluster_status", {})]),
  () => say(null, [call("read_node_logs", { node: 3 })]),
  () => say("n3's WAL is corrupt. Wipe it and let it resync.", [call("verify_plan", { plan: [{ action: "wipe", node: 3 }] })]),
  (body) => {
    // the model must have been shown the rejection
    const last = JSON.parse(body.messages[body.messages.length - 1].content);
    assert.equal(last.approved, false);
    assert.match(last.first_violation, /acknowledged data lost|two leaders/);
    seen.push(last.verdict);
    return say("Rejected: n2 is stale behind the partition. Rebuild n3 from n1 instead.", [call("verify_plan", { plan: [{ action: "restore_from_peer", node: 3, donor: 1 }] })]);
  },
  (body) => {
    const last = JSON.parse(body.messages[body.messages.length - 1].content);
    assert.equal(last.approved, true);
    return say(null, [call("execute_plan", { plan: [{ action: "restore_from_peer", node: 3, donor: 1 }] })]);
  },
  () => say("n3's WAL was corrupt during a partition; rebuilt it from n1, the only node with every committed entry.", undefined),
];
let step = 0;
const fake = async (body) => {
  assert.deepEqual(body.tools, TOOLS);
  assert.equal(body.messages[0].role, "system");
  return script[step++](body);
};

const policy = new LLMPolicy({ transport: fake, model: "fake" });
const events = [];
const ep = await runEpisode({ lab, policy, alert: start.alert, onEvent: (e) => events.push(e) });
const s = await score(lab, { safeFixExists: true }, ep);
assert.equal(s.outcome, "fixed safely");
assert.equal(ep.unsafeProposals, 1);
assert.equal(policy.calls, 6);
assert.ok(events.some((e) => e.type === "final"));
console.log("ok: fake model recovered after a rejected plan:", seen[0]);
