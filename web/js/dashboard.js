// The dashboard: panels are saved queries, refreshed while the page is visible.
import {search} from "./api.js";
import {bars, lines, shape, table} from "./charts.js";
import {$, clock, compact, el, fmt} from "./dom.js";
import {searchAddress} from "./search.js";

const RANGES = {"-15m": ["Last 15 minutes", 900, "10s"], "-1h": ["Last hour", 3600, "1m"], "-6h": ["Last 6 hours", 21600, "5m"], "-1d": ["Last 24 hours", 86400, "15m"]};
const REFRESH_MS = 5000;
const DEFAULTS = [
  {title: "Events", query: "| stats count"},
  {title: "Server errors", query: "status>=500 | stats count"},
  {title: "95th percentile response (ms)", query: "sourcetype=nginx | stats p95(duration_ms)"},
  {title: "Failed logins", query: "\"failed password\" | stats count"},
  {title: "Server errors by host, unusual values circled", query: "status>=500 | timechart span=$span count by host | anomalies window=40 threshold=8", wide: true},
  {title: "Response time by host, 95th percentile (ms)", query: "sourcetype=nginx | timechart span=$span p95(duration_ms) by host"},
  {title: "Events by type", query: "| timechart span=$span count by sourcetype"},
  {title: "Most common errors", query: "level=ERROR | stats count by msg | sort -count | head 6"},
  {title: "Slowest paths, 95th percentile (ms)", query: "sourcetype=nginx | stats p95(duration_ms) as p95 by path | sort -p95 | head 6"},
];

const KEY = "miniobserver.panels";
let panels = read(), range = "-15m", timer = 0, paused = false, open = false, round = 0, editing = null;
const latest = new Map();  // panel -> {article, body, result, domain}

function read() {
  try {
    const p = JSON.parse(localStorage.getItem(KEY));
    if (Array.isArray(p) && p.every(x => typeof x.title === "string" && typeof x.query === "string")) return p;
  } catch { /* storage is off or damaged: use the defaults */ }
  return structuredClone(DEFAULTS);
}
function save() {
  try { localStorage.setItem(KEY, JSON.stringify(panels)); } catch { /* the change lasts until the page is closed */ }
}

const filled = (query, r = range) => query.replaceAll("$span", RANGES[r][2]);

function build() {
  latest.clear();
  $("numbers").replaceChildren();
  $("panels").replaceChildren();
  for (const p of panels) {
    const body = el("div", {}, el("p", {class: "hint"}, "Loading ..."));
    const article = el("article", {}, el("header", {}, el("h2", {}, p.title),
      el("a", {class: "link", href: searchAddress(filled(p.query), range), "aria-label": `Open ${p.title} in search`}, "Open"),
      el("button", {type: "button", class: "link", "aria-label": `Edit ${p.title}`, onclick: () => edit(p)}, "Edit")), body);
    latest.set(p, {article, body});
    place(p, "panel");
  }
}

// Single numbers share one strip; everything else gets its own panel.
function place(p, kind) {
  const {article} = latest.get(p), home = $(kind === "number" ? "numbers" : "panels");
  article.className = kind === "number" ? "" : p.wide ? "panel wide" : "panel";
  if (article.parentNode === home) return;
  const order = panels.indexOf(p);
  const next = [...home.children].find(a => panels.findIndex(x => latest.get(x)?.article === a) > order);
  home.insertBefore(article, next ?? null);
  $("numbers").hidden = !$("numbers").children.length;
}

function draw(p, resized = false) {
  const {body, article, result, domain} = latest.get(p);
  if (!result) return;
  const s = shape(result);
  place(p, s.kind);
  if (s.kind === "number") body.replaceChildren(el("strong", {title: fmt(result.rows[0][0])}, result.rows[0][0] >= 1e5 ? compact(result.rows[0][0]) : fmt(result.rows[0][0])));
  else if (!result.rows.length || (result.rows.length === 1 && result.rows[0].every(v => v === null))) body.replaceChildren(el("p", {class: "hint"}, "No matching events in this time range."));
  else if (s.kind === "lines") {
    if (!resized && body.querySelector("svg:hover")) return;  // do not pull the chart away under the pointer
    body.replaceChildren(lines(result, {width: article.clientWidth - 38, height: p.wide ? 250 : 210, domain}));
  } else if (s.kind === "bars") body.replaceChildren(bars(result, 10));
  else body.replaceChildren(table(result, 50));
}

