// Text-level understanding of queries: coloring, suggestions, adding filters.
// The server's parser decides what is valid; this only has to be helpful.

const COMMANDS = {
  where: "keep rows that match a comparison",
  stats: "count and aggregate, by groups",
  timechart: "aggregate per time step",
  sort: "order rows, -field for descending",
  head: "keep the first rows",
  anomalies: "mark values far from the recent median",
};
const FUNCTIONS = {
  count: "number of events", "sum(": "sum of a field", "avg(": "average", "min(": "smallest value",
  "max(": "largest value", "p50(": "median", "p95(": "95th percentile", "p99(": "99th percentile",
};

// [{type, start, end}] covering everything but white space.
// Types: pipe command op string keyword field word.
export function tokenize(text) {
  const out = [];
  const re = /\s+|\||[(),]|[<>!]=?|=|"(?:[^"\\]|\\.)*"?|[^\s|(),=<>!"]+/g;
  let afterPipe = false;
  for (let m; (m = re.exec(text));) {
    const s = m[0], start = m.index, end = re.lastIndex;
    if (/^\s/.test(s)) continue;
    let type = "word";
    if (s === "|") type = "pipe";
    else if (/^[(),=<>!]/.test(s)) type = "op";
    else if (s[0] === '"') type = "string";
    else if (afterPipe) type = "command";
    else if (s === "AND" || s === "OR" || s === "NOT" || s.toLowerCase() === "by" || s.toLowerCase() === "as") type = "keyword";
    if (type === "op" && /^[=<>!]/.test(s) && out.length && ["word", "string"].includes(out.at(-1).type)) out.at(-1).type = "field";
    out.push({type, start, end});
    afterPipe = type === "pipe";
  }
  return out;
}

// "a | b | c" as ["a", "b", "c"], ignoring pipes inside quotes.
export function stages(text) {
  const cuts = tokenize(text).filter(t => t.type === "pipe").map(t => t.start);
  return [0, ...cuts.map(c => c + 1)].map((from, i) => text.slice(from, cuts[i] ?? text.length).trim());
}

const commandOf = stage => stage.split(/\s/, 1)[0].toLowerCase();

// The part of a query that selects events: the filter and leading "where" commands.
export function selection(text) {
  const [filter, ...rest] = stages(text);
  const until = rest.findIndex(s => commandOf(s) !== "where");
  return [filter, ...(until < 0 ? rest : rest.slice(0, until))].join(" | ");
}

const quoted = s => `"${s.replace(/["\\]/g, "\\$&")}"`;
export const word = s => /^[^\s|(),=<>!"*]+$/.test(s) && !/^(AND|OR|NOT)$/.test(s) ? s : quoted(s);

// Adds a condition to the filter in front of the first pipe.
export function narrow(text, field, value, exclude = false) {
  const pipe = tokenize(text).find(t => t.type === "pipe");
  let filter = (pipe ? text.slice(0, pipe.start) : text).trim();
  const rest = pipe ? " " + text.slice(pipe.start) : "";
  const condition = `${word(field)}${exclude ? "!=" : "="}${word(String(value))}`;
  if (tokenize(filter).some(t => filter.slice(t.start, t.end) === "OR")) filter = `(${filter})`;
  if (filter === "*") filter = "";
  return `${filter} ${condition}`.trim() + rest;
}

// Words worth highlighting in the found events.
export function wanted(text) {
  const [filter] = stages(text);
  const tokens = tokenize(filter), out = [];
  tokens.forEach((t, i) => {
    const before = tokens[i - 1], s = filter.slice(t.start, t.end);
    if (!["word", "string"].includes(t.type)) return;
    if (before && filter.slice(before.start, before.end) === "NOT") return;
    if (before?.type === "op" && /^[<>!]/.test(filter[before.start])) return;
    const plain = t.type === "string" ? s.replace(/^"|"$/g, "").replace(/\\(.)/g, "$1") : s.replace(/\*$/, "");
    if (plain) out.push(plain);
  });
  return out;
}

// Suggestions for the word at the caret: {from, items: [{text, hint}]}.
// fields: Map of field name to its known values.
export function suggest(text, caret, fields) {
  const before = text.slice(0, caret);
  if ((before.match(/(?<!\\)"/g) ?? []).length % 2) return null;  // inside quotes
  const prefix = /[^\s|(),=<>!"]*$/.exec(before)[0];
  const from = caret - prefix.length;
  const left = before.slice(0, from).trimEnd();
  const all = stages(left), stage = all.at(-1), command = all.length > 1 ? commandOf(stage) : "";
  const names = () => [...fields.keys()].map(f => ({text: word(f), hint: "field"}));
  const table = (t, tail = "") => Object.entries(t).map(([k, hint]) => ({text: k + tail, hint}));

  let items, eager = false;
  const compared = /([^\s|(),=<>!"]+)=$/.exec(left);
  if (left.endsWith("|")) {
    items = table(COMMANDS, " ");
    eager = true;
  } else if (compared && (all.length === 1 || command === "where")) {
    items = [...(fields.get(compared[1]) ?? [])].slice(0, 30).map(v => ({text: word(v), hint: "seen in these events"}));
    eager = true;
  } else if (command === "stats" || command === "timechart") {
    if (/\($/.test(left) || /\bby\b[^|]*$/i.test(stage)) {
      items = names();
      eager = true;
    } else {
      items = [...table(FUNCTIONS), {text: "by ", hint: "group by a field"}];
      if (command === "timechart") items.push({text: "span=", hint: "time step, such as 30s or 5m"});
    }
  } else if (command === "sort") {
    items = names();
  } else if (command === "anomalies") {
    items = [{text: "window=", hint: "rows to compare with"}, {text: "threshold=", hint: "how far is unusual"}, {text: "field=", hint: "column to judge"}];
  } else if (command === "head") {
    return null;
  } else {
    items = names().map(i => ({...i, text: i.text + "="}));
  }
  if (!prefix && !eager) return null;
  const p = prefix.toLowerCase();
  items = items.filter(i => i.text.toLowerCase().startsWith(p) && i.text.trim() !== prefix).slice(0, 12);
  return items.length ? {from, items} : null;
}

// Fields of an event, for the sidebar. The server extracts the same way, but exactly.
export function fieldsOf(raw) {
  const out = new Map();
  if (raw[0] === "{") {
    try {
      const walk = (o, path) => {
        for (const [k, v] of Object.entries(o)) {
          if (v && typeof v === "object" && !Array.isArray(v)) walk(v, `${path}${k}.`);
          else if (v !== null && typeof v !== "object") out.set(path + k, String(v));
        }
      };
      walk(JSON.parse(raw), "");
      return out;
    } catch { /* not JSON after all */ }
  }
  for (const m of raw.matchAll(/([A-Za-z_][\w.-]*)=(?:"((?:[^"\\]|\\.)*)"|([^\s,;"]+))/g)) {
    if (!out.has(m[1])) out.set(m[1], m[2] ?? m[3]);
  }
  return out;
}

const STEPS = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 10800, 21600, 43200, 86400, 604800, 2592000];
// A round time step in seconds that gives at most `count` steps.
export const step = (seconds, count) => STEPS.find(s => seconds / s <= count) ?? Math.ceil(seconds / count / 86400) * 86400;
export const span = s => s % 86400 === 0 ? `${s / 86400}d` : s % 3600 === 0 ? `${s / 3600}h` : s % 60 === 0 ? `${s / 60}m` : `${s}s`;
