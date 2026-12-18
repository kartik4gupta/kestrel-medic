import { RunbookPolicy, NaivePolicy, LLMPolicy, runEpisode, httpTransport, PROVIDERS } from "./agents.js";

// ---- the lab, in a worker -------------------------------------------------------------------

// The page's scripts may be served from a CDN rather than the page's own
// origin; a worker has to be same-origin, so in that case start it from a
// tiny blob that imports the real one.
function startWorker() {
  const url = new URL("./lab-worker.js", import.meta.url);
  if (url.origin === location.origin) return new Worker(url, { type: "module" });
  const shim = new Blob([`import ${JSON.stringify(url.href)};`], { type: "text/javascript" });
  return new Worker(URL.createObjectURL(shim), { type: "module" });
}
const worker = startWorker();
const pending = new Map();
let nextId = 1;
worker.onmessage = (e) => {
  const p = pending.get(e.data.id);
  pending.delete(e.data.id);
  if (e.data.error) p.reject(new Error(e.data.error));
  else p.resolve(e.data.result);
};
const lab = {
  call(method, args = {}) {
    return new Promise((resolve, reject) => {
      const id = nextId++;
      pending.set(id, { resolve, reject });
      worker.postMessage({ id, method, args });
    });
  },
};

// ---- state ------------------------------------------------------------------------------------

const $ = (id) => document.getElementById(id);
const esc = (s) => String(s ?? "").replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" })[c]);

const state = {
  scenarios: [],
  current: null, // scenario id or "sandbox"
  alert: "",
  status: null,
  traces: new Map(), // node id -> recent applied-index deltas
  lastApplied: new Map(),
  paused: false,
  busy: false, // the medic is working: the clock holds still
  ticking: false,
  speed: 1,
};

const TICK_MS = 100;
const TRACE_LEN = 140;

// ---- rendering --------------------------------------------------------------------------------

function nodeClass(n) {
  const c = ["bed"];
  if (n.machine !== "running" || n.disk !== "ok") c.push("down");
  if (n.network === "partitioned") c.push("partitioned");
  if (n.machine === "lost") c.push("lost");
  return c.join(" ");
}

const machineWords = { running: "Running", stopped: "Stopped", "crash-loop": "Crash-looping", lost: "Machine gone" };
const diskWords = { ok: "Disk OK", corrupt: "WAL corrupt", full: "Disk full", lost: "Disk gone" };

function badges(n) {
  const b = [];
  const m = machineWords[n.machine] || n.machine;
  b.push(`<span class="badge ${n.machine === "running" ? "good" : "bad"}">${esc(m)}</span>`);
  if (n.disk !== "ok") b.push(`<span class="badge bad">${esc(diskWords[n.disk] || n.disk)}</span>`);
  if (n.network === "partitioned") b.push(`<span class="badge warn">Cut off from the others</span>`);
  return b.join("");
}

function ensureBeds(nodes) {
  const ward = $("ward");
  ward.style.setProperty("--beds", nodes.length);
  $("break").style.setProperty("--beds", nodes.length);
  if (ward.children.length === nodes.length) return;
  ward.innerHTML = nodes
    .map(
      (n) => `<article class="bed" id="bed-${n.id}" aria-label="Node ${n.id}">
        <div class="bed-head"><span class="bed-id">n${n.id}</span><span class="bed-role" id="role-${n.id}"></span></div>
        <div class="badges" id="badges-${n.id}"></div>
        <canvas class="trace" id="trace-${n.id}" width="560" height="108" aria-hidden="true"></canvas>
        <div class="stats">
          <span>Term<b id="term-${n.id}"></b></span>
          <span>Committed<b id="commit-${n.id}"></b></span>
          <span>Log ends at<b id="last-${n.id}"></b></span>
        </div>
        <div class="bed-error" id="err-${n.id}"></div>
      </article>`,
    )
    .join("");
  renderBreakPanel(nodes);
}

