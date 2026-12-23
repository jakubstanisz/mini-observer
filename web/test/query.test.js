// node --test web/test/
import assert from "node:assert/strict";
import {test} from "node:test";
import {fieldsOf, narrow, selection, span, stages, step, suggest, tokenize, wanted} from "../js/query.js";

test("tokens are classified", () => {
  const q = 'status>=500 "a | b" | stats count by host';
  assert.deepEqual(tokenize(q).map(t => `${t.type}:${q.slice(t.start, t.end)}`), [
    "field:status", "op:>=", "word:500", 'string:"a | b"', "pipe:|", "command:stats", "word:count", "keyword:by", "word:host"]);
  assert.equal(tokenize('"never closed').length, 1);
});

test("stages and the selecting part", () => {
  assert.deepEqual(stages('"x|y" | head 3'), ['"x|y"', "head 3"]);
  assert.deepEqual(stages(""), [""]);
  assert.equal(selection("a | where b>1 | stats count | where count>2"), "a | where b>1");
  assert.equal(selection("| stats count"), "");
});

test("narrowing keeps the meaning of the query", () => {
  assert.equal(narrow("", "host", "web-1"), "host=web-1");
  assert.equal(narrow("*", "host", "web-1"), "host=web-1");
  assert.equal(narrow("a OR b | head 3", "msg", 'say "hi"'), '(a OR b) msg="say \\"hi\\"" | head 3');
  assert.equal(narrow('"OR" x', "k", "v", true), '"OR" x k!=v');
  assert.equal(narrow("", "k", "OR"), 'k="OR"');
  assert.equal(narrow("", "k", "a*"), 'k="a*"');
});

test("highlighted words", () => {
  assert.deepEqual(wanted('"failed password" root NOT admin status>=500 level=ERROR web* | stats count'),
    ["failed password", "root", "ERROR", "web"]);
});

test("suggestions", () => {
  const fields = new Map([["host", new Set(["web-1", "web-2"])], ["status", new Set(["200"])]]);
  const at = text => suggest(text, text.length, fields)?.items.map(i => i.text);
  assert.deepEqual(at("ho"), ["host="]);
  assert.deepEqual(at("host="), ["web-1", "web-2"]);
  assert.deepEqual(at("x | st"), ["stats "]);
  assert.equal(at("x |").length, 6);
  assert.deepEqual(at("x | stats p9"), ["p95(", "p99("]);
  assert.deepEqual(at("x | stats avg("), ["host", "status"]);
  assert.deepEqual(at("x | stats count by s"), ["status"]);
  assert.equal(at('"ho'), undefined);
  assert.equal(at(""), undefined);
});

test("fields of events", () => {
  assert.deepEqual([...fieldsOf('{"a":{"b":1},"c":null,"d":[1],"e":"x"}')], [["a.b", "1"], ["e", "x"]]);
  assert.deepEqual([...fieldsOf('level=ERROR msg="disk full" level=INFO')], [["level", "ERROR"], ["msg", "disk full"]]);
});

test("time steps", () => {
  assert.equal(span(step(3600, 90)), "1m");
  assert.equal(span(step(900, 90)), "10s");
  assert.equal(span(step(7 * 86400, 90)), "2h");
  assert.equal(span(step(1e9, 90)), "129d");
});
