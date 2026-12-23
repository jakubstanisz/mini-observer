// The search page.
import {search, storage} from "./api.js";
import {barList, bars, histogram, lines, shape, table} from "./charts.js";
import {$, day, el, fmt, ms, plural, precise, stamp} from "./dom.js";
import {createEditor} from "./editor.js";
import {showEngine} from "./engine.js";
import {fieldsOf, narrow, selection, span, step, wanted, word} from "./query.js";

const EXAMPLES = {
  "Server errors by host": "status>=500 | timechart span=1m count by host",
  "Unusual minutes": "status>=500 | timechart span=1m count by host | anomalies",
  "Most common errors": "level=ERROR | stats count by msg | sort -count",
  "Slowest paths": "sourcetype=nginx | stats p95(duration_ms) as p95 count by path | sort -p95",
  "Failed root logins": "\"failed password\" root",
  "One request in a million": "66a76e4d69792d67",
};
const PAGE = 100;

let state = {query: "", range: "-1h", from: null, to: null, view: "results", limit: PAGE};
let run = null;      // {result, query, time, domain, ...} of the last successful search
let serial = 0, redrawEngine = null, abort = null;
const known = new Map();  // field name -> values seen, for suggestions
const editor = createEditor({onSubmit: submit, fields: () => known});

// ---- Address: #/search?q=...&range=-1h or &from=...&to=... ----

function address(s) {
  const p = new URLSearchParams({q: s.query});
  if (s.from !== null) { p.set("from", s.from); p.set("to", s.to); } else p.set("range", s.range);
  if (s.view !== "results") p.set("view", s.view);
  return `#/search?${p}`;
}
export const searchAddress = (query, range) => address({query, range, from: null, view: "results"});

export const windowAddress = (query, from, to) => address({query, from, to, view: "results"});

function go(change, replace = false) {
  const next = {...state, limit: PAGE, ...change}, to = address(next);
  state = next;
  if (location.hash !== to) history[replace ? "replaceState" : "pushState"](null, "", to);
  load();
}

export function openSearch(params) {
  const number = k => params.has(k) && Number.isFinite(+params.get(k)) ? +params.get(k) : null;
  const from = number("from"), to = number("to"), range = params.get("range") ?? "-1h";
  const next = {query: params.get("q") ?? "", range: [...$("range").options].some(o => o.value === range && range !== "custom") ? range : "-1h",
                from: to === null ? null : from, to: from === null ? null : to, view: params.get("view") === "engine" ? "engine" : "results", limit: PAGE};
  const same = run && ["query", "range", "from", "to"].every(k => next[k] === state[k]);
  state = {...next, limit: same ? state.limit : PAGE};
  if (same) showView();
  else load();
}

function submit() {
  go({query: editor.value.trim()});
}

// ---- Running a search ----

async function load() {
  const mine = ++serial, {query} = state;
  abort?.abort();
  abort = new AbortController();
  if (editor.value.trim() !== query) editor.set(query);
  $("range").value = state.from === null ? state.range : "custom";
  $("custom").hidden = state.from === null;
  if (state.from !== null) {
    $("from").value = stamp(state.from).replace(" ", "T");
    $("to").value = stamp(state.to).replace(" ", "T");
  }
  showView();
  $("search").classList.add("busy");
  // One range for all requests of this search, so that their numbers agree.
  const now = Date.now() / 1000, units = {m: 60, h: 3600, d: 86400};
  const time = state.from !== null ? {earliest: state.from, latest: state.to}
    : state.range === "0" ? {earliest: 0} : {earliest: now + parseInt(state.range) * units[state.range.at(-1)], latest: now + 1};
  const options = {trace: true, limit: state.limit};
  try {
    const result = await search(query, time, options, abort.signal);
    if (mine !== serial) return;
    editor.fail(undefined);
    const domain = time.earliest ? [time.earliest, time.latest] : null;
    run = {result, query, time, domain, options, limit: state.limit};
    $("error").hidden = !result.warnings.length;
    $("error").textContent = result.warnings.length ? `Some data is missing. ${result.warnings.join(". ")}` : "";
    const s = result.stats, events = result.type === "events";
    $("status").textContent = `${events ? `${plural(result.rows.length, "event")} shown, found` : `${plural(result.rows.length, "row")} from ${plural(s.events_matched, "event")}`} in ${ms(s.elapsed_ms)}`;
    // An alert compares one number per row; events are counted for it.
    $("to-alert").hidden = /\|\s*timechart\b/i.test(query) || !query;
    $("to-alert").href = `#/alerts?${new URLSearchParams({q: events ? `${selection(query)} | stats count` : query})}`;
    remember(result);
    showOutput();
    showView();
    if (events) await showHistogram(mine);
  } catch (e) {
    if (mine !== serial || e.name === "AbortError") return;
    run = null;
    editor.fail(e.position);
    $("error").textContent = e.message[0].toUpperCase() + e.message.slice(1);
    $("error").hidden = false;
    $("status").textContent = "";
    $("to-alert").hidden = true;
    $("histogram").hidden = $("fields").hidden = true;
    $("output").replaceChildren();
    $("engine").replaceChildren();
  } finally {
    if (mine === serial) $("search").classList.remove("busy");
  }
}

