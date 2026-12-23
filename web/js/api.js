export class ApiError extends Error {
  constructor(message, position) {
    super(message);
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
    throw new ApiError("The server did not answer. Check that miniobserver is running, then search again.");
  }
  if (body.error) throw new ApiError(body.error.message, body.error.position);
  return body;
}

// time: {earliest, latest?} as the API takes them.
export const search = (query, time, options = {}, signal = undefined) =>
  request("/api/v1/search", {method: "POST", body: JSON.stringify({query, ...time, ...options}), signal});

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
