# Zwirl

Zwirl is a local-first, offline-first version control and collaboration platform written in C++20. It records saved work automatically as files are written, maintains change-oriented history, merges with its own three-way line and tree-sitter structural engine, operates independently of any editor, and bridges to Git repositories.

---

## Architecture

Zwirl separates local capture, durable storage, merging, synchronization, access control, and collaboration into modular C++20 libraries:

```
Editors, CLI, TypeScript SDK, CodeSync Connector
          |  files + local IPC (Windows Named Pipe / Unix Domain Socket)
    Zwirl Agent (capture -> store -> journal -> snapshot -> merge -> sync)
          |  HTTP/1.1 + Bearer auth
    Zwirl Hub (zwirl-hub: objects, snapshots, gapless event log, CAS heads)
          |
    Git Bridge, Landing Gate, Webhooks
```

| Module | Path | Responsibility |
| --- | --- | --- |
| `core` | `src/core` | RFC 9562 UUIDv7 identifiers, BLAKE3 (`b3:...`) hashing, `TreeObject`, `SnapshotRecord`, explicit `Result<T>` errors |
| `store` | `src/store` | zstd-compressed content-addressed `ObjectStore` with temp-write/fsync/rename durability, SQLite WAL (`synchronous = FULL`) `MetaDb`, gear-hash `FastCdcChunker`, garbage collection |
| `capture` | `src/capture` | `efsw` file watcher (30 ms quiet / 500 ms max debounce), `.zwirlignore` rules, symlink-safe scanner, `SecretScanner`, user-configured `HookRunner` |
| `merge` | `src/merge` | Three-way tree merge by `file_id`, LCS three-way line merge, and `tree-sitter` GumTree + 3DM structural merger (JSON, Java, TypeScript, Python) |
| `agent` | `src/agent` | `WorkspaceAgent` (20 ms grouped commits, 5 s idle checkpoints, rename similarity matching, workspaces, `restore`, `undo`, `annotate`, `bisect`), `IpcServer` / `IpcClient` |
| `sync` | `src/sync` | `LocalHub`, `HttpSyncHub`, `SyncEngine` (CAS multi-device sync, `fetch`, `review` with lexical interference check, full/selective `pull`, `land` gate), `ReviewManager`, `NotificationManager` |
| `security` | `src/security` | 11-role RBAC (`AccessController`, explicit deny wins), 72-hour `OfflineLease`, BLAKE3 hash-chained `AuditLog` |
| `git` | `src/git` | `GitBridge` bidirectional export/import preserving `Zwirl-Change-Id` commit trailers |
| `hub` | `src/hub` | Standalone `zwirl-hub` HTTP/1.1 server and 27-table SQL schema (`src/hub/sql/hub_schema.sql`) |
| `cli` | `src/cli` | `zwirl` command-line interface with `--json` output |
| `sdk` | `sdk/typescript` | `@zwirl/sdk` TypeScript client and CodeSync connector (`as(actor)`, `reportWrite`) |

---

## Prerequisites

- **C++20 compiler**: GCC 13+ (WinLibs MinGW-w64 on Windows), Clang 16+, or MSVC 19.34+
- **CMake** >= 3.24 and **Ninja**
- **vcpkg** with `VCPKG_ROOT` set
- **Git** (used by `FetchContent` for tree-sitter grammars and by `GitBridge`)
- **Node.js** >= 20 (optional, for `sdk/typescript`)

### Dependencies (managed by `vcpkg.json`)

- `blake3`, `zstd`, `sqlite3`, `efsw`, `cli11`, `spdlog`, `nlohmann-json`, `tomlplusplus`, `tree-sitter`, `gtest`
- Tree-sitter grammars fetched via CMake `FetchContent`: `tree-sitter-json`, `tree-sitter-java`, `tree-sitter-typescript`, `tree-sitter-python`

---

## Building and Testing

### Windows (WinLibs MinGW-w64)

```powershell
# Load VCPKG_ROOT and toolchain paths for the current session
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

## CLI Usage

All `zwirl` commands accept `--json` for machine-readable output and `-C <path>` to target a project directory.

### Project Initialization and Capture

```bash
zwirl init --owner alice
zwirl watch                      # Starts file watcher + local IPC server
zwirl status --json
zwirl doctor                     # Verifies SQLite integrity and BLAKE3 object hashes
```

### Snapshots and Workspaces

```bash
zwirl save "Implement payment validation"
zwirl start feature-payments
zwirl switch main
zwirl log -n 20
zwirl diff
zwirl restore <snapshot-hash> [file]
zwirl undo
```

### Collaboration, Sync, and Landing

```bash
# Start a networked hub
zwirl-hub --host 127.0.0.1 --port 7432 --data-dir ./hub-data --token dev-secret

# Sync, fetch, review, pull, and land
zwirl --hub http://127.0.0.1:7432 --token dev-secret share
zwirl --hub http://127.0.0.1:7432 --token dev-secret fetch <workspace-uuid>
zwirl review <snapshot-hash>
zwirl --hub http://127.0.0.1:7432 --token dev-secret pull <snapshot-hash> --base <base-hash>
zwirl --hub http://127.0.0.1:7432 --token dev-secret land --check "ctest --preset default"
zwirl conflicts
zwirl resolve <conflict-uuid> ours
```

### History, Git Bridge, Environments, and Maintenance

```bash
zwirl annotate src/main.cpp
zwirl tag v0.1.0
zwirl bisect --good <good-hash> --bad <bad-hash> --run "ctest"
zwirl connect ./export-git-repo --mode export
zwirl env
zwirl gc
```

---

## Design Guarantees

1. **Durability order**: Objects are written to `.zwirl/tmp/`, flushed (`_commit` / `fsync`), and atomically renamed into `.zwirl/objects/<ab>/<rest>` before SQLite commits the journal and file view under `PRAGMA journal_mode = WAL` and `PRAGMA synchronous = FULL`.
2. **Conservative merging**: Three-way tree and line merges never discard conflicting inputs. When structural merge (`tree-sitter` GumTree + 3DM) detects duplicate signatures, syntax errors, oversized files (> 1 MB), or round-trip verification failures, it falls back cleanly to a structured conflict record.
3. **Security**: Secrets are scanned before upload; the hub rejects path traversal (`..` and absolute paths), verifies BLAKE3 digests on every object upload, and logs every RBAC decision to a BLAKE3 hash-chained audit log.

---

## License

Zwirl is licensed under the [Apache License, Version 2.0](LICENSE).
