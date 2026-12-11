# Zwirl

Zwirl is a local-first, offline-first version control and collaboration platform written in C++20. It records saved work automatically as files are written, maintains change-oriented history, captures executable and dependency save states, merges with its own three-way line and tree-sitter structural engine, supports browser-based editors via client-side caching, and connects to GitHub, GitLab, and Codeberg.

---

## Core Concepts

### 1. Save, Load, and Checkpointing System

Zwirl models version history like a save/load/checkpoint state system:

- **Automatic Checkpoints**: Every file save is debounced (30 ms quiet / 500 ms cap), hashed with BLAKE3, compressed with zstd, and committed to a SQLite WAL journal in 20 ms batches. An idle checkpoint is created automatically after 5 seconds of inactivity and before workspace switches, pulls, restores, or shutdown.
- **Full Save States (`zwirl save` / `zwirl load`)**: A saved state records:
  - **Code Tree**: Content-addressed BLAKE3 snapshot of all tracked files and file IDs.
  - **Execution State (`--exec "<cmd>"`)**: Command, exit code, working directory, and output hashes stored in a `StateMetadata` object.
  - **Dependency State**: Detected manifests (`package.json`, `requirements.txt`, `pyproject.toml`, `Cargo.toml`, `vcpkg.json`), their BLAKE3 hashes, and install commands so `zwirl load <snapshot> --recreate-env` can reconstruct the environment.

### 2. Snapshot DAG and Per-User State Branching

Every checkpoint and save state forms an immutable node in a directed acyclic graph (DAG). Any state in the graph can be forked into an independent workspace for an individual user (`zwirl start <name> --from <snapshot> --owner <user>`), allowing each user to record their own checkpoints and save states and inspect the full tree with `zwirl graph`.

### 3. Persistent Event Log and Hot Cache

- **Local Offline Persistence**: Devices record every change in `.zwirl/meta.db` (`PRAGMA synchronous = FULL`) and queue unacknowledged events when offline.
- **Hub Durability and Replay**: `zwirl-hub` persists all objects, snapshots, workspace/shared/device heads, and a gapless `server_seq` event log in SQLite WAL (`hub.db`), fronted by an in-memory hot cache for fast head lookups and cursor-based event replay (`GET /v1/events/replay?project_id=...&after_seq=...`).

### 4. Browser-Based Editor Support

`@zwirl/sdk` provides `BrowserCacheZwirlClient` (`sdk/typescript/src/browser.ts`), which stores code files, checkpoints, save states, execution metadata, dependency specs, and per-user forked workspaces in browser caches (`localStorage` / `CacheStorage` / custom `BrowserStateCache`). `zwirl-hub` serves CORS headers so browser editors can sync queued offline states directly over HTTP.

---

## Architecture

```
Desktop / CLI / Browser Editors / TypeScript SDK / CodeSync Connector
          |  files + local IPC (Windows Named Pipe / Unix Domain Socket) + Browser Cache
    Zwirl Agent (capture -> store -> journal -> snapshot -> merge -> sync)
          |  HTTP/1.1 + Bearer Auth + CORS
    Zwirl Hub (zwirl-hub: hot head cache + durable SQLite event log + CAS heads)
          |
    Git Host Adapter (GitHub / GitLab / Codeberg), Landing Gate, Webhooks
```

| Module | Path | Responsibility |
| --- | --- | --- |
| `core` | `src/core` | RFC 9562 UUIDv7 IDs, BLAKE3 (`b3:...`) hashing, `TreeObject`, `SnapshotRecord`, `StateMetadata`, `Result<T>` |
| `store` | `src/store` | zstd-compressed `ObjectStore` with atomic temp-write/fsync/rename, SQLite WAL `MetaDb`, `FastCdcChunker`, `gc` |
| `capture` | `src/capture` | `efsw` watcher (30 ms / 500 ms debounce), `.zwirlignore`, symlink-safe scanner, `SecretScanner`, `HookRunner` |
| `merge` | `src/merge` | Three-way tree merge by `file_id`, LCS three-way line merge, `tree-sitter` GumTree + 3DM structural merger (JSON, Java, TypeScript, Python) |
| `agent` | `src/agent` | `WorkspaceAgent` (20 ms commits, 5 s idle checkpoints, save/load state, DAG fork, `annotate`, `bisect`), `IpcServer` / `IpcClient` |
| `sync` | `src/sync` | Persistent `LocalHub`, `HttpSyncHub`, `SyncEngine` (CAS sync, `fetch`, `review`, `pull`, `land`), `ReviewManager`, `NotificationManager` |
| `security` | `src/security` | 11-role RBAC (`AccessController`, explicit deny wins), 72-hour `OfflineLease`, BLAKE3 hash-chained `AuditLog` |
| `git` | `src/git` | `GitBridge` and `GitHostAdapter` for GitHub, GitLab, Codeberg, and generic Git remotes preserving `Zwirl-Change-Id` trailers |
| `hub` | `src/hub` | Standalone `zwirl-hub` HTTP/1.1 server with CORS and 27-table SQL schema (`src/hub/sql/hub_schema.sql`) |
| `cli` | `src/cli` | `zwirl` command-line interface with `--json` output |
| `sdk` | `sdk/typescript` | `@zwirl/sdk` (`LocalZwirlClient` + `BrowserCacheZwirlClient`) |

