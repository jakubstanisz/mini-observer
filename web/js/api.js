export class ApiError extends Error {
  constructor(message, position, code) {
    super(message);
    this.code = code;
    this.position = position;  // byte offset in the query, if known
  }
}

async function request(path, options) {
  let response, body;
  try {
    response = await fetch(path, options);
    body = await response.json();
  } catch (e) {
    if (e.name === "AbortError") throw e;
    throw new ApiError("The server did not answer. Check that miniobserver is running, then try again.");
  }
  if (body.error) throw new ApiError(body.error.message, body.error.position, body.error.code);
  return body;
}

// time: {earliest, latest?} as the API takes them.
export const search = (query, time, options = {}, signal = undefined) =>
  request("/api/v1/search", {method: "POST", body: JSON.stringify({query, ...time, ...options}), signal});

// Every call answers with all alerts and their history.
const send = (method, path, rule) => request(path, {method, headers: {"Content-Type": "application/json"}, body: rule && JSON.stringify(rule)});
export const alerts = {
  list: () => request("/api/v1/alerts"),
  add: rule => send("POST", "/api/v1/alerts", rule),
  change: (id, rule) => send("PUT", `/api/v1/alerts/${id}`, rule),
  remove: id => send("DELETE", `/api/v1/alerts/${id}`),
};

// One node reports its numbers, a coordinator those of every node.
export async function storage() {
  const s = await request("/api/v1/stats");
  const nodes = s.nodes ?? [{node: "", stats: s}];
  const sum = key => nodes.reduce((n, x) => n + (x.stats?.[key] ?? 0), 0);
  return {
    names: s.nodes ? nodes.map(n => n.node) : [],
    lost: nodes.filter(n => !n.stats).length,
    events: sum("events"), segments: sum("segments"), bytes: sum("segment_bytes"), raw: sum("segment_raw_bytes"),
  };
}
