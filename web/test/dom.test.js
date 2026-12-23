import assert from "node:assert/strict";
import test from "node:test";
import {duration} from "../js/dom.js";

test("durations use the largest unit that fits exactly", () => {
  assert.deepEqual([1, 30, 60, 90, 300, 3600, 5400, 86400, 172800].map(duration),
    ["1 second", "30 seconds", "1 minute", "90 seconds", "5 minutes", "1 hour", "90 minutes", "1 day", "2 days"]);
});
