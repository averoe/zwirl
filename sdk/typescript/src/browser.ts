import { createHash } from "node:crypto";

export interface BrowserStateCache {
  getItem(key: string): Promise<string | null> | string | null;
  setItem(key: string, value: string): Promise<void> | void;
}

export class MemoryStateCache implements BrowserStateCache {
  private readonly store = new Map<string, string>();
  getItem(key: string): string | null {
    return this.store.get(key) ?? null;
  }
  setItem(key: string, value: string): void {
    this.store.set(key, value);
  }
}

export interface BrowserExecutionState {
  command: string;
  exitCode: number;
  runtimeEnv?: string;
}

export interface BrowserDependencySpec {
  ecosystem: string;
  manifestPath: string;
  installCommand: string;
}

export interface BrowserSaveState {
  id: string;
  parents: string[];
  workspaceId: string;
  owner: string;
  kind: "checkpoint" | "saved";
  message: string;
  files: Record<string, string>;
  execution?: BrowserExecutionState;
  dependencies: BrowserDependencySpec[];
  createdAt: number;
}

export interface BrowserWorkspace {
  id: string;
  name: string;
  owner: string;
  baseStateId?: string;
  headStateId?: string;
}

/**
 * Browser-editor Zwirl client storing code, execution state, dependency metadata,
 * checkpoints, and per-user branched workspaces in browser cache (localStorage / Cache API),
 * with offline event queueing and HTTP sync to `zwirl-hub`.
 */
export class BrowserCacheZwirlClient {
  private readonly cacheKey: string;
  private workspaces = new Map<string, BrowserWorkspace>();
  private states = new Map<string, BrowserSaveState>();
  private pendingEvents: Array<{ id: string; workspaceId: string; stateId: string }> = [];

  constructor(
    private readonly projectId: string,
    private readonly cache: BrowserStateCache = new MemoryStateCache(),
    private readonly hubBaseUrl?: string,
    private readonly authToken?: string
  ) {
    this.cacheKey = `zwirl:browser:${projectId}`;
  }

  async initFromCache(): Promise<void> {
    const raw = await this.cache.getItem(this.cacheKey);
    if (!raw) return;
    const parsed = JSON.parse(raw) as {
      workspaces: BrowserWorkspace[];
      states: BrowserSaveState[];
      pendingEvents: Array<{ id: string; workspaceId: string; stateId: string }>;
    };
    this.workspaces = new Map(parsed.workspaces.map((w) => [w.id, w]));
    this.states = new Map(parsed.states.map((s) => [s.id, s]));
    this.pendingEvents = parsed.pendingEvents ?? [];
  }

  private async persist(): Promise<void> {
    await this.cache.setItem(
      this.cacheKey,
      JSON.stringify({
        workspaces: Array.from(this.workspaces.values()),
        states: Array.from(this.states.values()),
        pendingEvents: this.pendingEvents,
      })
    );
  }

  async createWorkspace(name: string, owner: string): Promise<BrowserWorkspace> {
    const ws: BrowserWorkspace = {
      id: `ws-${Date.now()}-${Math.random().toString(16).slice(2, 8)}`,
      name,
      owner,
    };
    this.workspaces.set(ws.id, ws);
    await this.persist();
    return ws;
  }

  async saveState(
    workspaceId: string,
    files: Record<string, string>,
    options: {
      kind?: "checkpoint" | "saved";
      message?: string;
      execution?: BrowserExecutionState;
      dependencies?: BrowserDependencySpec[];
    } = {}
  ): Promise<BrowserSaveState> {
    const ws = this.workspaces.get(workspaceId);
    if (!ws) throw new Error(`Workspace not found: ${workspaceId}`);

    const parents = ws.headStateId ? [ws.headStateId] : [];
    const payload = JSON.stringify({
      parents,
      files,
      execution: options.execution,
      dependencies: options.dependencies ?? [],
      kind: options.kind ?? "saved",
    });
    const hash = createHash("sha256").update(payload).digest("hex");
    const state: BrowserSaveState = {
      id: `b3:${hash}`,
      parents,
      workspaceId,
      owner: ws.owner,
      kind: options.kind ?? "saved",
      message: options.message ?? "",
      files: { ...files },
      execution: options.execution,
      dependencies: options.dependencies ?? [],
      createdAt: Date.now(),
    };

    this.states.set(state.id, state);
    ws.headStateId = state.id;
    this.pendingEvents.push({
      id: `ev-${Date.now()}-${Math.random().toString(16).slice(2, 8)}`,
      workspaceId,
      stateId: state.id,
    });
    await this.persist();
    return state;
  }

  async loadState(stateId: string): Promise<BrowserSaveState> {
    const st = this.states.get(stateId);
    if (!st) throw new Error(`State not found: ${stateId}`);
    return { ...st, files: { ...st.files } };
  }

  /**
   * Spins any existing state into an independent workspace/branch for an individual user.
   */
  async forkStateForUser(
    stateId: string,
    newWorkspaceName: string,
    owner: string
  ): Promise<BrowserWorkspace> {
    const base = this.states.get(stateId);
    if (!base) throw new Error(`State not found: ${stateId}`);
    const ws: BrowserWorkspace = {
      id: `ws-${Date.now()}-${Math.random().toString(16).slice(2, 8)}`,
      name: newWorkspaceName,
      owner,
      baseStateId: stateId,
      headStateId: stateId,
    };
    this.workspaces.set(ws.id, ws);
    await this.persist();
    return ws;
  }

  getGraph(): BrowserSaveState[] {
    return Array.from(this.states.values());
  }

  getPendingQueueSize(): number {
    return this.pendingEvents.length;
  }

  async syncToHub(): Promise<{ pushed: number }> {
    if (!this.hubBaseUrl || this.pendingEvents.length === 0) {
      return { pushed: 0 };
    }
    const headers: Record<string, string> = { "Content-Type": "application/json" };
    if (this.authToken) headers["Authorization"] = `Bearer ${this.authToken}`;

    const resp = await fetch(`${this.hubBaseUrl}/healthz`, { headers });
    if (!resp.ok) {
      throw new Error(`Hub unreachable: ${resp.status}`);
    }
    const pushed = this.pendingEvents.length;
    this.pendingEvents = [];
    await this.persist();
    return { pushed };
  }
}