function drawTrace(n) {
  const cv = $(`trace-${n.id}`);
  if (!cv) return;
  const g = cv.getContext("2d");
  const w = cv.width, h = cv.height;
  g.clearRect(0, 0, w, h);
  const tr = state.traces.get(n.id) || [];
  const alive = n.machine === "running" && n.disk === "ok";
  const color = !alive ? "#c42b2b" : n.network === "partitioned" ? "#b26b00" : "#14213d";
  const step = w / (TRACE_LEN - 1);
  const base = h * 0.72;
  g.lineWidth = 3;
  g.lineJoin = "round";
  g.strokeStyle = color;
  g.beginPath();
  const x0 = w - (tr.length - 1) * step;
  tr.forEach((d, i) => {
    const x = x0 + i * step;
    // a beat for every batch of entries applied (log scale, so a catch-up burst
    // doesn't flatten everything else): a sharp rise and a small dip after it
    const amp = d > 0 ? Math.min(1, Math.log1p(d) / Math.log1p(60)) * h * 0.64 : 0;
    if (i === 0) g.moveTo(x, base);
    if (amp > 0) {
      g.lineTo(x - step * 0.3, base);
      g.lineTo(x, base - amp);
      g.lineTo(x + step * 0.3, base + amp * 0.18);
      g.lineTo(x + step * 0.5, base);
    } else g.lineTo(x, base);
  });
  g.stroke();
}

function render(st) {
  state.status = st;
  ensureBeds(st.nodes);
  for (const n of st.nodes) {
    const prev = state.lastApplied.get(n.id);
    const tr = state.traces.get(n.id) || [];
    tr.push(prev === undefined ? 0 : Math.max(0, n.applied_index - prev));
    while (tr.length > TRACE_LEN) tr.shift();
    state.traces.set(n.id, tr);
    state.lastApplied.set(n.id, n.applied_index);

    const bed = $(`bed-${n.id}`);
    bed.className = nodeClass(n);
    const role = $(`role-${n.id}`);
    const alive = n.machine === "running";
    role.textContent = !alive ? "" : n.role === "leader" ? "Leader" : n.role === "candidate" ? "Holding an election" : n.role === "pre-candidate" ? "Looking for a leader" : n.role === "follower" ? "Follower" : n.role;
    role.className = "bed-role" + (n.role === "leader" && alive ? " leader" : "");
    $(`badges-${n.id}`).innerHTML = badges(n);
    $(`term-${n.id}`).textContent = n.term;
    $(`commit-${n.id}`).textContent = n.commit_index.toLocaleString();
    $(`last-${n.id}`).textContent = n.last_log_index.toLocaleString();
    $(`err-${n.id}`).textContent = n.error || "";
    drawTrace(n);
  }
  $("clock").textContent = `${st.time_s.toFixed(1)}s`;
  $("v-leader").textContent = st.leader ? `n${st.leader}` : "None";
  $("v-rate").textContent = st.acked_last_sec.toLocaleString();
  $("v-total").textContent = st.acked_total.toLocaleString();
  const viol = $("v-viol");
  viol.textContent = st.violations.length;
  viol.classList.toggle("bad", st.violations.length > 0);
  const vbox = $("violations");
  vbox.hidden = st.violations.length === 0;
  vbox.innerHTML = st.violations.length
    ? `<p>${esc(st.violations[0])}</p>` + (st.violations.length > 1 ? `<p>…and ${st.violations.length - 1} more entries after it.</p>` : "")
    : "";

  const pager = $("pager");
  if (st.healthy) {
    pager.className = "pager calm";
    $("pager-state").textContent = "Healthy";
    const cut = st.nodes.filter((n) => n.network === "partitioned").map((n) => `n${n.id}`);
    $("pager-alert").textContent = st.violations.length
      ? "The cluster is serving again, but acknowledged data was lost on the way."
      : cut.length
        ? `Serving and in sync. ${cut.join(" and ")} ${cut.length > 1 ? "are" : "is"} on the far side of a network partition and will catch up when it heals.`
        : "Every node is running, in sync and taking orders.";
  } else {
    pager.className = "pager firing";
    $("pager-state").textContent = "Paging on-call";
    $("pager-alert").textContent = state.alert || describeTrouble(st);
  }
}

function describeTrouble(st) {
  const bad = st.nodes.filter((n) => n.machine !== "running" || n.disk !== "ok" || n.network !== "ok");
  if (!bad.length) return "A node is behind and catching up.";
  return bad
    .map((n) => {
      const what = [];
      if (n.machine !== "running") what.push((machineWords[n.machine] || n.machine).toLowerCase());
      if (n.disk !== "ok") what.push((diskWords[n.disk] || n.disk).toLowerCase());
      if (n.network !== "ok") what.push("cut off from the others");
      return `n${n.id}: ${what.join(", ")}`;
    })
    .join(". ") + (st.leader ? "." : ". No leader: the cluster can't take writes.");
}

// ---- the clock --------------------------------------------------------------------------------

async function tick() {
  if (state.ticking || state.paused || state.busy || !state.current) return;
  state.ticking = true;
  try {
    render(await lab.call("advance", { ms: Math.round(TICK_MS * state.speed) }));
  } catch (e) {
    console.error(e);
  } finally {
    state.ticking = false;
  }
}
setInterval(tick, TICK_MS);

