import test from "node:test";
import assert from "node:assert/strict";

globalThis.location = { hash: "", host: "localhost", protocol: "http:" };
const sockets = [];
globalThis.WebSocket = class {
  constructor() { sockets.push(this); }
  close() {}
};

test("late callbacks from a replaced socket cannot change the live view", async () => {
  const { connect, reconnectNow, live } = await import("../src/live.js");
  connect();
  const old = sockets.at(-1);
  reconnectNow();
  const current = sockets.at(-1);
  old.onopen();
  assert.equal(live.status, "connecting");
  current.onopen();
  current.onmessage({ data: JSON.stringify({ type: "snapshot", nodes: ["new"], ts: 2 }) });
  old.onmessage({ data: JSON.stringify({ type: "snapshot", nodes: ["old"], ts: 1 }) });
  old.onmessage({ data: JSON.stringify({ type: "event", id: "42-0" }) });
  assert.deepEqual(live.nodes, ["new"]);
  assert.equal(live.events.length, 0);
  assert.equal(live.lastEventId, "");
});

test("invalid percent escapes in a token link do not prevent startup", async () => {
  location.hash = "#/?token=%zz";
  const { live } = await import("../src/live.js?bad-token");
  assert.equal(live.token, "");
});
