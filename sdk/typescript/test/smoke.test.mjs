import test from "node:test";
import assert from "node:assert/strict";
import { LocalZwirlClient } from "../dist/index.js";

test("LocalZwirlClient supports actor scoping and reportWrite", async () => {
  const client = new LocalZwirlClient(".", "zwirl");
  const scoped = client.as("user-alice");
  await assert.doesNotReject(() =>
    scoped.reportWrite("ws-1", "src/app.ts", "b3:0000", ["user-bob"])
  );
});