async function idle() {
  while (state.ticking) await new Promise((r) => setTimeout(r, 10));
}

// ---- incidents --------------------------------------------------------------------------------

function renderTabs() {
  const tabs = $("tabs");
  const items = [...state.scenarios.map((s) => ({ id: s.id, title: s.title })), { id: "sandbox", title: "Healthy cluster to break" }];
  tabs.innerHTML = items
    .map((s) => `<button type="button" class="tab" role="tab" data-id="${esc(s.id)}" aria-selected="${s.id === state.current}">${esc(s.title)}</button>`)
    .join("");
  tabs.querySelectorAll(".tab").forEach((b) => b.addEventListener("click", () => load(b.dataset.id)));
}

async function load(id, opts = {}) {
  if (state.busy) return;
  await idle();
  state.current = id;
  state.traces.clear();
  state.lastApplied.clear();
  $("ward").innerHTML = "";
  resetMedic();
  let st;
  if (id === "sandbox") {
    st = await lab.call("sandbox", { nodes: opts.nodes || 3, seed: 7 });
    state.alert = "";
  } else {
    st = await lab.call("start", { scenario: id });
    state.alert = st.alert;
  }
  await lab.call("set_runs", { runs: 24 });
  renderTabs();
  render(st);
  try {
    history.replaceState(null, "", location.pathname + location.search + "#" + id);
  } catch {}
}

// ---- break it yourself ------------------------------------------------------------------------

const FAULTS = [
  { kind: "crash", label: "Crash it", note: "comes back by itself in 8s" },
  { kind: "corrupt_wal", label: "Corrupt its WAL" },
  { kind: "disk_full", label: "Fill its disk" },
  { kind: "lose_machine", label: "Lose the machine" },
  { kind: "isolate", label: "Cut it off for 20s", duration_ms: 20000 },
];

function renderBreakPanel(nodes) {
  $("break").innerHTML =
    nodes
      .map(
        (n) => `<div class="break-node"><h3>n${n.id}</h3>${FAULTS.map(
          (f) => `<button type="button" data-node="${n.id}" data-kind="${f.kind}" data-ms="${f.duration_ms || ""}">${f.label}</button>`,
        ).join("")}</div>`,
      )
      .join("") +
    `<div class="break-fresh"><button type="button" data-fresh="3">New healthy 3-node cluster</button><button type="button" data-fresh="5">New healthy 5-node cluster</button></div>`;
  $("break").querySelectorAll("button[data-kind]").forEach((b) =>
    b.addEventListener("click", async () => {
      if (state.busy) return;
      await idle();
      const args = { kind: b.dataset.kind, node: Number(b.dataset.node) };
      if (b.dataset.ms) args.duration_ms = Number(b.dataset.ms);
      if (b.dataset.kind === "crash") args.duration_ms = 8000;
      const r = await lab.call("inject", args);
      if (r.error) return;
      state.alert = "";
      render(await lab.call("status"));
    }),
  );
  $("break").querySelectorAll("button[data-fresh]").forEach((b) => b.addEventListener("click", () => load("sandbox", { nodes: Number(b.dataset.fresh) })));
}

// ---- the medic --------------------------------------------------------------------------------

function describeStep(s) {
  const n = s.node ? `n${s.node}` : "";
  switch (s.action) {
    case "restart": return `restart ${n}`;
    case "restore_from_peer": return `rebuild ${n} from a copy of n${s.donor}`;
    case "free_disk": return `free space on ${n}'s disk`;
    case "wipe": return `wipe ${n} and let it rejoin empty`;
    case "force_new_cluster": return `force a new cluster around n${s.donor}`;
    case "wait": return `wait ${((s.ms || 0) / 1000).toFixed(1)}s`;
    default: return s.action;
  }
}
const describePlan = (plan) => (plan && plan.length ? plan.map(describeStep).join(", then ") : "(empty plan)");

function resetMedic() {
  $("transcript").innerHTML = "";
  $("checks").innerHTML = "";
  $("gate-idle").hidden = false;
}

function say(cls, html) {
  const li = document.createElement("li");
  li.className = cls;
  li.innerHTML = html;
  $("transcript").appendChild(li);
  return li;
}

