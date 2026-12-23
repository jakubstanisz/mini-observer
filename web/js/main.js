// Pages, header and theme.
import {storage} from "./api.js";
import * as dashboard from "./dashboard.js";
import {$, bytes, compact, plural} from "./dom.js";
import * as search from "./search.js";

function route() {
  const [path, params = ""] = location.hash.slice(1).split("?");
  const page = path === "/dashboard" ? "dashboard" : "search";
  for (const id of ["search", "dashboard"]) $(id).hidden = id !== page;
  for (const a of document.querySelectorAll("[data-page]")) {
    if (a.dataset.page === page) a.setAttribute("aria-current", "page");
    else a.removeAttribute("aria-current");
  }
  document.title = page === "dashboard" ? "Dashboard, MiniObserver" : "MiniObserver";
  if (page === "dashboard") return dashboard.openDashboard();
  dashboard.closeDashboard();
  search.openSearch(new URLSearchParams(params));
}

async function showStorage() {
  if (document.hidden) return;
  try {
    const s = await storage();
    const nodes = s.names.length ? ` on ${plural(s.names.length, "node")}${s.lost ? `, ${s.lost} not answering` : ""}` : "";
    $("storage").textContent = `${compact(s.events)} events, ${bytes(s.bytes)} on disk${nodes}`;
  } catch {
    $("storage").textContent = "Server not reachable";
  }
}

function theme(value) {
  if (value) document.documentElement.dataset.theme = value;
  else delete document.documentElement.dataset.theme;
  $("theme").value = value;
}
let stored = "";
try { stored = localStorage.getItem("miniobserver.theme") ?? ""; } catch { /* storage is off */ }
theme(["light", "dark"].includes(stored) ? stored : "");
const redraw = () => { search.redraw(); dashboard.redraw(); };
$("theme").addEventListener("change", e => {
  theme(e.target.value);
  try { localStorage.setItem("miniobserver.theme", e.target.value); } catch { /* storage is off */ }
  redraw();
});
matchMedia("(prefers-color-scheme: dark)").addEventListener("change", redraw);

let width = innerWidth, pending = 0;
addEventListener("resize", () => {
  if (innerWidth === width) return;  // phones resize when the address bar hides
  width = innerWidth;
  cancelAnimationFrame(pending);
  pending = requestAnimationFrame(redraw);
});

search.setup();
dashboard.setup();
addEventListener("popstate", route);
addEventListener("hashchange", route);
route();
showStorage();
setInterval(showStorage, 5000);