---

## Prerequisites

- **C++20 compiler**: GCC 13+ (WinLibs MinGW-w64 on Windows), Clang 16+, or MSVC 19.34+
- **CMake** >= 3.24 and **Ninja**
- **vcpkg** with `VCPKG_ROOT` set
- **Git** (used by `FetchContent` for tree-sitter grammars and by `GitBridge` / `GitHostAdapter`)
- **Node.js** >= 20 (for `sdk/typescript`)

---

## Building and Testing

### Windows (WinLibs MinGW-w64)

```powershell
. .\scripts\dev-env.ps1

cmake --preset mingw
cmake --build --preset mingw
ctest --preset mingw
```

### Linux / macOS / MSVC

```bash
cmake --preset default
cmake --build --preset default
ctest --preset default
```

### AddressSanitizer / UndefinedBehaviorSanitizer

```bash
cmake --preset debug-asan
cmake --build --preset debug-asan
ctest --preset debug-asan
```

### TypeScript SDK

```bash
cd sdk/typescript
npm install
npm run build
npm test
```

---

## CLI Usage and Git Command Mapping

All `zwirl` commands accept `--json` for machine-readable output and `-C <path>` to target a project directory.

| Git Command | Zwirl Equivalent | Notes |
| --- | --- | --- |
| `git init` | `zwirl init` | Initializes `.zwirl/` and begins tracking |
| `git clone <url>` | `zwirl clone <url>` | Clones from GitHub/GitLab/Codeberg or a Zwirl Hub workspace |
| `git status` | `zwirl status` | Shows workspace, head, and tracked files |
| `git add` | Automatic | Saved files are captured automatically by `zwirl watch` |
| `git commit -m "msg"` | `zwirl save "msg"` (alias: `zwirl commit`) | Saves code, dependencies, and optional `--exec "<cmd>"` state |
| (no Git equivalent) | `zwirl load <snapshot> [--recreate-env]` | Restores code, execution metadata, and dependencies |
| `git branch` | `zwirl workspaces` (alias: `zwirl branches`) | Lists all workspaces |
| `git checkout -b <name>` | `zwirl start <name> [--from <snap>]` | Creates a new workspace or forks from any DAG state |
| `git switch <name>` | `zwirl switch <name>` | Switches workspace, preserving ignored directories |
| `git log --graph` | `zwirl log` / `zwirl graph` | Displays history or full multi-workspace snapshot DAG |
| `git diff` | `zwirl diff` | Shows file differences |
| `git remote add origin <url>` | `zwirl remote <url>` | Saves GitHub/GitLab/Codeberg remote in `.zwirl/config.toml` |
| `git push` | `zwirl push` / `zwirl share` | `push` syncs to Git host; `share` syncs to Zwirl Hub |
| `git pull` | `zwirl pull` | Pulls from configured Git remote or Hub snapshot |
| `git fetch` | `zwirl fetch <workspace_id>` | Downloads teammate snapshots without modifying working files |
| `git merge` | `zwirl land` | Merges onto protected shared line with build/test gate |
| `git reset` / `git revert` | `zwirl undo` / `zwirl restore <snap>` | Reverses changes by adding history, never erasing it |
| `git blame <file>` | `zwirl annotate <file>` | Shows last change and author per line |
| `git tag <name>` | `zwirl tag [name]` | Creates or lists immutable snapshot tags |
| `git bisect` | `zwirl bisect --good <g> --bad <b> --run "<cmd>"` | Binary search over snapshots |

---

## License

Zwirl is licensed under the [Apache License, Version 2.0](LICENSE).