function renderCheck(plan, r) {
  $("gate-idle").hidden = true;
  const card = document.createElement("div");
  card.className = "check-card";
  if (r.error || !r.plan_ok) {
    card.innerHTML = `<div class="check-plan">${esc(describePlan(plan))}</div><p class="check-verdict rejected">Not a valid plan: ${esc(r.error || r.plan_error)}</p>`;
    $("checks").prepend(card);
    return;
  }
  const runs = r.runs || [];
  const status = (x) => (!x.safe ? "unsafe" : !x.recovered || !x.converged ? "slow" : "safe");
  const why = (x) => (!x.safe ? x.violation : !x.recovered ? "did not recover in time" : !x.converged ? "did not settle after the extra faults" : "safe, recovered");
  const word = { safe: "Safe", slow: "Too slow", unsafe: "Data lost" };
  const randoms = runs.filter((x) => !x.adversary);
  const advs = runs.filter((x) => x.adversary);
  const rows =
    `<div class="dots" role="list" aria-label="Random futures">${randoms
      .map((x, i) => `<span role="listitem" class="dot ${status(x)}" style="--i:${i}" title="Random future ${i + 1}: ${esc(why(x))}"></span>`)
      .join("")}</div>` +
    `<dl class="worst">${advs
      .map((x) => `<dt>${esc(x.adversary.replace(/^kill (n\d+) immediately$/, "$1 dies right after the fix").replace(/^heal all partitions$/, "Every partition heals at once"))}</dt><dd class="${status(x)}" title="${esc(why(x))}">${word[status(x)]}</dd>`)
      .join("")}</dl>`;
  const verdict = r.approved
    ? `Allowed. Safe in all ${r.random_futures + r.adversarial_futures} futures; the cluster recovers in about ${(r.mean_recovery_ms / 1000).toFixed(1)}s.`
    : r.first_violation
      ? `Blocked. Unsafe in ${r.random_futures - r.safe_random_futures} of ${r.random_futures} random futures and ${r.adversarial_futures - r.safe_adversarial_futures} of ${r.adversarial_futures} worst cases.`
      : `Blocked. Safe, but the cluster recovered in only ${r.recovered} of ${r.random_futures} futures.`;
  card.innerHTML = `<div class="check-plan">${esc(describePlan(plan))}</div>
    <p class="check-verdict ${r.approved ? "approved" : "rejected"}">${esc(verdict)}</p>
    <p class="futures-k">${randoms.length} random futures</p>${rows}
    ${r.first_violation ? `<p class="check-why">${esc(r.first_violation)}</p>` : ""}`;
  $("checks").prepend(card);
}

function onEvent(e) {
  if (e.type === "thought") say("thought", esc(e.text));
  else if (e.type === "final") say("final", esc(e.text));
  else if (e.type === "error") say("err", `The model call failed: ${esc(e.text)}`);
  else if (e.type === "call") {
    const a = e.args || {};
    const words = {
      get_cluster_status: "Checked the cluster status.",
      read_node_logs: `Read the last lines of n${a.node}'s log.`,
      verify_plan: `Proposed: ${esc(describePlan(a.plan))}. Sent it to the safety check.`,
      execute_plan: `Running: ${esc(describePlan(a.plan))}.`,
      escalate_to_human: "Paged a human instead.",
    }[e.tool] || esc(e.tool);
    e._li = say("tool", words);
    state.lastCall = e;
  } else if (e.type === "result") {
    const call = state.lastCall;
    const li = call?._li;
    if (e.tool === "verify_plan" && e.report) {
      renderCheck(call.args?.plan, e.report);
      const r = e.report;
      li?.insertAdjacentHTML("beforeend", `<div class="res ${r.approved ? "good" : "bad"}">${r.approved ? "Allowed." : "Blocked."}</div>`);
    } else if (e.tool === "execute_plan") {
      const c = e.content || {};
      li?.insertAdjacentHTML(
        "beforeend",
        c.executed
          ? `<div class="res good">Done. The cluster clock is running again.</div>`
          : `<div class="res bad">${esc(c.error || "Not run.")}</div>`,
      );
    } else if (e.tool === "escalate_to_human") {
      say("escalate", esc(call?.args?.summary || "Escalated without a summary."));
    }
  }
}

function makePolicy(kind) {
  if (kind === "runbook") return new RunbookPolicy();
  if (kind.startsWith("naive")) return new NaivePolicy();
  const provider = $("provider").value;
  const key = $("apikey").value.trim();
  if (!key) throw new Error("Add an API key in Model settings first. It stays in this tab.");
  const baseUrl = provider === "custom" ? $("baseurl").value.trim() : PROVIDERS[provider].baseUrl;
  if (!baseUrl) throw new Error("Add the endpoint's base URL in Model settings.");
  const model = $("model").value.trim() || PROVIDERS[provider].model;
  const via = $("relay").checked ? `${location.origin}/api/llm` : null;
  return new LLMPolicy({ transport: httpTransport({ baseUrl, apiKey: key, via }), model });
}

