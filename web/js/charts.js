// Charts for search results: time series, histogram, bars, single numbers.
import {clock, compact, day, el, fmt, stamp} from "./dom.js";

const MAX_SERIES = 8;

// A series keeps its color when another query shows fewer or more of them.
const slots = new Map();
function assignColors(family, names) {
  let s = slots.get(family) ?? new Map();
  if (new Set([...s.keys(), ...names]).size > MAX_SERIES) s = new Map();
  for (const n of names) if (!s.has(n)) s.set(n, s.size + 1);
  slots.set(family, s);
  return n => `var(--s${s.get(n)})`;
}

const isText = (rows, i) => rows.some(r => typeof r[i] === "string");
const isNumber = (rows, i) => !isText(rows, i) && rows.some(r => typeof r[i] === "number");

// How a result is best shown: {kind: "number" | "lines" | "bars" | "table", value, group}.
export function shape(r) {
  if (r.type !== "table" || !r.rows.length) return {kind: "table"};
  const columns = r.columns.map((_, i) => i), time = r.columns.indexOf("_time");
  const value = columns.find(i => i !== time && isNumber(r.rows, i));
  const groups = columns.filter(i => i !== time && isText(r.rows, i));
  if (value === undefined) return {kind: "table"};
  if (r.rows.length === 1 && r.columns.length === 1) return {kind: "number", value};
  if (time >= 0 && groups.length <= 1 && new Set(r.rows.map(x => x[time])).size > 1) return {kind: "lines", time, value, group: groups[0]};
  if (time < 0 && groups.length === 1 && r.rows.length <= 40) return {kind: "bars", value, group: groups[0]};
  return {kind: "table"};
}

function ticks(low, high, count) {
  const raw = (high - low || 1) / count, p = 10 ** Math.floor(Math.log10(raw));
  const size = [1, 2, 5, 10].map(m => m * p).find(s => s >= raw * 0.999);
  const from = Math.floor(low / size) * size, to = Math.ceil(high / size) * size || size;
  const out = [];
  for (let i = 0; from + i * size <= to + size / 2; i++) out.push(from + i * size);
  return out;
}

// Round local times inside [from, to], at most `most` of them.
const STEPS = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 10800, 21600, 43200, 86400];
export function timeTicks(from, to, most) {
  const size = STEPS.find(s => (to - from) / s <= most) ?? Math.ceil((to - from) / most / 86400) * 86400;
  const shift = new Date(from * 1000).getTimezoneOffset() * 60, out = [];
  for (let t = Math.ceil((from - shift) / size) * size + shift; t <= to; t += size) out.push(t);
  return {size, times: out};
}

// Axes, crosshair, tooltip and range selection shared by both time charts.
//   times: positions the crosshair can stop at; domain: [from, to] in seconds
//   tip(i): tooltip content for times[i]; onRange(from, to): makes the chart selectable
function timePlot({width, height, domain, low, high, times, tip, onRange, label}) {
  const L = 48, R = 8, T = 8, B = 24, W = Math.max(width, 240);
  const ys = ticks(low, high, height < 140 ? 2 : 4), y0 = ys[0], y1 = ys.at(-1);
  const [t0, t1] = domain;
  const x = t => L + (t - t0) / (t1 - t0) * (W - L - R);
  const y = v => T + (y1 - v) / (y1 - y0) * (height - T - B);
  const svg = el("svg", {viewBox: `0 0 ${W} ${height}`, height, role: "img", tabindex: 0, "aria-label": label});
  for (const v of ys) {
    svg.append(el("line", {x1: L, x2: W - R, y1: y(v), y2: y(v), stroke: "var(--rule)"}),
               el("text", {x: L - 8, y: y(v) + 4, "text-anchor": "end"}, compact(v)));
  }
  const long = t1 - t0 > 86400 * 1.5, axis = timeTicks(t0, t1, Math.max(2, Math.floor(W / (long ? 130 : 90))));
  for (const t of axis.times) {
    const text = axis.size >= 86400 ? day(t).slice(5) : axis.size < 60 ? clock(t) : `${long ? `${day(t).slice(5)} ` : ""}${clock(t).slice(0, 5)}`;
    const half = text.length * 3.6;
    svg.append(el("line", {x1: x(t), x2: x(t), y1: height - B, y2: height - B + 4, stroke: "var(--ink2)"}),
               el("text", {x: Math.max(half, Math.min(W - half, x(t))), y: height - 6, "text-anchor": "middle"}, text));
  }
  const marks = el("g"), cross = el("line", {y1: T, y2: height - B, stroke: "var(--ink2)", visibility: "hidden"});
  const chosen = el("rect", {y: T, height: height - T - B, fill: "var(--pen)", "fill-opacity": 0.18, visibility: "hidden"});
  svg.append(marks, chosen, cross);
  const box = el("div", {class: "tip", hidden: true});
  const root = el("div", {class: onRange ? "plot brushable" : "plot"}, svg, box);

  let at = times.length - 1, start = null;
  const show = i => {
    if (!times.length) return;
    at = Math.max(0, Math.min(times.length - 1, i));
    const px = x(times[at]);
    cross.setAttribute("x1", px);
    cross.setAttribute("x2", px);
    cross.setAttribute("visibility", "visible");
    box.replaceChildren(...tip(at));
    box.hidden = false;
    const left = px / W * root.clientWidth;
    box.style.top = "6px";
    box.style.left = `${left + 12 + box.offsetWidth > root.clientWidth ? Math.max(0, left - 12 - box.offsetWidth) : left + 12}px`;
  };
  const hide = () => { box.hidden = true; cross.setAttribute("visibility", "hidden"); };
  const timeAt = e => {
    const r = svg.getBoundingClientRect(), px = (e.clientX - r.left) / r.width * W;
    return Math.max(t0, Math.min(t1, t0 + (px - L) / (W - L - R) * (t1 - t0)));
  };
  const nearest = t => {
    let best = 0;
    times.forEach((v, i) => { if (Math.abs(v - t) < Math.abs(times[best] - t)) best = i; });
    return best;
  };
  svg.addEventListener("pointermove", e => {
    const t = timeAt(e);
    show(nearest(t));
    if (start !== null) {
      chosen.setAttribute("x", x(Math.min(start, t)));
      chosen.setAttribute("width", Math.abs(x(t) - x(start)));
      chosen.setAttribute("visibility", "visible");
    }
  });
  svg.addEventListener("pointerleave", () => { if (start === null) hide(); });
  svg.addEventListener("focus", () => { if (svg.matches(":focus-visible")) show(at); });
  svg.addEventListener("blur", hide);
  svg.addEventListener("keydown", e => {
    if (e.key !== "ArrowLeft" && e.key !== "ArrowRight") return;
    e.preventDefault();
    show(at + (e.key === "ArrowLeft" ? -1 : 1));
  });
  if (onRange) {
    svg.addEventListener("pointerdown", e => {
      if (e.button !== 0) return;
      start = timeAt(e);
      svg.setPointerCapture(e.pointerId);
    });
    svg.addEventListener("pointerup", e => {
      const a = start, b = timeAt(e);
      start = null;
      chosen.setAttribute("visibility", "hidden");
      if (a !== null && Math.abs(x(a) - x(b)) > 6) onRange(Math.min(a, b), Math.max(a, b));
    });
    svg.addEventListener("pointercancel", () => { start = null; chosen.setAttribute("visibility", "hidden"); });
  }
  return {root, marks, x, y, y0};
}

