// The query box: a textarea with a colored copy of its text behind it, and suggestions.
import {$, el} from "./dom.js";
import {suggest, tokenize} from "./query.js";

export function createEditor({onSubmit, fields}) {
  const input = $("query"), paint = $("paint"), list = $("suggest");
  let wrong = null, offer = null, active = -1;

  function repaint() {
    const text = input.value, parts = [];
    let at = 0;
    for (const t of tokenize(text)) {
      parts.push(text.slice(at, t.start));
      const bad = wrong !== null && wrong >= t.start && wrong < t.end;
      parts.push(el("span", {class: `t-${t.type}${bad ? " t-wrong" : ""}`}, text.slice(t.start, t.end)));
      at = t.end;
    }
    paint.replaceChildren(...parts, text.slice(at), wrong !== null && wrong >= text.length ? el("span", {class: "t-wrong"}, "   ") : "\u200b");
  }

  function close() {
    offer = null;
    active = -1;
    list.hidden = true;
    input.setAttribute("aria-expanded", "false");
    input.removeAttribute("aria-activedescendant");
  }

  function mark(i) {
    active = i;
    [...list.children].forEach((li, k) => li.setAttribute("aria-selected", String(k === i)));
    if (i < 0) return input.removeAttribute("aria-activedescendant");
    input.setAttribute("aria-activedescendant", `option-${i}`);
    list.children[i].scrollIntoView({block: "nearest"});
  }

  function open() {
    offer = input.selectionStart === input.selectionEnd ? suggest(input.value, input.selectionStart, fields()) : null;
    if (!offer) return close();
    list.replaceChildren(...offer.items.map((item, i) => el("li", {id: `option-${i}`, role: "option", "aria-selected": "false",
      onpointerdown: e => { e.preventDefault(); accept(i); }}, el("b", {}, item.text), el("span", {}, item.hint))));
    list.hidden = false;
    input.setAttribute("aria-expanded", "true");
    active = -1;
  }

  function accept(i) {
    const {from, items} = offer, text = items[i].text;
    input.setRangeText(text, from, input.selectionStart, "end");
    changed();
    if (/[=( ]$/.test(text)) open();
    else close();
  }

  function changed() {
    wrong = null;
    repaint();
  }

  input.addEventListener("input", () => { changed(); open(); });
  input.addEventListener("blur", close);
  input.addEventListener("keydown", e => {
    if (e.isComposing) return;
    if (offer && (e.key === "ArrowDown" || e.key === "ArrowUp")) {
      e.preventDefault();
      const n = offer.items.length;
      mark(e.key === "ArrowDown" ? (active + 1) % n : (active <= 0 ? n : active) - 1);
    } else if (offer && (e.key === "Tab" && !e.shiftKey || e.key === "Enter" && active >= 0)) {
      e.preventDefault();
      accept(Math.max(active, 0));
    } else if (offer && e.key === "Escape") {
      close();
    } else if (e.key === "Enter") {
      e.preventDefault();
      close();
      onSubmit();
    }
  });
  return {
    get value() { return input.value; },
    set(text) { input.value = text; changed(); close(); },
    close,
    focus: () => input.focus(),
    // position: byte offset reported by the server
    fail(position) {
      wrong = position === undefined ? null : new TextDecoder().decode(new TextEncoder().encode(input.value).slice(0, position)).length;
      repaint();
    },
  };
}