async function showHistogram(mine) {
  const {query, time, result} = run;
  let domain = run.domain;
  if (!domain) {  // all time: from the oldest data to the newest
    const known = [...result.trace.parts.filter(p => p.blocks).flatMap(p => [p.earliest, p.latest]), ...result.rows.map(r => r[0])];
    domain = known.length ? [Math.min(...known), Math.max(...known) + 1] : null;
  }
  $("histogram").hidden = !domain || !result.rows.length;
  if ($("histogram").hidden) return;
  const size = step(domain[1] - domain[0], 90);
  try {
    const h = await search(`${selection(query)} | timechart span=${span(size)} count`, time, {}, abort.signal);
    if (mine !== serial) return;
    run.histogram = {r: h, domain, size};
    // The search stops once it has the newest events; the histogram counts all of them.
    const total = h.rows.reduce((sum, row) => sum + row[1], 0);
    $("status").textContent = `${plural(total, "event")}${total > result.rows.length ? `, newest ${result.rows.length.toLocaleString("en-US")} shown` : ""}, found in ${ms(result.stats.elapsed_ms)}`;
    drawHistogram();
  } catch (e) {
    if (e.name !== "AbortError" && mine === serial) $("histogram").hidden = true;
  }
}

function drawHistogram() {
  const {r, domain, size} = run.histogram, box = $("histogram");
  box.replaceChildren(histogram(r, {width: box.clientWidth - 28, domain, size, onRange: zoom}));
}

const zoom = (from, to) => go({from: Math.floor(from), to: Math.max(Math.ceil(to), Math.floor(from) + 1)});

// ---- Results ----

function showOutput() {
  const {result} = run, out = $("output"), events = result.type === "events";
  $("fields").hidden = !events || !result.rows.length;
  if (!events) $("histogram").hidden = true;
  if (!result.rows.length) return out.replaceChildren(nothingFound());
  if (events) {
    showFields();
    const more = result.rows.length >= run.limit && result.truncated && run.limit < 10000;
    out.replaceChildren(eventList(), more ? el("button", {type: "button", class: "more", onclick: () => { state.limit = Math.min(10000, state.limit * 5); load(); }},
      `Show ${Math.min(10000, run.limit * 5).toLocaleString("en-US")} events`) : "");
    return;
  }
  const kind = shape(result).kind, parts = [];
  if (kind === "number") {
    parts.push(el("div", {class: "panel numbers"}, el("article", {}, el("p", {class: "hint"}, result.columns[0]), el("strong", {}, fmt(result.rows[0][0])))));
  } else {
    if (kind === "lines") parts.push(el("div", {class: "panel chart"}));
    if (kind === "bars") parts.push(el("div", {class: "panel chart"}, bars(result)));
    parts.push(el("div", {class: "panel"}, table(result)));
  }
  out.replaceChildren(...parts);
  if (kind === "lines") parts[0].append(lines(result, {width: parts[0].clientWidth - 30, height: 280, domain: run.domain, onRange: zoom}));
}

function nothingFound() {
  const acts = [];
  if (state.from !== null || state.range !== "0") acts.push(el("button", {type: "button", class: "primary", onclick: () => go({range: "0", from: null, to: null})}, "Search all time"));
  if (state.query) acts.push(el("button", {type: "button", onclick: () => go({query: ""})}, "Clear the query"));
  const box = el("div", {class: "panel empty"}, el("h2", {}, "No events match"), el("p", {}, "Try a longer time range or fewer conditions."), el("div", {class: "acts"}, ...acts));
  storage().then(s => {
    if (s.events) return;
    box.replaceChildren(el("h2", {}, "There are no events yet"),
      el("p", {}, "Send some to the ingest port, or load generated ones with ./build/loadgen --token YOUR_TOKEN"));
  }).catch(() => {});
  return box;
}