// Events per time step. `size` is the step in seconds.
export function histogram(r, {width, domain, size, onRange}) {
  const rows = r.rows.filter(row => row[1] > 0);
  const p = timePlot({
    width, height: 118, domain, low: 0, high: Math.max(1, ...rows.map(row => row[1])), onRange,
    times: rows.map(row => row[0] + size / 2),
    label: "Number of events over time. Drag to choose a time range.",
    tip: i => [el("div", {}, `${stamp(rows[i][0])} to ${clock(rows[i][0] + size)}`), el("div", {}, el("b", {}, fmt(rows[i][1])), " events")],
  });
  for (const [t, n] of rows) {
    const from = Math.max(p.x(t), p.x(domain[0])), to = Math.min(p.x(t + size), p.x(domain[1]));
    if (to <= from) continue;
    p.marks.append(el("rect", {x: from + 0.5, y: p.y(n), width: Math.max(to - from - 1, 1), height: Math.max(p.y(0) - p.y(n), 1), fill: "var(--s1)"}));
  }
  return p.root;
}

// options: width, height, domain (default: extent of the data), onRange
export function lines(r, options) {
  const {time, value, group} = shape(r), root = el("div");
  const family = group === undefined ? r.columns[value] : r.columns[group];
  const all = new Map();
  for (const row of r.rows) {
    const name = group === undefined ? r.columns[value] : row[group] === null ? "(none)" : String(row[group]);
    if (!all.has(name)) all.set(name, new Map());
    all.get(name).set(row[time], row);
  }
  const peak = n => Math.max(...[...all.get(n).values()].map(row => row[value] ?? -Infinity));
  // With too many series the largest are drawn.
  const names = [...all.keys()].sort((a, b) => peak(b) - peak(a)).slice(0, MAX_SERIES).sort();
  const color = assignColors(family, names);
  const times = [...new Set(r.rows.map(row => row[time]))].sort((a, b) => a - b);
  const interval = Math.min(...times.slice(1).map((t, i) => t - times[i]));
  const expected = r.columns.indexOf("expected"), odd = r.columns.indexOf("anomaly");
  // The first point can start a little before the selected range.
  const domain = options.domain ? [Math.min(options.domain[0], times[0]), options.domain[1]] : [times[0], times.at(-1)];
  let only = null;

  const draw = () => {
    const shown = only ? [only] : names;
    const numbers = shown.flatMap(n => [...all.get(n).values()].flatMap(row => [row[value], only && expected >= 0 ? row[expected] : null])).filter(v => typeof v === "number");
    const p = timePlot({
      ...options, domain, times, low: Math.min(0, ...numbers), high: Math.max(0, ...numbers),
      label: `${r.columns[value]} over time`,
      tip: i => [el("div", {}, stamp(times[i])), ...shown.map(n => {
        const row = all.get(n).get(times[i]), strange = odd >= 0 && row?.[odd] === 1;
        return el("div", {}, el("i", {class: "key", style: {background: color(n)}}), el("b", {}, row?.[value] == null ? "none" : fmt(row[value])), ` ${n}`,
          strange && el("span", {class: "odd"}, ` unusual, expected ${fmt(row[expected])}`));
      })],
    });
    const path = (points, attrs) => {
      let d = "", run = [];
      const flush = () => {
        if (run.length === 1) p.marks.append(el("circle", {cx: p.x(run[0][0]), cy: p.y(run[0][1]), r: 3, fill: attrs.stroke}));
        else d += run.map(([t, v], i) => `${i ? "L" : "M"}${p.x(t).toFixed(1)} ${p.y(v).toFixed(1)}`).join("");
        run = [];
      };
      for (const [t, v] of points) {
        // Rows in between were filtered out: leave a gap.
        if (v === null || (run.length && t - run.at(-1)[0] > interval * 1.5)) flush();
        if (v !== null) run.push([t, v]);
      }
      flush();
      p.marks.append(el("path", {d, fill: "none", "stroke-width": 2, "stroke-linejoin": "round", ...attrs}));
    };
    const points = (n, i) => times.filter(t => all.get(n).has(t)).map(t => [t, all.get(n).get(t)[i]]);
    if (only && expected >= 0) path(points(only, expected), {stroke: "var(--ink2)", "stroke-dasharray": "5 4"});
    for (const n of shown) path(points(n, value), {stroke: color(n)});
    if (odd >= 0) {
      for (const n of shown) for (const row of all.get(n).values()) {
        if (row[odd] === 1) p.marks.append(el("circle", {cx: p.x(row[time]), cy: p.y(row[value]), r: 5, fill: "var(--panel)", stroke: "var(--bad)", "stroke-width": 2.5}));
      }
    }
    const legend = el("div", {class: "legend"});
    if (names.length > 1) {
      for (const n of names) {
        legend.append(el("button", {type: "button", "aria-pressed": String(!only || only === n), title: only === n ? "Show all" : `Show only ${n}`,
          onclick: () => { only = only === n ? null : n; draw(); [...root.querySelectorAll(".legend button")].find(b => b.textContent === n)?.focus(); }},
          el("i", {class: "key", style: {background: color(n)}}), n));
      }
    }
    if (odd >= 0) legend.append(el("span", {}, "Red circles: unusual values", only || names.length < 2 ? ". Dashed: expected" : ""));
    if (all.size > names.length) legend.append(el("span", {}, `${all.size - names.length} smaller series are only in the table`));
    root.replaceChildren(...(legend.childNodes.length ? [legend] : []), p.root);
  };
  if (names.length === 1) only = names[0];
  draw();
  return root;
}