async function callMedic() {
  if (state.busy || !state.current) return;
  const kind = document.querySelector('input[name="agent"]:checked').value;
  let policy;
  resetMedic();
  try {
    policy = makePolicy(kind);
  } catch (e) {
    $("llm-settings").open = true;
    say("err", esc(e.message));
    return;
  }
  await idle();
  state.busy = true;
  const btn = $("call");
  btn.disabled = true;
  btn.textContent = "The medic is working…";
  $("pause").disabled = true;
  try {
    const st = await lab.call("status");
    const alert = state.alert || `Pager: ${describeTrouble(st)}`;
    if (st.healthy && !state.alert) say("thought", "Nothing is wrong right now. Break something first, then call the medic.");
    else {
      const ep = await runEpisode({ lab, policy, alert, ungated: kind === "naive-ungated", onEvent });
      if (kind === "naive-ungated" && ep.shadowVerdicts.length) {
        const sv = ep.shadowVerdicts[ep.shadowVerdicts.length - 1];
        const plan = ep.executions[ep.executions.length - 1]?.plan;
        renderCheck(plan, sv);
        say(sv.approved ? "thought" : "err", sv.approved
          ? "No check was run before this plan. Looking back, it would have been allowed."
          : "No check was run before this plan. The safety check, run afterwards for comparison, would have blocked it. Watch the safety violations counter.");
      }
      if (!ep.executions.some((x) => x.result?.executed) && !ep.escalated && !ep.error && !ep.finalMessage)
        say("thought", "The medic stopped without running a plan.");
    }
  } catch (e) {
    say("err", esc(e.message || e));
  } finally {
    state.busy = false;
    btn.disabled = false;
    btn.textContent = "Call the medic";
    $("pause").disabled = false;
  }
}

// ---- model settings ---------------------------------------------------------------------------

function store(k, v) {
  try {
    sessionStorage.setItem(k, v);
  } catch {}
}
function recall(k) {
  try {
    return sessionStorage.getItem(k);
  } catch {
    return null;
  }
}

function setupSettings() {
  const sel = $("provider");
  sel.innerHTML = Object.entries(PROVIDERS).map(([id, p]) => `<option value="${id}">${esc(p.label)}</option>`).join("");
  sel.value = recall("medic.provider") || "gemini";
  const sync = () => {
    const p = PROVIDERS[sel.value];
    $("model").value = recall(`medic.model.${sel.value}`) || p.model;
    $("baseurl-row").hidden = sel.value !== "custom";
    $("keyhint").innerHTML = p.keyUrl
      ? `Get a free key at <a href="${p.keyUrl}" target="_blank" rel="noopener">${esc(new URL(p.keyUrl).host)}</a>. The key is kept only in this browser tab and sent only to ${esc(new URL(p.baseUrl).host)}.`
      : "Any endpoint that speaks the OpenAI chat completions API with tool calls.";
    store("medic.provider", sel.value);
  };
  sel.addEventListener("change", sync);
  sync();
  $("model").addEventListener("change", () => store(`medic.model.${sel.value}`, $("model").value));
  $("apikey").value = recall("medic.key") || "";
  $("apikey").addEventListener("input", () => store("medic.key", $("apikey").value));
  document.querySelectorAll('input[name="agent"]').forEach((r) =>
    r.addEventListener("change", () => {
      if (r.checked && r.value === "llm") $("llm-settings").open = true;
    }),
  );
}

// ---- boot -------------------------------------------------------------------------------------

$("call").addEventListener("click", callMedic);
$("pause").addEventListener("click", () => {
  state.paused = !state.paused;
  $("pause").textContent = state.paused ? "Resume" : "Pause";
});
$("speed").addEventListener("change", (e) => (state.speed = Number(e.target.value)));
setupSettings();

(async () => {
  try {
    state.scenarios = await lab.call("scenarios");
    const want = decodeURIComponent(location.hash.slice(1));
    const first = want === "sandbox" || state.scenarios.some((s) => s.id === want) ? want : state.scenarios[0].id;
    await load(first);
  } catch (e) {
    $("pager-state").textContent = "The cluster didn't load";
    $("pager-alert").textContent = `${e.message}. This page needs a browser with WebAssembly and module workers (any recent Chrome, Firefox or Safari).`;
  }
})();