// Splits text into plain pieces and <mark>ed ones.
function highlighted(text, pattern) {
  if (!pattern) return [text];
  return text.split(pattern).map((s, i) => i % 2 ? el("mark", {}, s) : s);
}

function level(raw, fields) {
  const l = (fields.get("level") ?? "").toUpperCase(), status = +fields.get("status");
  if (["ERROR", "FATAL", "CRITICAL"].includes(l) || status >= 500) return "error";
  return ["WARN", "WARNING"].includes(l) || status >= 400 ? "warn" : null;
}

function eventList() {
  const words = wanted(run.query).sort((a, b) => b.length - a.length).map(w => w.replace(/[.*+?^${}()|[\]\\]/g, "\\$&"));
  const pattern = words.length ? new RegExp(`(${words.join("|")})`, "gi") : null;
  const list = el("ol", {class: "log panel"});
  const today = day(Date.now() / 1000);
  let shown = today;
  for (const [time, host, source, sourcetype, raw] of run.result.rows) {
    if (day(time) !== shown) list.append(el("li", {class: "day"}, shown = day(time)));
    const fields = fieldsOf(raw);
    const line = el("button", {type: "button", class: "line", "aria-expanded": "false", onclick: () => {
      const open = line.getAttribute("aria-expanded") === "true";
      line.setAttribute("aria-expanded", String(!open));
      if (open) line.nextSibling.remove();
      else line.after(details(new Map([["host", host], ["source", source], ["sourcetype", sourcetype], ...fields])));
    }}, el("time", {datetime: new Date(time * 1000).toISOString()}, precise(time)), el("span", {class: "host"}, host), el("span", {class: "raw"}, ...highlighted(raw, pattern)));
    list.append(el("li", {class: level(raw, fields)}, line));
  }
  return list;
}

function details(fields) {
  return el("dl", {class: "about"}, ...[...fields].flatMap(([k, v]) => [el("dt", {}, k), el("dd", {}, v), el("dd", {class: "acts"},
    el("button", {type: "button", class: "link", "aria-label": `Only events with ${k} ${v}`, onclick: () => go({query: narrow(state.query, k, v)})}, "Only this"),
    el("button", {type: "button", class: "link", "aria-label": `Without events with ${k} ${v}`, onclick: () => go({query: narrow(state.query, k, v, true)})}, "Exclude"))]));
}

// ---- Fields ----

function remember(result) {
  if (result.type !== "events") return;
  for (const [, host, source, sourcetype, raw] of result.rows.slice(0, 500)) {
    for (const [k, v] of [["host", host], ["source", source], ["sourcetype", sourcetype], ...fieldsOf(raw)]) {
      if (!known.has(k)) known.set(k, new Set());
      if (known.get(k).size < 50 && v.length < 80) known.get(k).add(v);
    }
  }
}

function showFields() {
  const seen = new Map();
  for (const [, host, source, sourcetype, raw] of run.result.rows) {
    for (const [k, v] of [["host", host], ["sourcetype", sourcetype], ["source", source], ...fieldsOf(raw)]) {
      if (!seen.has(k)) seen.set(k, []);
      seen.get(k).push(v);
    }
  }
  const first = ["host", "sourcetype", "source"];
  const names = [...first, ...[...seen.keys()].filter(k => !first.includes(k)).sort((a, b) => seen.get(b).length - seen.get(a).length || a.localeCompare(b))].slice(0, 40);
  $("field-list").replaceChildren(...names.map(name => {
    const values = seen.get(name), distinct = new Set(values).size, numeric = values.every(v => v !== "" && !isNaN(v));
    const head = el("button", {type: "button", "aria-expanded": "false", onclick: async () => {
      const open = head.getAttribute("aria-expanded") === "true";
      head.setAttribute("aria-expanded", String(!open));
      if (open) return head.nextSibling.remove();
      const body = el("div", {class: "body"}, "Counting ...");
      head.after(body);
      await fieldBody(body, name, numeric && distinct > 12);
    }}, name, el("small", {}, distinct >= run.limit ? `${distinct}+` : distinct));
    return el("div", {class: "field"}, head);
  }));
}