// items: [[label, number]]; onPick(label) makes them clickable
export function barList(items, onPick) {
  const top = Math.max(...items.map(([, v]) => v), 0) || 1;
  return el("div", {class: "bars"}, ...items.map(([label, v]) =>
    el(onPick ? "button" : "div", onPick ? {type: "button", onclick: () => onPick(label)} : {},
      el("span", {}, label), el("b", {}, fmt(v)), el("i", {style: {width: `${Math.max(v, 0) / top * 100}%`}}))));
}

export function bars(r, limit = 40) {
  const {value, group} = shape(r);
  return barList(r.rows.slice(0, limit).map(row => [row[group] === null ? "(none)" : String(row[group]), row[value] ?? 0]));
}

export function table(r, limit = 1000) {
  const numeric = r.columns.map((_, i) => isNumber(r.rows, i)), odd = r.columns.indexOf("anomaly");
  const body = el("tbody");
  let order = null, down = false;
  const fill = () => {
    const rows = order === null ? r.rows : [...r.rows].sort((a, b) => {
      const x = a[order], y = b[order];
      if (x === null || y === null) return (x === null) - (y === null);
      return (typeof x === "number" && typeof y === "number" ? x - y : String(x).localeCompare(String(y))) * (down ? -1 : 1);
    });
    body.replaceChildren(...rows.slice(0, limit).map(row => el("tr", {class: row[odd] === 1 && "odd-one"}, ...row.map((v, i) =>
      el("td", {class: numeric[i] && r.columns[i] !== "_time" && "num"}, r.columns[i] === "_time" && typeof v === "number" ? stamp(v) : fmt(v))))));
  };
  const heads = r.columns.map((c, i) => el("th", {class: numeric[i] && c !== "_time" && "num", scope: "col"},
    el("button", {type: "button", title: `Sort by ${c}`, onclick: () => {
      down = order === i ? !down : numeric[i];
      order = i;
      heads.forEach((h, k) => k === i ? h.setAttribute("aria-sort", down ? "descending" : "ascending") : h.removeAttribute("aria-sort"));
      fill();
    }}, c)));
  fill();
  return el("div", {class: "scroll"}, el("table", {}, el("thead", {}, el("tr", {}, ...heads)), body));
}
