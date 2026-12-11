import test from "node:test";
import assert from "node:assert/strict";
import {
  LocalZwirlClient,
  BrowserCacheZwirlClient,
  MemoryStateCache,
} from "../dist/index.js";

test("LocalZwirlClient supports actor scoping and reportWrite", async () => {
  const client = new LocalZwirlClient(".", "zwirl");
  const scoped = client.as("user-alice");
  await assert.doesNotReject(() =>
    scoped.reportWrite("ws-1", "src/app.ts", "b3:0000", ["user-bob"])
  );
});

test("BrowserCacheZwirlClient persists save states, forks user branches, and replays cache", async () => {
  const sharedCache = new MemoryStateCache();
  const browser1 = new BrowserCacheZwirlClient("proj-1", sharedCache);
  const mainWs = await browser1.createWorkspace("main", "alice");

  const s1 = await browser1.saveState(
    mainWs.id,
    { "src/app.ts": "console.log('v1');" },
    {
      kind: "saved",
      message: "initial",
      execution: { command: "node src/app.ts", exitCode: 0, runtimeEnv: "node22" },
      dependencies: [
        { ecosystem: "node", manifestPath: "package.json", installCommand: "npm install" },
      ],
    }
  );

  // Spin state s1 into Bob's own branch
  const bobWs = await browser1.forkStateForUser(s1.id, "bob-branch", "bob");
  const s2 = await browser1.saveState(
    bobWs.id,
    { "src/app.ts": "console.log('bob v2');" },
    { kind: "checkpoint", message: "bob checkpoint" }
  );
  assert.deepEqual(s2.parents, [s1.id]);

  // Reload from browser cache in a fresh client instance
  const browser2 = new BrowserCacheZwirlClient("proj-1", sharedCache);
  await browser2.initFromCache();
  const loaded = await browser2.loadState(s1.id);
  assert.equal(loaded.execution?.command, "node src/app.ts");
  assert.equal(loaded.dependencies.length, 1);
  assert.equal(browser2.getGraph().length, 2);
});