// Exact numbers for one field over all matching events, not only the listed ones.
async function fieldBody(body, name, measure) {
  const {query, time, domain} = run, from = selection(query), f = word(name);
  const chart = by => el("button", {type: "button", class: "link", onclick: () => {
    const size = domain ? step(domain[1] - domain[0], 90) : 3600;
    go({query: `${from} | timechart span=${span(size)} ${by}`.trim()});
  }}, "Chart over time");
  try {
    if (measure) {
      const r = await search(`${from} | stats min(${f}) p50(${f}) p95(${f}) max(${f})`, time);
      const labels = ["Smallest", "Median", "95th percentile", "Largest"];
      body.replaceChildren(el("div", {class: "bars"}, ...labels.map((l, i) => el("div", {}, el("span", {}, l), el("b", {}, fmt(r.rows[0]?.[i] ?? null))))), chart(`p50(${f}) p95(${f})`));
    } else {
      const r = await search(`${from} | stats count by ${f} | sort -count | head 8`, time);
      const items = r.rows.filter(x => x[0] !== null).map(x => [String(x[0]), x[1]]);
      body.replaceChildren(barList(items, v => go({query: narrow(state.query, name, v)})), chart(`count by ${f}`));
    }
  } catch (e) {
    body.textContent = /budget|memory|rows/i.test(e.message) ? "Too many different values to count." : e.message;
  }
}

// ---- Views ----

function showView() {
  for (const b of document.querySelectorAll("[data-view]")) {
    const on = b.dataset.view === state.view;
    b.setAttribute("aria-selected", String(on));
    b.tabIndex = on ? 0 : -1;
    $(b.dataset.view).hidden = !on;
  }
  if (state.view !== "engine" || !run) return;
  if (run.engine) return redrawEngine();
  run.engine = true;
  const mine = run;
  redrawEngine = showEngine($("engine"), {...run, names: []});
  if (run.result.trace.parts.some(p => p.node > 0)) {
    storage().then(s => { if (run === mine) redrawEngine = showEngine($("engine"), {...run, names: s.names}); }).catch(() => {});
  }
}

export function redraw() {
  if (!run || $("search").hidden) return;
  if (state.view === "engine") redrawEngine?.();
  else {
    if (run.histogram && !$("histogram").hidden) drawHistogram();
    if (shape(run.result).kind === "lines") showOutput();
  }
}

export function setup() {
  $("form").addEventListener("submit", e => { e.preventDefault(); submit(); });
  $("range").addEventListener("change", e => {
    if (e.target.value !== "custom") return go({query: editor.value.trim(), range: e.target.value, from: null, to: null});
    const d = run?.domain ?? [Date.now() / 1000 - 3600, Date.now() / 1000];
    $("from").value = stamp(d[0]).replace(" ", "T");
    $("to").value = stamp(d[1]).replace(" ", "T");
    $("custom").hidden = false;
    $("from").focus();
  });
  $("apply").addEventListener("click", () => {
    const from = new Date($("from").value) / 1000, to = new Date($("to").value) / 1000;
    if (from < to) return go({query: editor.value.trim(), from, to});
    $("error").textContent = "The end of the range must be later than its start.";
    $("error").hidden = false;
  });
  const views = [...document.querySelectorAll("[data-view]")];
  for (const b of views) {
    b.addEventListener("click", () => {
      state.view = b.dataset.view;
      history.replaceState(null, "", address(state));
      showView();
      redraw();
    });
    b.addEventListener("keydown", e => {
      if (e.key !== "ArrowLeft" && e.key !== "ArrowRight") return;
      const other = views.find(v => v !== b);
      other.focus();
      other.click();
    });
  }
  $("examples").append(...Object.entries(EXAMPLES).map(([name, query]) =>
    el("button", {type: "button", class: "link", title: query, onclick: () => go({query})}, name)));
  document.addEventListener("keydown", e => {
    if (e.key === "/" && !$("search").hidden && !e.target.closest("input, textarea, select, dialog")) { e.preventDefault(); editor.focus(); }
  });
  const narrowPage = matchMedia("(max-width: 860px)"), fold = () => { $("fields").open = !narrowPage.matches; };
  narrowPage.addEventListener("change", fold);
  fold();
}
