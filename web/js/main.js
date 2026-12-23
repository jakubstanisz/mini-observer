// Pages, header and theme.
import * as alerts from "./alerts.js";
import {storage} from "./api.js";
import * as dashboard from "./dashboard.js";
import {$, bytes, compact, plural} from "./dom.js";
import * as search from "./search.js";

function route() {
  const [path, params = ""] = location.hash.slice(1).split("?");
  const page = {"/dashboard": "dashboard", "/alerts": "alerts"}[path] ?? "search";
  for (const id of ["search", "dashboard", "alerts"]) $(id).hidden = id !== page;
  for (const a of document.querySelectorAll("[data-page]")) {
    if (a.dataset.page === page) a.setAttribute("aria-current", "page");
    else a.removeAttribute("aria-current");
  }
  document.title = {dashboard: "Dashboard, MiniObserver", alerts: "Alerts, MiniObserver", search: "MiniObserver"}[page];
  if (page !== "dashboard") dashboard.closeDashboard();
  if (page !== "alerts") alerts.closeAlerts();
  if (page === "dashboard") dashboard.openDashboard();
  else if (page === "alerts") alerts.openAlerts(new URLSearchParams(params));
  else search.openSearch(new URLSearchParams(params));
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
alerts.setup();
addEventListener("popstate", route);
addEventListener("hashchange", route);
route();
alerts.refresh();  // also counts firing alerts in the header of the other pages
showStorage();
setInterval(showStorage, 5000);
