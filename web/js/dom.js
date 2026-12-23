// Small helpers. Text from logs enters the page only as text nodes, never as HTML.
const SVG = "http://www.w3.org/2000/svg";
const SVG_TAGS = new Set(["svg", "g", "path", "line", "text", "circle", "rect"]);

export const $ = id => document.getElementById(id);

// el("div", {class: "x", style: {width: "3px"}, onclick: f}, child, "text")
export function el(tag, attrs = {}, ...children) {
  const e = SVG_TAGS.has(tag) ? document.createElementNS(SVG, tag) : document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (v === undefined || v === null || v === false) continue;
    if (k.startsWith("on")) e.addEventListener(k.slice(2), v);
    else if (k === "style") for (const [p, x] of Object.entries(v)) e.style.setProperty(p, x);
    else e.setAttribute(k, v === true ? "" : v);
  }
  e.append(...children.filter(c => c !== null && c !== undefined && c !== false));
  return e;
}

export const fmt = v => v === null || v === undefined ? "" : typeof v === "number"
  ? v.toLocaleString("en-US", {maximumFractionDigits: Math.abs(v) < 10 ? 2 : Math.abs(v) < 1000 ? 1 : 0}) : v;
export const compact = v => typeof v !== "number" ? fmt(v) : v.toLocaleString("en-US", {notation: "compact", maximumFractionDigits: 1});
export const plural = (n, word) => `${n.toLocaleString("en-US")} ${word}${n === 1 ? "" : "s"}`;
export const ms = v => `${v < 10 ? v.toFixed(2) : v < 100 ? v.toFixed(1) : Math.round(v).toLocaleString("en-US")} ms`;
export const bytes = v => v < 1e6 ? `${Math.round(v / 1e3)} kB` : v < 1e9 ? `${(v / 1e6).toFixed(0)} MB` : `${(v / 1e9).toFixed(1)} GB`;

export const duration = s => s % 86400 === 0 ? plural(s / 86400, "day") : s % 3600 === 0 ? plural(s / 3600, "hour")
  : s % 60 === 0 ? plural(s / 60, "minute") : plural(s, "second");

// sv-SE writes dates as 2026-12-23.
export const day = t => new Date(t * 1000).toLocaleDateString("sv-SE");
export const clock = t => new Date(t * 1000).toLocaleTimeString("sv-SE");
export const stamp = t => `${day(t)} ${clock(t)}`;
export const precise = t => `${clock(t)}.${String(Math.floor(t * 1000 + 0.5) % 1000).padStart(3, "0")}`;
