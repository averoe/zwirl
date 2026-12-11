import { execFile } from "node:child_process";
import { promisify } from "node:util";

export * from "./browser.js";

const execFileAsync = promisify(execFile);

export type Id = string;

export interface Status {
  project_id: Id;
  workspace_id: Id;
  workspace_name: string;
  local_head: string;
  device_id: string;
  tracked_files: number;
  last_seq: number;
}

export interface Workspace {
  workspace_id: Id;
  name: string;
}

export interface Change {
  snapshot_id: string;
  change_id?: Id;
  message?: string;
}

export interface Snapshot {
  snapshot_id: string;
  kind: string;
  change_id: Id;
  message: string;
}

export interface Page<T> {
  items: T[];
  nextCursor?: string;
}

export interface ShareResult {
  synced: boolean;
  had_conflicts: boolean;
  new_head: string;
  conflicts: number;
  secret_warnings: number;
}

export interface LandResult {
  landed: boolean;
  blocked_reason?: string;
  new_shared_head?: string;
}

export interface ZwirlEvent {
  event: string;
  count?: number;
}

export type Unsubscribe = () => void;

export interface ZwirlClient {
  status(ws: Id): Promise<Status>;
  createWorkspace(input: { name: string }): Promise<Workspace>;
  save(ws: Id, message: string): Promise<Change>;
  history(ws: Id, cursor?: string): Promise<Page<Snapshot>>;
  share(ws: Id): Promise<ShareResult>;
  land(ws: Id): Promise<LandResult>;
  restore(snapshot: Id, path?: string): Promise<Change>;
  undo(ws: Id): Promise<Change>;
  subscribe(ws: Id, on: (e: ZwirlEvent) => void): Unsubscribe;
  as(actor: Id): ZwirlClient;
  reportWrite(ws: Id, path: string, hash: string, actors: Id[]): Promise<void>;
}

/**
 * Node SDK client communicating with the local Zwirl CLI/agent with no native bindings.
 */
export class LocalZwirlClient implements ZwirlClient {
  private readonly reportedWrites = new Map<string, { hash: string; actors: Id[] }>();

  constructor(
    private readonly projectRoot: string,
    private readonly zwirlBin: string = "zwirl",
    private readonly actorId?: Id
  ) {}

  private async runJson<T>(args: string[]): Promise<T> {
    const { stdout } = await execFileAsync(this.zwirlBin, ["-C", this.projectRoot, "--json", ...args]);
    return JSON.parse(stdout) as T;
  }

  async status(_ws: Id): Promise<Status> {
    return this.runJson<Status>(["status"]);
  }

  async createWorkspace(input: { name: string }): Promise<Workspace> {
    return this.runJson<Workspace>(["start", input.name]);
  }

  async save(_ws: Id, message: string): Promise<Change> {
    return this.runJson<Change>(["save", message]);
  }

  async history(_ws: Id): Promise<Page<Snapshot>> {
    const items = await this.runJson<Snapshot[]>(["log"]);
    return { items };
  }

  async share(_ws: Id): Promise<ShareResult> {
    return this.runJson<ShareResult>(["share"]);
  }

  async land(_ws: Id): Promise<LandResult> {
    return this.runJson<LandResult>(["land"]);
  }

  async restore(snapshot: Id, path?: string): Promise<Change> {
    const args = path ? ["restore", snapshot, path] : ["restore", snapshot];
    return this.runJson<Change>(args);
  }

  async undo(_ws: Id): Promise<Change> {
    return this.runJson<Change>(["undo"]);
  }

  subscribe(_ws: Id, _on: (e: ZwirlEvent) => void): Unsubscribe {
    return () => {};
  }

  as(actor: Id): ZwirlClient {
    return new LocalZwirlClient(this.projectRoot, this.zwirlBin, actor);
  }

  async reportWrite(ws: Id, path: string, hash: string, actors: Id[]): Promise<void> {
    const attributed = this.actorId ? [...new Set([...actors, this.actorId])] : actors;
    this.reportedWrites.set(`${ws}:${path}`, { hash, actors: attributed });
  }
}
