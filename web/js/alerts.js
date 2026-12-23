// The alerts page. The server runs the queries; this page shows and edits them.
import {alerts as api} from "./api.js";
import {$, clock, day, duration, el, fmt, stamp} from "./dom.js";
import {windowAddress} from "./search.js";

const REFRESH_MS = 5000;
const WINDOWS = [60, 300, 900, 3600, 21600, 86400], STEPS = [10, 30, 60, 300, 900, 3600];
let open = false, timer = 0, editing = null, latest = null, unavailable = false;

const when = t => day(t) === day(Date.now() / 1000) ? clock(t) : stamp(t);
const per = s => duration(s).replace(/^1 /, "");  // "every minute"
const limit = a => `${a.condition === "above" ? "more than" : "less than"} ${fmt(a.threshold)}`;

function state(a) {
  if (a.error) return ["unknown", "Unknown"];
  if (!a.checked) return ["unknown", "Waiting"];
  return a.state === "firing" ? ["firing", "Firing"] : ["ok", "OK"];
}

// The value on a line with the limit, so that "nearly" can be seen.
function gauge(a) {
  const end = Math.max(a.value, a.threshold, 0) * 1.25 || 1, at = v => `${Math.min(100, Math.max(0, v / end * 100))}%`;
  return el("div", {class: "gauge", "aria-hidden": "true"},
    el("i", {style: {width: at(a.value)}}), el("b", {style: {left: at(a.threshold)}}));
}

function row(a) {
  const [kind, word] = state(a);
  return el("li", {class: kind},
    el("div", {class: "verdict"}, el("strong", {}, word), el("small", {}, kind === "unknown" && !a.checked ? "Not checked yet" : `since ${when(a.since)}`)),
    el("div", {class: "rule"},
      el("h2", {}, a.name),
      el("p", {}, `When there is ${limit(a)} in the last ${per(a.window_s)}. Checked every ${per(a.every_s)}.`),
      el("code", {}, a.query),
      a.error && el("p", {class: "error"}, `The last check gave no answer: ${a.error}`),
      !a.error && a.state === "firing" && a.detail && el("p", {class: "detail"}, a.detail)),
    el("div", {class: "value"}, el("strong", {}, a.value === null ? "–" : fmt(a.value)),
      a.value !== null && a.threshold >= 0 && gauge(a), el("small", {}, a.checked ? `at ${when(a.checked)}` : "")),
    el("div", {class: "acts"},
      a.checked > 0 && el("a", {class: "link", href: windowAddress(a.query, a.checked - a.window_s, a.checked), "aria-label": `Open ${a.name} in search`}, "Open"),
      el("button", {type: "button", class: "link", "aria-label": `Edit ${a.name}`, onclick: () => edit(a)}, "Edit")));
}

const DELIVERY = {pending: "Webhook not reached yet", failed: "Webhook never answered", sent: "Webhook told", none: ""};

function draw() {
  const {alerts, history} = latest;
  // A redraw would take the focus away from a link or button of the list.
  if (!$("alert-list").contains(document.activeElement)) {
    const order = a => a.state === "firing" ? 0 : a.error ? 1 : 2;
    $("alert-list").replaceChildren(...[...alerts].sort((a, b) => order(a) - order(b) || a.id - b.id).map(row));
  }
  $("alert-list").hidden = !alerts.length;
  $("alert-empty").hidden = alerts.length > 0;
  $("alert-history").hidden = !history.length;
  $("alert-changes").replaceChildren(...[...history].reverse().map(c => el("li", {class: c.state},
    el("time", {}, when(c.time)), el("span", {}, c.text), el("small", {}, DELIVERY[c.webhook]))));
  $("alert-note").textContent = latest.webhook ? "Changes are also sent to the webhook given when the server was started."
    : "Changes are shown here. To send them to another program, start the server with --webhook.";
}

function accept(answer) {
  latest = answer;
  unavailable = false;
  const n = answer.alerts.filter(a => a.state === "firing").length;
  $("firing").textContent = n || "";
  $("firing").hidden = !n;
  $("firing").setAttribute("aria-label", `${n} firing`);
  $("alert-status").textContent = `Updated ${clock(Date.now() / 1000)}`;
  if (open) draw();
}

export async function refresh() {
  clearTimeout(timer);
  if (!document.hidden && !unavailable) {
    try {
      accept(await api.list());
    } catch (e) {
      $("alert-status").textContent = e.message;
      if (e.code === "not_found") {
        unavailable = true;
        $("alert-status").textContent = "This coordinator keeps no alerts. Start it with --alerts FILE.";
        $("add-alert").disabled = true;
      }
    }
  }
  timer = setTimeout(refresh, REFRESH_MS);
}

// Presets, plus the present value if it was set through the API.
function choices(select, values, value) {
  const all = values.includes(value) ? values : [...values, value].sort((a, b) => a - b);
  select.replaceChildren(...all.map(v => el("option", {value: v}, duration(v))));
  select.value = value;
}

function edit(a, query = "status>=500 | stats count by host") {
  editing = a;
  $("alert-heading").textContent = a ? "Edit alert" : "Add alert";
  $("alert-name").value = a?.name ?? "";
  $("alert-query").value = a?.query ?? query;
  $("alert-condition").value = a?.condition ?? "above";
  $("alert-threshold").value = a?.threshold ?? 100;
  choices($("alert-window"), WINDOWS, a?.window_s ?? 300);
  choices($("alert-every"), STEPS, a?.every_s ?? 60);
  $("alert-remove").hidden = !a;
  $("alert-error").hidden = true;
  $("alert-dialog").showModal();
}

async function send(request) {
  try {
    accept(await request);
    $("alert-dialog").close();
    draw();
  } catch (e) {
    $("alert-error").textContent = e.message[0].toUpperCase() + e.message.slice(1);
    $("alert-error").hidden = false;
  }
}

function saveAlert() {
  const window_s = +$("alert-window").value, every_s = +$("alert-every").value;
  const complain = text => { $("alert-error").textContent = text; $("alert-error").hidden = false; };
  if (!$("alert-name").value.trim()) return complain("Give the alert a name.");
  if ($("alert-threshold").value === "") return complain("Give the number to compare with.");
  if (every_s > window_s) return complain("Check at least once per period, or events in between would be missed.");
  const rule = {name: $("alert-name").value.trim(), query: $("alert-query").value.trim(), condition: $("alert-condition").value,
                threshold: +$("alert-threshold").value, window_s, every_s};
  send(editing ? api.change(editing.id, rule) : api.add(rule));
}

export function openAlerts(params) {
  open = true;
  if (latest) draw();
  if (params.has("q")) {
    history.replaceState(null, "", "#/alerts");  // a reload should not open the dialog again
    edit(null, params.get("q"));
  }
}
export const closeAlerts = () => { open = false; };

export function setup() {
  $("add-alert").addEventListener("click", () => edit(null));
  $("alert-first").addEventListener("click", () => edit(null));
  $("alert-save").addEventListener("click", e => { e.preventDefault(); saveAlert(); });
  $("alert-cancel").addEventListener("click", () => $("alert-dialog").close());
  $("alert-remove").addEventListener("click", () => send(api.remove(editing.id)));
  document.addEventListener("visibilitychange", () => { if (!document.hidden) refresh(); });
}
