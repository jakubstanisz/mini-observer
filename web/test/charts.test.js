import assert from "node:assert/strict";
import test from "node:test";
import {shape, timeTicks} from "../js/charts.js";

test("time axis has round steps inside the range", () => {
  for (const [from, to, most] of [[1000003, 1000900, 8], [1000003, 1003600, 12], [1000003, 1086403, 6], [1000003, 9000003, 5]]) {
    const {size, times} = timeTicks(from, to, most);
    assert.ok(times.length >= 1 && times.length <= most + 1, `${times.length} labels`);
    assert.ok(times.every(t => t >= from && t <= to));
    assert.ok(times.every((t, i) => !i || t - times[i - 1] === size));
  }
});

test("results choose their chart", () => {
  const kind = (columns, rows) => shape({type: "table", columns, rows}).kind;
  assert.equal(kind(["count"], [[5]]), "number");
  assert.equal(kind(["host", "count"], [["a", 1], ["b", 2]]), "bars");
  assert.equal(kind(["_time", "count"], [[60, 1], [120, null]]), "lines");
  assert.equal(kind(["_time", "host", "count"], [[60, "a", 1], [120, "a", 2]]), "lines");
  assert.equal(kind(["_time", "count"], [[60, 1]]), "table");
  assert.equal(kind(["a", "b", "count"], [["x", "y", 1]]), "table");
  assert.equal(kind(["host", "count"], []), "table");
  assert.equal(shape({type: "events", rows: []}).kind, "table");
});
