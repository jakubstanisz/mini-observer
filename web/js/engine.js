// "How it ran": which blocks a query read, which it could skip, and what each thread did.
import {search} from "./api.js";
import {clock, day, el, ms, plural} from "./dom.js";

const STATES = {
  m: "read, has matches", r: "read, no match", i: "ruled out by the index",
  t: "outside the time range", n: "not needed, enough newer events", x: "unreadable",
};
const DETAIL = {
  m: "read, contains matching events", r: "read, but nothing in it matched", i: "skipped, the index shows no match here",
  t: "skipped, outside the time range", n: "skipped, enough newer events were found already", x: "could not be read",
};

const count = parts => {
  const n = {m: 0, r: 0, i: 0, t: 0, n: 0, x: 0};
  for (const p of parts) for (const b of p.blocks ?? "") n[b]++;
  return n;
};

function headline(stats, n, found) {
  if (!stats.blocks) return ["Everything was still in memory.", "New events are searched straight from the buffer. They move to disk in blocks once the buffer is full."];
  const skipped = stats.blocks - stats.blocks_read;
  const title = stats.blocks_read === 0 ? `No block was read out of ${stats.blocks.toLocaleString("en-US")}`
    : `${stats.blocks_read.toLocaleString("en-US")} of ${plural(stats.blocks, "block")} read`;
  let why;
  if (!stats.blocks_read && found) return [title, "The matching events are so new that they were still in memory. The index showed that no block on disk was worth opening."];
  if (n.i > skipped / 2 && skipped) why = "The index lists which blocks contain a word, so the others were never opened.";
  else if (n.n > skipped / 2 && skipped) why = "Blocks are searched from the newest. As soon as enough events were found, the rest did not matter.";
  else if (n.t > skipped / 2 && skipped) why = "Each block knows its first and last timestamp. Those outside the time range were skipped.";
  else if (n.m >= n.r) why = "Nearly every block contains a match, so there was little to skip. An index helps with rare words, not with common ones.";
  else why = "Comparisons such as >= do not use the index, so each block in the time range had to be checked.";
  return [`${title} in ${ms(stats.elapsed_ms)}`, why];
}

function blockMap(part) {
  const canvas = el("canvas", {role: "img", "aria-label": Object.entries(count([part])).filter(([, n]) => n).map(([s, n]) => `${n} ${STATES[s]}`).join(", ")});
  const tip = el("div", {class: "tip", hidden: true}), box = el("div", {class: "plot"}, canvas, tip);
  let columns = 1, cell = 8;
  const draw = colors => {
    const width = box.clientWidth, n = part.blocks.length, scale = devicePixelRatio || 1;
    cell = Math.max(7, Math.min(14, width / n));
    columns = Math.max(1, Math.floor(width / cell + 0.001));
    const height = Math.ceil(n / columns) * (cell + 4);
    canvas.width = width * scale;
    canvas.height = height * scale;
    canvas.style.height = `${height}px`;
    const g = canvas.getContext("2d");
    g.scale(scale, scale);
    [...part.blocks].forEach((state, i) => {
      g.fillStyle = colors[state];
      g.fillRect(i % columns * cell, Math.floor(i / columns) * (cell + 4), cell - 1, cell + 2);
    });
  };
  canvas.addEventListener("pointermove", e => {
    const r = canvas.getBoundingClientRect(), i = Math.floor((e.clientY - r.top) / (cell + 4)) * columns + Math.floor((e.clientX - r.left) / cell);
    tip.hidden = !(part.blocks[i] && e.clientX - r.left < columns * cell);
    if (tip.hidden) return;
    tip.replaceChildren(el("b", {}, `Block ${i + 1}`), ` ${DETAIL[part.blocks[i]]}`);
    const left = e.clientX - r.left + 12;
    tip.style.left = `${Math.max(0, Math.min(left, r.width - tip.offsetWidth))}px`;
    tip.style.top = `${e.clientY - r.top + 16}px`;
  });
  canvas.addEventListener("pointerleave", () => { tip.hidden = true; });
  return {box, draw};
}

const range = p => {
  const a = p.earliest, b = p.latest;
  return day(a) === day(b) ? `${clock(a)} to ${clock(b)}` : `${day(a)} to ${day(b)}`;
};

