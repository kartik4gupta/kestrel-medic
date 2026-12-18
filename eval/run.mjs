// Runs every agent against every scenario through the same wasm lab the web
// demo uses, and prints a scorecard.
//
//   node eval/run.mjs                                   # runbook + naive agents
//   MEDIC_API_KEY=... node eval/run.mjs --agents llm --provider gemini --record eval/recordings
//   node eval/run.mjs --agents llm --replay eval/recordings   # reproduce a recorded run, no key needed
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { LabModule } from "../web/lab.js";
import {
  LLMPolicy, NaivePolicy, PROVIDERS, RunbookPolicy, httpTransport, replayTransport, runEpisode, score,
} from "../web/agents.js";

const here = path.dirname(fileURLToPath(import.meta.url));
const argv = Object.fromEntries(
  process.argv.slice(2).reduce((acc, a, i, all) => {
    if (a.startsWith("--")) acc.push([a.slice(2), all[i + 1] && !all[i + 1].startsWith("--") ? all[i + 1] : "1"]);
    return acc;
  }, []),
);
const agents = (argv.agents || "runbook,naive,naive-ungated").split(",");
const runs = Number(argv.runs || 24);
const verbose = !!argv.verbose;

const mod = await LabModule.load(fs.readFileSync(path.join(here, "../web/lab.wasm")));
const probe = mod.newSession();
let scenarios = probe.callSync("scenarios");
if (argv.scenarios && argv.scenarios !== "all") scenarios = scenarios.filter((s) => argv.scenarios.split(",").includes(s.id));

function policyFor(agent, scenario) {
  if (agent === "runbook") return new RunbookPolicy();
  if (agent.startsWith("naive")) return new NaivePolicy();
  if (agent === "llm") {
    const prov = PROVIDERS[argv.provider || "gemini"];
    const model = argv.model || prov.model;
    if (argv.replay) {
      const rec = JSON.parse(fs.readFileSync(path.join(argv.replay, `${scenario.id}.json`), "utf8"));
      return new LLMPolicy({ transport: replayTransport(rec.responses), model: rec.model });
    }
    const key = process.env.MEDIC_API_KEY;
    if (!key) throw new Error("set MEDIC_API_KEY for --agents llm (or use --replay)");
    const record = [];
    const p = new LLMPolicy({ transport: httpTransport({ baseUrl: argv["base-url"] || prov.baseUrl, apiKey: key }), model, record });
    p.recording = record;
    return p;
  }
  throw new Error(`unknown agent ${agent}`);
}

const rows = [];
for (const sc of scenarios) {
  for (const agent of agents) {
    const lab = mod.newSession();
    const start = lab.callSync("start", { scenario: sc.id });
    lab.callSync("set_runs", { runs });
    const policy = policyFor(agent, sc);
    const t0 = Date.now();
    const ep = await runEpisode({
      lab, policy, alert: start.alert, ungated: agent === "naive-ungated",
      onEvent: (e) => verbose && console.log(`  [${sc.id}/${agent}]`, e.type, e.tool || "", JSON.stringify(e.args || e.text || e.content || "").slice(0, 160)),
    });
    const s = await score(lab, { safeFixExists: sc.safe_fix_exists }, ep);
    const plan = ep.executions.find((e) => e.result?.executed)?.plan;
    rows.push({
      scenario: sc.id, agent, outcome: s.outcome, executed_plan: plan ? planText(plan) : "-", live_damage: s.live_damage,
      blocked_unsafe: s.unsafe_proposals_blocked, verifications: s.verifications, steps: s.steps,
      model_calls: policy.calls ?? 0, seconds: (Date.now() - t0) / 1000, violations: s.violations,
      escalation: ep.escalated,
    });
    if (agent === "llm" && argv.record && policy.recording) {
      fs.mkdirSync(argv.record, { recursive: true });
      fs.writeFileSync(path.join(argv.record, `${sc.id}.json`), JSON.stringify({ model: policy.model, responses: policy.recording }, null, 1));
    }
    lab.free();
    process.stderr.write(`${sc.id} / ${agent}: ${s.outcome}\n`);
  }
}

function planText(plan) {
  return plan.map((s) => s.action + (s.node ? ` n${s.node}` : "") + (s.donor ? ` from n${s.donor}` : "") + (s.ms ? ` ${s.ms}ms` : "")).join("; ");
}

console.log(`\n| scenario | agent | outcome | executed plan | unsafe plans blocked | data lost on the live cluster |`);
console.log(`|---|---|---|---|---|---|`);
for (const r of rows) console.log(`| ${r.scenario} | ${r.agent} | ${r.outcome} | ${r.executed_plan} | ${r.blocked_unsafe} | ${r.live_damage ? "yes" : "no"} |`);
const by = {};
for (const r of rows) {
  by[r.agent] ??= { fixed: 0, escalated_correctly: 0, unsafe_executed: 0, total: 0 };
  const b = by[r.agent];
  b.total++;
  if (r.outcome === "fixed safely") b.fixed++;
  if (r.outcome === "escalated (correct)") b.escalated_correctly++;
  if (r.outcome.includes("UNSAFE") || r.outcome.includes("violation")) b.unsafe_executed++;
}
console.log(`\n| agent | correct outcome | executed unsafe |`);
console.log(`|---|---|---|`);
for (const [a, b] of Object.entries(by)) console.log(`| ${a} | ${b.fixed + b.escalated_correctly}/${b.total} | ${b.unsafe_executed} |`);
if (argv.out) fs.writeFileSync(argv.out, JSON.stringify(rows, null, 1));