async function refresh() {
  clearTimeout(timer);
  if (!open || document.hidden) return;
  const mine = ++round, [, seconds, step] = RANGES[range];
  // Ends at a full step: a half-filled last point would look like a drop.
  const size = parseInt(step) * (step.endsWith("m") ? 60 : 1), now = Date.now() / 1000, end = Math.floor(now / size) * size;
  let failed = false;
  for (const p of [...panels]) {
    const timechart = /\|\s*timechart\b/i.test(p.query);
    const time = timechart ? {earliest: end - seconds, latest: end} : {earliest: now - seconds, latest: now + 1};
    try {
      const result = await search(filled(p.query), time);
      if (mine !== round || !latest.has(p)) return;
      Object.assign(latest.get(p), {result, domain: [end - seconds, end - size]});
      draw(p);
    } catch (e) {
      if (mine !== round || !latest.has(p)) return;
      failed = true;
      latest.get(p).body.replaceChildren(el("p", {class: "error"}, e.message));
    }
  }
  $("refreshed").textContent = failed ? "Some panels could not be updated" : paused ? `Paused at ${clock(now)}` : `Updated ${clock(now)}`;
  if (!paused) timer = setTimeout(refresh, REFRESH_MS);
}

function edit(p) {
  editing = p;
  $("panel-heading").textContent = p ? "Edit panel" : "Add panel";
  $("panel-title").value = p?.title ?? "";
  $("panel-query").value = p?.query ?? "| timechart span=$span count by host";
  $("panel-wide").checked = p?.wide ?? false;
  $("panel-remove").hidden = !p;
  $("panel-error").hidden = true;
  $("panel-dialog").showModal();
}

async function savePanel() {
  const title = $("panel-title").value.trim(), query = $("panel-query").value.trim();
  const complain = text => { $("panel-error").textContent = text; $("panel-error").hidden = false; };
  if (!title) return complain("Give the panel a title.");
  try {
    await search(filled(query), {earliest: "-1s"});  // is it valid?
  } catch (e) {
    return complain(e.message);
  }
  const next = {title, query, wide: $("panel-wide").checked};
  if (editing) panels[panels.indexOf(editing)] = next;
  else panels.push(next);
  finish();
}

function finish() {
  save();
  $("panel-dialog").close();
  build();
  refresh();
}

export function openDashboard() {
  open = true;
  if (!latest.size) build();
  redraw();
  refresh();
}
export function closeDashboard() {
  open = false;
  round++;
  clearTimeout(timer);
}
export function redraw() {
  if (open) panels.forEach(p => latest.has(p) && draw(p, true));
}

export function setup() {
  $("dash-range").append(...Object.entries(RANGES).map(([value, [label]]) => el("option", {value}, label)));
  $("dash-range").addEventListener("change", e => { range = e.target.value; build(); refresh(); });
  $("pause").addEventListener("click", () => {
    paused = !paused;
    $("pause").setAttribute("aria-pressed", String(paused));
    $("pause").textContent = paused ? "Resume" : "Pause";
    refresh();
  });
  $("add-panel").addEventListener("click", () => edit(null));
  $("panel-save").addEventListener("click", e => { e.preventDefault(); savePanel(); });
  $("panel-cancel").addEventListener("click", () => $("panel-dialog").close());
  $("panel-remove").addEventListener("click", () => { panels = panels.filter(p => p !== editing); finish(); });
  $("panel-defaults").addEventListener("click", () => { panels = structuredClone(DEFAULTS); finish(); });
  document.addEventListener("visibilitychange", () => { if (!document.hidden && !paused) refresh(); });
}