function threads(parts, stats, trace) {
  const lanes = new Map();
  for (const p of parts) {
    const key = `${p.node}/${p.thread}`;
    if (!lanes.has(key)) lanes.set(key, []);
    lanes.get(key).push(p);
  }
  const several = new Set(parts.map(p => p.node)).size > 1;
  const end = Math.max(...parts.map(p => p.end_ms), 0.001);
  const keys = [...lanes.keys()].sort(), plot = el("div", {class: "plot"});
  const draw = () => {
    const W = Math.max(plot.clientWidth, 240), H = 26, L = several ? 120 : 70;
    const x = v => L + v / end * (W - L - 4);
    const svg = el("svg", {viewBox: `0 0 ${W} ${keys.length * H + 24}`, height: keys.length * H + 24, role: "img", "aria-label": `Work of ${plural(keys.length, "thread")}`});
    keys.forEach((k, row) => {
      const [node, thread] = k.split("/");
      svg.append(el("text", {x: 0, y: row * H + 17}, `${several ? `Node ${+node + 1}, thread` : "Thread"} ${+thread + 1}`));
      for (const p of lanes.get(k)) {
        const w = x(p.end_ms) - x(p.start_ms), skipped = p.blocks && !/[mr]/.test(p.blocks);
        const name = p.kind === "buffer" ? "Buffer" : "Segment";
        const rect = el("rect", {x: x(p.start_ms) + 0.5, y: row * H + 3, width: Math.max(w - 1, 1), height: H - 7, rx: 2, fill: skipped ? "var(--ink2)" : "var(--s1)"});
        rect.append(document.createElementNS("http://www.w3.org/2000/svg", "title"));
        rect.firstChild.textContent = `${name} ${p.number}: ${ms(p.end_ms - p.start_ms)}`;
        svg.append(rect);
      }
    });
    for (const f of [0, 0.5, 1]) svg.append(el("text", {x: x(end * f), y: keys.length * H + 18, "text-anchor": f === 0 ? "start" : f === 1 ? "end" : "middle"}, ms(end * f)));
    plot.replaceChildren(svg);
  };
  const other = Math.max(0, stats.elapsed_ms - trace.map_ms - trace.reduce_ms);
  const section = el("section", {class: "panel map"}, el("h2", {}, keys.length === 1 ? "One thread did the work" : `${keys.length} threads shared the work`),
    el("p", {class: "hint"}, `Each bar is one segment or buffer, dark ones needed only their index. Scanning took ${ms(trace.map_ms)}, combining the results ${ms(trace.reduce_ms)}, the rest ${ms(other)}.`),
    plot);
  return {section, draw};
}

// Returns a function that draws the map again, for resizing and theme changes.
export function showEngine(root, {result, query, time, options, names}) {
  const {stats, trace} = result, n = count(trace.parts);
  const [title, why] = headline(stats, n, stats.events_matched > 0);

  const versus = el("div", {class: "versus"});
  const compare = el("button", {type: "button", onclick: async () => {
    compare.disabled = true;
    compare.textContent = "Scanning everything ...";
    try {
      // Run both now, so that neither profits from a colder or warmer cache.
      const fast = await search(query, time, options), slow = await search(query, time, {...options, use_index: false});
      const a = fast.stats, b = slow.stats, top = Math.max(a.elapsed_ms, b.elapsed_ms), times = b.elapsed_ms / a.elapsed_ms;
      const row = (label, s, cls) => [el("span", {}, label), el("div", {class: `track ${cls}`},
        el("i", {style: {width: `${s.elapsed_ms / top * 60}%`}}), `${ms(s.elapsed_ms)}, ${plural(s.blocks_read, "block")}`)];
      versus.replaceChildren(...row("With the index", a, ""), ...row("Without the index", b, "full"));
      verdict.textContent = times >= 1.3 ? `The index made this query ${times >= 10 ? Math.round(times) : times.toFixed(1)} times faster.`
        : "The index makes no real difference for this query.";
      compare.textContent = "Compare again";
    } catch (e) {
      verdict.textContent = e.message;
      compare.textContent = "Compare with a full scan";
    }
    compare.disabled = false;
  }}, "Compare with a full scan");
  const verdict = el("p", {role: "status"});

  const drawers = [];
  const map = el("section", {class: "panel map"}, el("h2", {}, "Every block on disk"),
    el("div", {class: "states"}, ...Object.entries(n).filter(([, v]) => v).map(([s, v]) =>
      el("span", {}, el("i", {class: s}), `${v.toLocaleString("en-US")} ${STATES[s]}`))));
  let node = -1;
  for (const p of trace.parts) {
    if (names.length && p.node !== node) map.append(el("h3", {}, `Node ${names[p.node] ?? p.node + 1}`));
    node = p.node;
    const about = el("div", {}, p.kind === "buffer" ? `Buffer ${p.number}` : `Segment ${p.number}`,
      el("small", {}, plural(p.events, "event")), p.blocks && el("small", {}, range(p)));
    if (p.kind === "buffer") {
      map.append(el("div", {class: "part"}, about, el("div", {class: "memory"}, "In memory, always searched")));
      continue;
    }
    const m = blockMap(p);
    drawers.push(m.draw);
    map.append(el("div", {class: "part"}, about, m.box));
  }
  const work = trace.parts.length ? threads(trace.parts, stats, trace) : null;
  root.replaceChildren(el("section", {class: "panel story"}, el("h1", {}, title), el("p", {}, why), compare, verdict, versus), map,
    ...(work ? [work.section] : []));
  const draw = () => {
    const colors = {};
    for (const s of Object.keys(STATES)) {
      const probe = el("i", {class: s});
      map.append(probe);
      colors[s] = getComputedStyle(probe).backgroundColor;
      probe.remove();
    }
    drawers.forEach(d => d(colors));
    work?.draw();
  };
  draw();
  return draw;
}
