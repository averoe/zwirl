# Design Document: Persistent Event Log System

## Overview

This design extends Zwirl with a Redis+Kafka-like persistence system that provides fast in-memory caching, durable append-only event logging, and user-specific state branching. The system combines three key layers: (1) an in-memory cache (Redis-like) for fast access to recent state, (2) an append-only event log (Kafka-like) for durability and replay, and (3) a state graph tree enabling user-specific branching with individual checkpoints. The system supports offline-first operation, browser-based editor persistence using IndexedDB/localStorage, and seamless integration with Zwirl's existing snapshot/workspace VCS infrastructure.

The design maintains Zwirl's durability guarantees (fsync-before-commit), extends the existing `JournalEvent` system into a full event log with replay capabilities, and introduces a new `EventCache` layer that sits between the workspace agent and the metadata database. User state branching leverages the existing workspace/snapshot graph while adding fine-grained checkpoint management per user.

## Architecture

```mermaid
graph TD
    subgraph Browser Environment
        Editor[Browser Editor]
        IndexedDB[(IndexedDB)]
        LocalStorage[(localStorage)]
        CacheAPI[(Cache API)]
    end
    
    subgraph Zwirl Agent Process
        Agent[WorkspaceAgent]
        EventCache[EventCache<br/>Redis-like Layer]
        EventLog[EventLog<br/>Kafka-like Layer]
        MetaDB[(SQLite MetaDB)]
        ObjectStore[(Content-Addressed<br/>Object Store)]
    end
    
    subgraph State Graph Tree
        MainState[Main State<br/>Workspace]
        UserState1[User State 1<br/>Checkpoint Branch]
        UserState2[User State 2<br/>Checkpoint Branch]
        Checkpoint1[Checkpoint A]
        Checkpoint2[Checkpoint B]
    end
    
    Editor -->|IPC/HTTP| Agent
    Editor -.->|Offline Cache| IndexedDB
    Editor -.->|Config/Tokens| LocalStorage
    Editor -.->|Assets/Blobs| CacheAPI
    
    Agent --> EventCache
    EventCache --> EventLog
    EventLog --> MetaDB
    Agent --> ObjectStore
    
    MainState -->|fork_user_state| UserState1
    MainState -->|fork_user_state| UserState2
    UserState1 --> Checkpoint1
    UserState1 --> Checkpoint2
    UserState2 --> Checkpoint1
    
    EventCache -.->|sync| IndexedDB
    EventLog -.->|replay events| EventCache
```

### Key Architectural Decisions

1. **Layered Persistence**: EventCache (memory) → EventLog (append-only) → MetaDB (durable storage)
2. **Event Sourcing**: All state changes are captured as events that can be replayed
3. **State Graph Tree**: Extends existing workspace branching with user-specific checkpoint trees
4. **Browser-Native Storage**: IndexedDB for structured data, localStorage for config, Cache API for blobs
5. **Backward Compatibility**: Builds on existing `JournalEvent`, `WorkspaceRecord`, and `SnapshotRecord` types

## Sequence Diagrams

### Event Write Path

```mermaid
sequenceDiagram
    participant Editor
    participant Agent
    participant Cache as EventCache
    participant Log as EventLog
    participant DB as MetaDB
    participant Store as ObjectStore
    
    Editor->>Agent: file modified (IPC)
    Agent->>Cache: append(event)
    Cache->>Cache: write to in-memory LRU
    Cache->>Log: append_event(event)
    Log->>Log: write to append buffer
    
    Note over Log: 20ms grouped commit window
    
    Log->>Store: flush objects (fsync)
    Store-->>Log: objects durable
    Log->>DB: INSERT journal event (WAL)
    DB->>DB: COMMIT (synchronous=FULL)
    DB-->>Log: event persisted
    Log-->>Cache: ack
    Cache-->>Agent: event committed
    Agent-->>Editor: ack (seq number)
```

### Event Replay Path

```mermaid
sequenceDiagram
    participant Agent
    participant Cache as EventCache
    participant Log as EventLog
    participant DB as MetaDB
    
    Agent->>Cache: load_state_from_checkpoint(checkpoint_id)
    Cache->>Log: replay_events(from_seq, to_seq)
    Log->>DB: SELECT events WHERE seq BETWEEN ? AND ?
    DB-->>Log: event batch
    
    loop For each event
        Log->>Cache: apply_event(event)
        Cache->>Cache: update in-memory state
    end
    
    Log-->>Cache: replay complete
    Cache-->>Agent: state loaded
```

### User State Branching

```mermaid
sequenceDiagram
    participant User
    participant Agent
    participant StateTree as StateGraphTree
    participant Cache as EventCache
    
    User->>Agent: fork_user_state("alice")
    Agent->>StateTree: create_user_branch(main_state, "alice")
    StateTree->>StateTree: clone workspace metadata
    StateTree->>Cache: fork_cache_state(parent_state)
    Cache->>Cache: copy relevant cache entries
    StateTree-->>Agent: UserStateRecord
    Agent-->>User: user_state_id
    
    User->>Agent: create_user_checkpoint("alice-checkpoint-1")
    Agent->>StateTree: create_checkpoint(user_state_id, msg)
    StateTree->>Cache: snapshot_cache_state()
    Cache-->>StateTree: checkpoint metadata
    StateTree->>Agent: persist checkpoint
    Agent-->>User: checkpoint_id
```

### Browser Editor Synchronization

```mermaid
sequenceDiagram
    participant Editor
    participant IndexedDB
    participant Agent
    participant EventLog
    
    Editor->>Agent: connect (HTTP/WebSocket)
    
    alt Online Mode
        Editor->>Agent: file_modified(path, content)
        Agent->>EventLog: append_event
        EventLog-->>Agent: event_seq
        Agent-->>Editor: ack(event_seq)
        Editor->>IndexedDB: cache_event(event_seq, event)
    else Offline Mode
        Editor->>IndexedDB: queue_event(pending, event)
        Note over Editor: Continue editing offline
    end
    
    Editor->>Agent: reconnect()
    Editor->>IndexedDB: get_pending_events()
    IndexedDB-->>Editor: pending_events[]
    
    loop For each pending event
        Editor->>Agent: replay_event(event)
        Agent->>EventLog: append_event
        EventLog-->>Agent: event_seq
        Editor->>IndexedDB: mark_synced(event, event_seq)
    end
```

## Components and Interfaces

### Component 1: EventCache

**Purpose**: In-memory cache layer (Redis-like) providing fast access to recent events, file state, and workspace metadata

**Interface**:
```cpp
namespace zwirl::eventlog {

struct CacheEntry {
    core::UuidV7 key;
    std::vector<std::byte> value;
    std::chrono::system_clock::time_point expires_at;
    std::size_t size_bytes;
};

struct CacheStats {
    std::size_t total_entries{0};
    std::size_t total_bytes{0};
    std::size_t hits{0};
    std::size_t misses{0};
    std::size_t evictions{0};
};

class EventCache {
public:
    explicit EventCache(std::size_t max_bytes = 64 * 1024 * 1024); // 64MB default
    
    // Core cache operations (Redis-like)
    [[nodiscard]] core::Result<void> set(
        const core::UuidV7& key,
        std::span<const std::byte> value,
        std::optional<std::chrono::seconds> ttl = std::nullopt);
    
    [[nodiscard]] core::Result<std::vector<std::byte>> get(const core::UuidV7& key);
    
    [[nodiscard]] bool exists(const core::UuidV7& key) const noexcept;
    
    [[nodiscard]] core::Result<void> del(const core::UuidV7& key);
    
    [[nodiscard]] core::Result<void> expire(
        const core::UuidV7& key, std::chrono::seconds ttl);
    
    // Event-specific operations
    [[nodiscard]] core::Result<void> cache_event(const core::JournalEvent& event);
    
    [[nodiscard]] core::Result<std::vector<core::JournalEvent>> get_events(
        std::uint64_t from_seq, std::uint64_t to_seq);
    
    // File state caching
    [[nodiscard]] core::Result<void> cache_file_state(
        const core::UuidV7& workspace_id,
        const core::FileEntry& file);
    
    [[nodiscard]] core::Result<std::optional<core::FileEntry>> get_cached_file(
        const core::UuidV7& workspace_id,
        std::string_view path);
    
    // State snapshot for user checkpoints
    [[nodiscard]] core::Result<core::Blake3Hash> snapshot_cache_state(
        const core::UuidV7& user_state_id);
    
    [[nodiscard]] core::Result<void> restore_cache_state(
        const core::Blake3Hash& snapshot_id);
    
    // Cache management
    [[nodiscard]] CacheStats stats() const noexcept;
    
    void clear() noexcept;
    
    [[nodiscard]] core::Result<void> flush_to_disk(const std::filesystem::path& cache_file);
    
    [[nodiscard]] core::Result<void> load_from_disk(const std::filesystem::path& cache_file);
    
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace zwirl::eventlog
```

**Responsibilities**:
- Maintain LRU cache of recent events (default 10,000 events or 64MB)
- Cache file state for fast workspace queries
- Provide sub-millisecond access to hot data
- Handle cache eviction with LRU policy
- Support TTL-based expiration
- Snapshot and restore cache state for user checkpoints
- Persist cache to disk for fast agent restart

**Data Structures**:
- LRU doubly-linked list with hash map for O(1) access
- Separate event ring buffer (circular array) for sequential event access
- File path → FileEntry map per workspace
- TTL priority queue for expiration

### Component 2: EventLog

**Purpose**: Append-only event log (Kafka-like) providing durable, ordered, replayable event stream

**Interface**:
```cpp
namespace zwirl::eventlog {

struct LogSegment {
    std::uint64_t base_seq{0};
    std::uint64_t last_seq{0};
    std::filesystem::path file_path;
    std::size_t size_bytes{0};
    std::chrono::system_clock::time_point created_at;
};

struct ReplayOptions {
    std::uint64_t from_seq{0};
    std::optional<std::uint64_t> to_seq;
    std::optional<core::UuidV7> workspace_filter;
    std::optional<core::EventType> type_filter;
    std::size_t batch_size{1000};
};

struct EventLogStats {
    std::uint64_t total_events{0};
    std::uint64_t total_bytes{0};
    std::size_t active_segments{0};
    std::uint64_t oldest_seq{0};
    std::uint64_t newest_seq{0};
};

class EventLog {
public:
    explicit EventLog(
        std::filesystem::path log_dir,
        std::size_t segment_size = 64 * 1024 * 1024); // 64MB segments
    
    [[nodiscard]] core::Result<void> open();
    
    // Append events (Kafka-like producer)
    [[nodiscard]] core::Result<std::uint64_t> append_event(
        const core::JournalEvent& event);
    
    [[nodiscard]] core::Result<std::vector<std::uint64_t>> append_batch(
        std::span<const core::JournalEvent> events);
    
    // Read events (Kafka-like consumer)
    [[nodiscard]] core::Result<std::optional<core::JournalEvent>> read_event(
        std::uint64_t seq);
    
    [[nodiscard]] core::Result<std::vector<core::JournalEvent>> read_range(
        std::uint64_t from_seq, std::uint64_t to_seq);
    
    // Event replay
    [[nodiscard]] core::Result<void> replay_events(
        const ReplayOptions& options,
        std::function<bool(const core::JournalEvent&)> callback);
    
    // Segment management
    [[nodiscard]] core::Result<void> rotate_segment();
    
    [[nodiscard]] core::Result<std::size_t> compact(
        std::uint64_t before_seq,
        std::optional<std::filesystem::path> archive_dir = std::nullopt);
    
    [[nodiscard]] EventLogStats stats() const noexcept;
    
    [[nodiscard]] std::vector<LogSegment> list_segments() const;
    
    // Durability control
    void flush() noexcept;
    
    void set_sync_policy(bool fsync_every_write) noexcept;
    
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace zwirl::eventlog
```

**Responsibilities**:
- Append events to log files in sequential order
- Assign monotonic sequence numbers
- Segment log files (default 64MB per segment)
- Provide fast sequential reads for replay
- Support log compaction (remove events before watermark)
- Guarantee durability with fsync-before-commit
- Enable point-in-time recovery

**File Format**:
- Log directory: `.zwirl/eventlog/`
- Segment files: `00000000000000000001.log`, `00000000000000000002.log`, ...
- Each segment: header (magic, version, base_seq) + records (length + event_bytes)
- Index files: `00000000000000000001.idx` (seq → file offset mapping)

### Component 3: StateGraphTree

**Purpose**: Manages user-specific state branching with checkpoint trees extending the workspace graph

**Interface**:
```cpp
namespace zwirl::eventlog {

struct UserStateRecord {
    core::UuidV7 id;
    core::UuidV7 parent_workspace_id;
    std::string owner;
    std::optional<core::Blake3Hash> checkpoint_head;
    std::optional<core::Blake3Hash> cache_snapshot;
    std::uint64_t forked_at_seq{0};
    std::string state{"active"};
};

struct UserCheckpoint {
    core::Blake3Hash id;
    core::UuidV7 user_state_id;
    std::string message;
    std::uint64_t event_seq{0};
    std::optional<core::Blake3Hash> cache_snapshot;
    std::vector<core::Blake3Hash> parents;
    std::chrono::system_clock::time_point created_at;
};

struct StateGraphNode {
    enum class NodeType { MainWorkspace, UserState, Checkpoint };
    
    core::Blake3Hash id;
    NodeType type;
    std::vector<core::Blake3Hash> parents;
    std::vector<core::Blake3Hash> children;
    std::string owner;
    std::optional<std::uint64_t> event_seq;
};

class StateGraphTree {
public:
    explicit StateGraphTree(agent::WorkspaceAgent& agent);
    
    // User state management
    [[nodiscard]] core::Result<UserStateRecord> fork_user_state(
        const core::UuidV7& parent_workspace_id,
        std::string owner);
    
    [[nodiscard]] core::Result<UserStateRecord> get_user_state(
        const core::UuidV7& user_state_id);
    
    [[nodiscard]] core::Result<std::vector<UserStateRecord>> list_user_states(
        const core::UuidV7& parent_workspace_id);
    
    // User checkpoint management
    [[nodiscard]] core::Result<UserCheckpoint> create_user_checkpoint(
        const core::UuidV7& user_state_id,
        std::string message,
        std::optional<core::Blake3Hash> cache_snapshot = std::nullopt);
    
    [[nodiscard]] core::Result<UserCheckpoint> load_user_checkpoint(
        const core::Blake3Hash& checkpoint_id);
    
    [[nodiscard]] core::Result<std::vector<UserCheckpoint>> list_user_checkpoints(
        const core::UuidV7& user_state_id);
    
    // Graph traversal
    [[nodiscard]] core::Result<std::vector<StateGraphNode>> get_state_graph(
        const core::UuidV7& root_workspace_id);
    
    [[nodiscard]] core::Result<std::vector<core::Blake3Hash>> find_path(
        const core::Blake3Hash& from_id,
        const core::Blake3Hash& to_id);
    
    // State merging (merge user checkpoint back to main workspace)
    [[nodiscard]] core::Result<core::SnapshotRecord> merge_user_checkpoint(
        const core::Blake3Hash& checkpoint_id,
        const core::UuidV7& target_workspace_id);
    
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace zwirl::eventlog
```

**Responsibilities**:
- Create user-specific state branches from main workspace
- Manage user checkpoint lifecycle
- Build and query state graph tree
- Support merging user checkpoints back to main line
- Integrate with existing workspace/snapshot graph

### Component 4: BrowserStorageAdapter

**Purpose**: Browser-side persistence using IndexedDB, localStorage, and Cache API for offline editor support

**Interface**:
```cpp
// TypeScript interface (for browser SDK)
namespace ZwirlBrowser {

export interface BrowserStorageAdapter {
  // IndexedDB operations (structured data, events, file metadata)
  async cacheEvent(event: JournalEvent): Promise<void>;
  async getCachedEvents(fromSeq: number, toSeq: number): Promise<JournalEvent[]>;
  async getPendingEvents(): Promise<JournalEvent[]>;
  async markEventSynced(localId: string, remoteSeq: number): Promise<void>;
  
  async cacheFileMetadata(workspace: string, path: string, metadata: FileMetadata): Promise<void>;
  async getCachedFileMetadata(workspace: string, path: string): Promise<FileMetadata | null>;
  
  // localStorage operations (config, tokens, user preferences)
  setConfig(key: string, value: string): void;
  getConfig(key: string): string | null;
  removeConfig(key: string): void;
  
  setToken(token: string): void;
  getToken(): string | null;
  clearToken(): void;
  
  // Cache API operations (file content blobs)
  async cacheFileContent(path: string, content: Blob): Promise<void>;
  async getCachedFileContent(path: string): Promise<Blob | null>;
  async evictFileContent(path: string): Promise<void>;
  
  // Synchronization
  async syncWithAgent(agentUrl: string): Promise<SyncResult>;
  async reconcilePendingEvents(agentUrl: string): Promise<number>;
  
  // Storage management
  async getStorageQuota(): Promise<StorageEstimate>;
  async clearCache(): Promise<void>;
}

export interface JournalEvent {
  eventId: string;
  projectId: string;
  workspaceId: string;
  deviceId: string;
  actorIds: string[];
  seq: number;
  type: EventType;
  schema: number;
  objects: string[];
  payloadJson: string;
  localOnly?: boolean;
  pendingSince?: Date;
}

export interface FileMetadata {
  fileId: string;
  path: string;
  hash: string;
  size: number;
  mtimeNs: number;
  mode: number;
}

export interface SyncResult {
  synced: boolean;
  eventsUploaded: number;
  eventsDownloaded: number;
  conflicts: string[];
}

}  // namespace ZwirlBrowser
```

**Responsibilities**:
- Store events in IndexedDB for offline replay
- Cache file metadata for fast UI rendering
- Store user tokens and config in localStorage
- Cache file content blobs in Cache API
- Queue events when offline
- Reconcile pending events on reconnect
- Manage storage quota

**Storage Schema**:

**IndexedDB Database**: `zwirl_cache`
- Object Store: `events` (keyPath: `eventId`, indexes: `seq`, `workspaceId`, `type`)
- Object Store: `file_metadata` (keyPath: `[workspaceId, path]`)
- Object Store: `pending_events` (keyPath: `localId`, index: `createdAt`)

**localStorage Keys**:
- `zwirl.token`: Bearer token
- `zwirl.config.agentUrl`: Agent IPC/HTTP endpoint
- `zwirl.config.workspaceId`: Active workspace ID
- `zwirl.config.deviceId`: Browser client device ID

**Cache API Cache Names**:
- `zwirl-file-content-v1`: File content blobs (evict LRU when quota exceeded)

## Data Models

### Model 1: CachedEvent

```cpp
struct CachedEvent {
    core::JournalEvent event;
    bool in_memory{true};
    std::chrono::system_clock::time_point cached_at;
    std::optional<std::chrono::system_clock::time_point> expires_at;
};
```

**Validation Rules**:
- `event.seq` must be monotonically increasing within a device
- `event.project_id` and `event.workspace_id` must be valid UUIDv7
- `cached_at` must be ≤ current time
- `expires_at`, if set, must be > `cached_at`

### Model 2: LogSegmentHeader

```cpp
struct LogSegmentHeader {
    std::uint32_t magic{0x5A574C47};  // "ZWLG" (Zwirl Log)
    std::uint16_t version{1};
    std::uint64_t base_seq{0};
    std::uint64_t record_count{0};
    std::uint32_t checksum{0};  // CRC32 of header
};
```

**Validation Rules**:
- `magic` must equal `0x5A574C47`
- `version` must be supported (currently only version 1)
- `base_seq` must align with previous segment's `last_seq + 1`
- `checksum` must match computed CRC32

### Model 3: LogRecord

```cpp
struct LogRecord {
    std::uint32_t length{0};  // Length of event_bytes
    std::uint32_t checksum{0};  // CRC32 of event_bytes
    std::vector<std::byte> event_bytes;  // Serialized JournalEvent
};
```

**Validation Rules**:
- `length` must equal `event_bytes.size()`
- `length` must be > 0 and < 10MB (sanity limit)
- `checksum` must match computed CRC32 of `event_bytes`
- `event_bytes` must deserialize to valid `JournalEvent`

### Model 4: UserStateCheckpoint

```cpp
struct UserStateCheckpoint {
    core::Blake3Hash id;
    core::UuidV7 user_state_id;
    std::string message;
    std::uint64_t event_seq{0};
    std::optional<core::Blake3Hash> cache_snapshot_id;
    std::optional<core::Blake3Hash> tree_snapshot_id;
    std::vector<core::Blake3Hash> parents;
    std::chrono::system_clock::time_point created_at;
    std::string owner;
};
```

**Validation Rules**:
- `id` must be BLAKE3 hash of serialized checkpoint body
- `user_state_id` must reference valid UserStateRecord
- `message` must be non-empty and ≤ 10KB
- `event_seq` must be valid sequence in EventLog
- `cache_snapshot_id`, if set, must reference valid cache snapshot in ObjectStore
- `tree_snapshot_id`, if set, must reference valid TreeObject in ObjectStore
- `created_at` must be ≤ current time
- `owner` must be non-empty and ≤ 255 chars

## Algorithmic Pseudocode

### Main Event Append Algorithm

```cpp
ALGORITHM appendEventWithCache(event: JournalEvent) -> Result<uint64_t>
INPUT: event of type JournalEvent
OUTPUT: assigned sequence number

PRECONDITIONS:
  - event is well-formed (valid UUIDs, non-empty payload)
  - EventLog is open and writable
  - EventCache is initialized

POSTCONDITIONS:
  - event is durably persisted to EventLog and MetaDB
  - event is cached in EventCache
  - returns sequence number assigned to event

BEGIN
  // Step 1: Assign sequence number
  seq ← eventLog.nextSequence()
  event.seq ← seq
  
  // Step 2: Cache event immediately (write-through)
  result ← eventCache.cacheEvent(event)
  IF result.isError() THEN
    RETURN Error("Failed to cache event: " + result.error())
  END IF
  
  // Step 3: Append to log's in-memory buffer
  eventLog.appendBuffer.push(event)
  
  // Step 4: Check if 20ms commit window expired
  IF (now() - lastCommitTime) >= 20ms THEN
    CALL flushAndCommitEvents()
  END IF
  
  RETURN Success(seq)
END

ALGORITHM flushAndCommitEvents() -> Result<void>
PRECONDITIONS:
  - eventLog.appendBuffer contains ≥ 1 events
  - ObjectStore and MetaDB are open

POSTCONDITIONS:
  - all buffered events are durably persisted
  - appendBuffer is cleared
  - lastCommitTime is updated

BEGIN
  batch ← eventLog.appendBuffer
  eventLog.appendBuffer.clear()
  
  // Step 1: Flush all referenced objects to disk (fsync)
  FOR EACH event IN batch DO
    FOR EACH objHash IN event.objects DO
      IF NOT objectStore.exists(objHash) THEN
        RETURN Error("Missing object: " + objHash)
      END IF
      
      CALL objectStore.ensureFlushed(objHash)
    END FOR
  END FOR
  
  // Step 2: Write events to log segment
  FOR EACH event IN batch DO
    CALL eventLog.writeRecord(event)
  END FOR
  
  CALL eventLog.fsync()
  
  // Step 3: Commit to MetaDB (SQLite WAL + synchronous=FULL)
  CALL metaDb.beginTransaction()
  
  FOR EACH event IN batch DO
    CALL metaDb.insertJournalEvent(event)
  END FOR
  
  CALL metaDb.commit()
  
  // Step 4: Update last commit timestamp
  lastCommitTime ← now()
  
  RETURN Success()
END
```

**Loop Invariants**:
- All objects referenced by flushed events exist and are durable
- Event sequence numbers are strictly increasing
- appendBuffer contains only unflushed events

### Event Replay Algorithm

```cpp
ALGORITHM replayEventsToCache(options: ReplayOptions) -> Result<void>
INPUT: options containing from_seq, to_seq, filters
OUTPUT: cache state restored from event log

PRECONDITIONS:
  - eventLog contains events in range [from_seq, to_seq]
  - eventCache is initialized (may be empty)

POSTCONDITIONS:
  - eventCache contains state reconstructed from replayed events
  - file state matches state at to_seq
  - all workspace metadata is consistent

BEGIN
  fromSeq ← options.from_seq
  toSeq ← options.to_seq OR eventLog.latestSeq()
  
  ASSERT fromSeq <= toSeq
  
  // Step 1: Clear cache if full replay
  IF fromSeq = 0 THEN
    eventCache.clear()
  END IF
  
  // Step 2: Read events in batches
  currentSeq ← fromSeq
  
  WHILE currentSeq <= toSeq DO
    batchEndSeq ← min(currentSeq + 1000, toSeq)
    
    events ← eventLog.readRange(currentSeq, batchEndSeq)
    
    // Step 3: Apply events to cache
    FOR EACH event IN events DO
      ASSERT event.seq >= currentSeq  // Monotonic sequence
      
      // Apply workspace-specific filters
      IF options.workspace_filter IS SET THEN
        IF event.workspace_id ≠ options.workspace_filter THEN
          CONTINUE
        END IF
      END IF
      
      // Apply type filters
      IF options.type_filter IS SET THEN
        IF event.type ≠ options.type_filter THEN
          CONTINUE
        END IF
      END IF
      
      // Apply event to cache state
      CALL applyCachedEvent(event)
      
      currentSeq ← event.seq
    END FOR
    
    currentSeq ← batchEndSeq + 1
  END WHILE
  
  RETURN Success()
END

ALGORITHM applyCachedEvent(event: JournalEvent) -> void
INPUT: event to apply to cache
OUTPUT: cache state updated

BEGIN
  MATCH event.type WITH
    CASE FileCreated, FileModified:
      fileEntry ← deserialize(event.payload_json)
      eventCache.cacheFileState(event.workspace_id, fileEntry)
      
    CASE FileDeleted:
      path ← deserialize(event.payload_json).path
      eventCache.deleteCachedFile(event.workspace_id, path)
      
    CASE CheckpointCreated:
      checkpoint ← deserialize(event.payload_json)
      eventCache.cacheCheckpoint(checkpoint)
      
    CASE ChangeSaved:
      change ← deserialize(event.payload_json)
      eventCache.cacheChange(change)
      
    // ... other event types
  END MATCH
  
  // Always cache the event itself
  eventCache.cacheEvent(event)
END
```

**Loop Invariants**:
- currentSeq <= toSeq + 1
- All events with seq < currentSeq have been applied to cache
- Event sequence numbers are strictly monotonic within batch

### User State Fork Algorithm

```cpp
ALGORITHM forkUserState(parentWorkspaceId: UuidV7, owner: String) -> Result<UserStateRecord>
INPUT: parent workspace ID and owner name
OUTPUT: new user state record

PRECONDITIONS:
  - parentWorkspaceId references valid workspace
  - owner is non-empty string

POSTCONDITIONS:
  - new UserStateRecord is created and persisted
  - cache state is forked from parent
  - user state is linked to parent workspace in graph

BEGIN
  // Step 1: Validate parent workspace exists
  parentWorkspace ← metaDb.getWorkspace(parentWorkspaceId)
  IF parentWorkspace IS NULL THEN
    RETURN Error("Parent workspace not found")
  END IF
  
  // Step 2: Create new user state record
  userStateId ← generateUuidV7()
  currentSeq ← eventLog.latestSeq()
  
  userState ← UserStateRecord {
    id: userStateId,
    parent_workspace_id: parentWorkspaceId,
    owner: owner,
    checkpoint_head: NULL,
    cache_snapshot: NULL,
    forked_at_seq: currentSeq,
    state: "active"
  }
  
  // Step 3: Fork cache state
  parentCacheSnapshot ← eventCache.snapshotCacheState(parentWorkspaceId)
  userState.cache_snapshot ← parentCacheSnapshot
  
  // Step 4: Persist user state
  CALL metaDb.insertUserState(userState)
  
  // Step 5: Create fork event
  forkEvent ← JournalEvent {
    event_id: generateUuidV7(),
    project_id: config.project_id,
    workspace_id: parentWorkspaceId,
    device_id: config.device_id,
    actor_ids: [owner],
    seq: 0,  // Will be assigned in append
    type: UserStateFork,
    payload_json: serialize(userState)
  }
  
  CALL appendEventWithCache(forkEvent)
  
  RETURN Success(userState)
END
```

**Preconditions**:
- Parent workspace exists and is accessible
- Owner has permission to fork state

**Postconditions**:
- User state is fully initialized and persisted
- Fork event is in event log
- Parent workspace remains unchanged

### User Checkpoint Creation Algorithm

```cpp
ALGORITHM createUserCheckpoint(userStateId: UuidV7, message: String) -> Result<UserCheckpoint>
INPUT: user state ID and checkpoint message
OUTPUT: new checkpoint record

PRECONDITIONS:
  - userStateId references valid user state
  - message is non-empty

POSTCONDITIONS:
  - checkpoint is created and persisted
  - cache state is snapshotted
  - checkpoint is linked in user state graph

BEGIN
  // Step 1: Validate user state
  userState ← metaDb.getUserState(userStateId)
  IF userState IS NULL THEN
    RETURN Error("User state not found")
  END IF
  
  // Step 2: Snapshot current cache state
  cacheSnapshotHash ← eventCache.snapshotCacheState(userStateId)
  
  // Step 3: Get current event sequence
  currentSeq ← eventLog.latestSeq()
  
  // Step 4: Determine parent checkpoints
  parents ← []
  IF userState.checkpoint_head IS NOT NULL THEN
    parents.append(userState.checkpoint_head)
  END IF
  
  // Step 5: Create checkpoint record
  checkpoint ← UserCheckpoint {
    id: NULL,  // Will be computed from hash
    user_state_id: userStateId,
    message: message,
    event_seq: currentSeq,
    cache_snapshot: cacheSnapshotHash,
    parents: parents,
    created_at: now(),
    owner: userState.owner
  }
  
  // Step 6: Compute checkpoint ID (BLAKE3 hash)
  checkpointBytes ← serializeCheckpoint(checkpoint)
  checkpointId ← blake3Hash(checkpointBytes)
  checkpoint.id ← checkpointId
  
  // Step 7: Persist checkpoint
  CALL metaDb.insertUserCheckpoint(checkpoint)
  
  // Step 8: Update user state head
  userState.checkpoint_head ← checkpointId
  CALL metaDb.updateUserState(userState)
  
  // Step 9: Create checkpoint event
  checkpointEvent ← JournalEvent {
    event_id: generateUuidV7(),
    project_id: config.project_id,
    workspace_id: userState.parent_workspace_id,
    device_id: config.device_id,
    actor_ids: [userState.owner],
    seq: 0,
    type: UserCheckpointCreated,
    payload_json: serialize(checkpoint)
  }
  
  CALL appendEventWithCache(checkpointEvent)
  
  RETURN Success(checkpoint)
END
```

**Preconditions**:
- User state is active
- Cache state is consistent

**Postconditions**:
- Checkpoint is immutable and content-addressed
- Cache snapshot is in object store
- User state head points to new checkpoint

### Browser Event Sync Algorithm

```cpp
ALGORITHM syncBrowserEvents(browserAdapter: BrowserStorageAdapter, agentUrl: String) -> Result<SyncResult>
INPUT: browser storage adapter and agent URL
OUTPUT: sync result with upload/download counts

PRECONDITIONS:
  - browser has network connection to agent
  - agent is reachable at agentUrl

POSTCONDITIONS:
  - all pending browser events are uploaded to agent
  - new events from agent are downloaded to browser
  - browser and agent event logs are consistent

BEGIN
  result ← SyncResult {
    synced: false,
    eventsUploaded: 0,
    eventsDownloaded: 0,
    conflicts: []
  }
  
  // Step 1: Get pending events from browser IndexedDB
  pendingEvents ← browserAdapter.getPendingEvents()
  
  // Step 2: Upload pending events to agent
  FOR EACH event IN pendingEvents DO
    response ← httpPost(agentUrl + "/events", event)
    
    IF response.isSuccess() THEN
      remoteSeq ← response.body.seq
      CALL browserAdapter.markEventSynced(event.localId, remoteSeq)
      result.eventsUploaded ← result.eventsUploaded + 1
    ELSE
      IF response.status = 409 THEN  // Conflict
        result.conflicts.append(event.eventId)
      ELSE
        RETURN Error("Failed to upload event: " + response.error)
      END IF
    END IF
  END FOR
  
  // Step 3: Download new events from agent
  lastSyncedSeq ← browserAdapter.getLastSyncedSeq()
  response ← httpGet(agentUrl + "/events?after=" + lastSyncedSeq)
  
  IF response.isSuccess() THEN
    newEvents ← response.body.events
    
    FOR EACH event IN newEvents DO
      CALL browserAdapter.cacheEvent(event)
      result.eventsDownloaded ← result.eventsDownloaded + 1
    END FOR
    
    CALL browserAdapter.setLastSyncedSeq(newEvents.last().seq)
  ELSE
    RETURN Error("Failed to download events: " + response.error)
  END IF
  
  // Step 4: Mark sync complete
  result.synced ← true
  
  RETURN Success(result)
END
```

**Loop Invariants**:
- All successfully uploaded events are marked synced in IndexedDB
- eventsUploaded count matches number of successful uploads
- Event sequence numbers remain monotonic

## Example Usage

### Example 1: Basic Event Logging

```cpp
// Initialize event log system
auto event_log = eventlog::EventLog(project_root / ".zwirl/eventlog");
auto event_cache = eventlog::EventCache(64 * 1024 * 1024);  // 64MB cache

auto result = event_log.open();
if (!result) {
    return result.error();
}

// Create and append an event
core::JournalEvent event{
    .event_id = core::UuidV7::generate(),
    .project_id = config.project_id,
    .workspace_id = active_workspace.id,
    .device_id = config.device_id,
    .actor_ids = {"alice"},
    .seq = 0,  // Assigned by append
    .type = core::EventType::FileModified,
    .schema = 1,
    .objects = {file_hash},
    .payload_json = R"({"path": "src/main.cpp", "size": 1024})"
};

auto seq_result = event_log.append_event(event);
if (!seq_result) {
    return seq_result.error();
}

// Cache the event for fast access
auto cache_result = event_cache.cache_event(event);
```

### Example 2: Event Replay for State Recovery

```cpp
// Replay events from checkpoint to current state
auto checkpoint = db.get_snapshot(checkpoint_hash);
if (!checkpoint) {
    return checkpoint.error();
}

eventlog::ReplayOptions options{
    .from_seq = checkpoint_seq,
    .to_seq = event_log.stats().newest_seq,
    .workspace_filter = active_workspace.id,
    .batch_size = 1000
};

auto replay_result = event_log.replay_events(options, [&](const auto& event) {
    // Apply event to workspace state
    apply_event_to_workspace(event);
    return true;  // Continue replay
});

if (!replay_result) {
    return replay_result.error();
}
```

### Example 3: User State Branching

```cpp
// Fork user state from main workspace
auto state_tree = eventlog::StateGraphTree(agent);

auto user_state_result = state_tree.fork_user_state(
    main_workspace.id,
    "alice"
);

if (!user_state_result) {
    return user_state_result.error();
}

auto alice_state = user_state_result.value();

// Create user checkpoint
auto checkpoint_result = state_tree.create_user_checkpoint(
    alice_state.id,
    "Checkpoint before refactoring"
);

// Later: load checkpoint
auto load_result = state_tree.load_user_checkpoint(checkpoint_result.value().id);
```

### Example 4: Browser Editor with Offline Support

```typescript
// Browser TypeScript code
import { BrowserStorageAdapter } from '@zwirl/browser-sdk';

const storage = new BrowserStorageAdapter();

// Initialize connection to agent
const agentUrl = 'http://localhost:7432';

try {
    // Attempt online sync
    const syncResult = await storage.syncWithAgent(agentUrl);
    console.log(`Synced: ${syncResult.eventsUploaded} up, ${syncResult.eventsDownloaded} down`);
} catch (error) {
    // Agent offline - queue events locally
    console.log('Working offline, events queued');
}

// Editor modification
const event: JournalEvent = {
    eventId: crypto.randomUUID(),
    projectId: config.projectId,
    workspaceId: config.workspaceId,
    deviceId: config.deviceId,
    actorIds: ['alice'],
    seq: 0,
    type: 'FileModified',
    schema: 1,
    objects: [fileHash],
    payloadJson: JSON.stringify({ path: 'src/index.ts', size: 2048 }),
    localOnly: true,
    pendingSince: new Date()
};

// Cache locally (works offline)
await storage.cacheEvent(event);

// Later: reconcile when back online
navigator.onLine && await storage.reconcilePendingEvents(agentUrl);
```

### Example 5: Cache Snapshot for User Checkpoint

```cpp
// Snapshot cache state for user checkpoint
auto cache_snapshot_result = event_cache.snapshot_cache_state(user_state.id);
if (!cache_snapshot_result) {
    return cache_snapshot_result.error();
}

auto cache_snapshot_hash = cache_snapshot_result.value();

// Store snapshot in object store
auto snapshot_bytes = event_cache.serialize_cache_snapshot(cache_snapshot_hash);
auto store_result = object_store.put_bytes(snapshot_bytes);

// Later: restore cache from snapshot
auto restore_result = event_cache.restore_cache_state(cache_snapshot_hash);
```

## Correctness Properties

### Universal Quantification Properties

#### Property 1: Event Sequence Monotonicity
```cpp
// For all events in the log, sequence numbers are strictly increasing
∀ e1, e2 ∈ EventLog: 
    (e1.index < e2.index) ⟹ (e1.seq < e2.seq)

// Test assertion
for (size_t i = 1; i < events.size(); ++i) {
    assert(events[i].seq > events[i-1].seq);
}
```

#### Property 2: Cache-Log Consistency
```cpp
// For all events in cache, they exist in the log with same content
∀ e ∈ EventCache: 
    ∃ e' ∈ EventLog: (e.seq == e'.seq ∧ e.payload == e'.payload)

// Test assertion
auto cached_events = event_cache.get_events(0, latest_seq);
for (const auto& cached : cached_events) {
    auto logged = event_log.read_event(cached.seq);
    assert(logged.has_value());
    assert(logged->payload_json == cached.payload_json);
}
```

#### Property 3: Checkpoint Reachability
```cpp
// For all user checkpoints, there exists a path to parent workspace
∀ c ∈ UserCheckpoint: 
    ∃ path: StateGraphTree.find_path(c.user_state.parent_workspace, c.id).has_value()

// Test assertion
for (const auto& checkpoint : user_checkpoints) {
    auto user_state = db.get_user_state(checkpoint.user_state_id);
    auto path = state_tree.find_path(user_state->parent_workspace_id, checkpoint.id);
    assert(path.has_value());
}
```

#### Property 4: Durability Guarantee
```cpp
// For all committed events, they survive process restart
∀ e ∈ EventLog: 
    (e.committed == true) ⟹ (after_restart(EventLog.read_event(e.seq)) == e)

// Test assertion (requires restart)
auto events_before = event_log.read_range(0, 100);
// Simulate crash and restart
event_log.close();
event_log = EventLog(log_dir);
event_log.open();
auto events_after = event_log.read_range(0, 100);
assert(events_before == events_after);
```

#### Property 5: Browser Sync Idempotence
```cpp
// Syncing the same events multiple times produces same result
∀ events: 
    sync(events) == sync(sync(events))

// Test assertion
auto result1 = storage.syncWithAgent(agentUrl);
auto result2 = storage.syncWithAgent(agentUrl);
assert(result2.eventsUploaded == 0);  // No duplicates uploaded
```

## Error Handling

### Error Scenario 1: Event Log Corruption

**Condition**: Log segment file is corrupted (checksum mismatch)

**Response**:
- EventLog detects corruption during read
- Returns `Error::Corruption` with segment path and offset
- Logs error to audit log

**Recovery**:
- If uncorrupted segments exist before/after, skip corrupted segment
- If latest segment is corrupted, truncate at last good record
- If corruption is in middle segment, attempt to rebuild from cache + MetaDB
- Notify user to restore from backup if critical data lost

```cpp
auto read_result = event_log.read_event(seq);
if (!read_result) {
    if (read_result.error().kind == ErrorKind::Corruption) {
        // Attempt recovery
        auto recovery_result = event_log.recover_from_corruption(seq);
        if (!recovery_result) {
            // Alert user, suggest backup restore
            return Error::Unrecoverable("Log corruption, restore from backup");
        }
    }
}
```

### Error Scenario 2: Cache Eviction During Replay

**Condition**: EventCache runs out of space during replay

**Response**:
- EventCache evicts least-recently-used entries
- Continues replay with reduced cache size
- Logs warning about cache pressure

**Recovery**:
- Increase cache size if memory available
- If memory constrained, accept cache misses (fetch from log on demand)
- No data loss, only performance impact

```cpp
auto cache_result = event_cache.cache_event(event);
if (!cache_result) {
    if (cache_result.error().kind == ErrorKind::CacheFull) {
        // Evict LRU entries
        event_cache.evict_lru(1024);  // Evict 1KB
        // Retry
        cache_result = event_cache.cache_event(event);
    }
}
```

### Error Scenario 3: User Checkpoint Conflict

**Condition**: Two users create checkpoints with same ID (hash collision or race)

**Response**:
- MetaDB unique constraint on checkpoint ID fails INSERT
- Returns `Error::Conflict` with existing checkpoint details
- Event log records failed checkpoint attempt

**Recovery**:
- Retry checkpoint creation with new timestamp (changes hash)
- If collision persists (extremely unlikely with BLAKE3), generate new checkpoint ID explicitly
- Merge checkpoints if they represent identical state

```cpp
auto checkpoint_result = state_tree.create_user_checkpoint(user_state_id, message);
if (!checkpoint_result) {
    if (checkpoint_result.error().kind == ErrorKind::Conflict) {
        // Retry with explicit nonce
        auto retry_result = state_tree.create_user_checkpoint_with_nonce(
            user_state_id, message, generate_nonce());
        return retry_result;
    }
}
```

### Error Scenario 4: Browser Storage Quota Exceeded

**Condition**: IndexedDB quota exceeded when caching events offline

**Response**:
- BrowserStorageAdapter catches QuotaExceededError
- Attempts to evict old cached events (older than 7 days)
- If still insufficient, evicts cached file content from Cache API
- Returns `Error::QuotaExceeded` if cleanup fails

**Recovery**:
- Prompt user to free up browser storage
- Offer to sync pending events immediately (reduce queue)
- Fall back to localStorage for critical events (smaller quota)
- Disable offline caching until quota available

```typescript
try {
    await storage.cacheEvent(event);
} catch (error) {
    if (error.name === 'QuotaExceededError') {
        // Attempt cleanup
        await storage.evictOldEvents(7 * 24 * 60 * 60 * 1000);  // 7 days
        await storage.evictFileContent();
        
        // Retry
        try {
            await storage.cacheEvent(event);
        } catch (retryError) {
            // Prompt user
            showQuotaExceededDialog();
            // Queue event in memory only (lost on page refresh)
            inMemoryQueue.push(event);
        }
    }
}
```

### Error Scenario 5: Network Partition During Sync

**Condition**: Browser loses connection to agent mid-sync

**Response**:
- BrowserStorageAdapter detects network error
- Marks partially synced events as pending
- Rolls back any incomplete transactions in IndexedDB
- Sets `offline` flag in localStorage

**Recovery**:
- Automatically retry sync when connection restored (navigator.onLine event)
- Resume from last successfully synced event sequence
- Reconcile any conflicts detected after reconnection

```typescript
async syncWithAgent(agentUrl: string): Promise<SyncResult> {
    try {
        const result = await this.performSync(agentUrl);
        localStorage.setItem('zwirl.offline', 'false');
        return result;
    } catch (error) {
        if (error.name === 'NetworkError') {
            localStorage.setItem('zwirl.offline', 'true');
            
            // Listen for reconnection
            window.addEventListener('online', async () => {
                await this.syncWithAgent(agentUrl);
            });
            
            throw new Error('Offline mode: events queued for sync');
        }
        throw error;
    }
}
```

## Testing Strategy

### Unit Testing Approach

**Goal**: Verify individual component correctness in isolation

**Key Test Cases**:

1. **EventCache Tests**:
   - LRU eviction policy correctness
   - TTL expiration triggers
   - Cache hit/miss statistics accuracy
   - Snapshot/restore idempotence
   - Thread-safety under concurrent access

2. **EventLog Tests**:
   - Segment rotation at size boundary
   - Append durability (fsync verification)
   - Read consistency (what was written is read back)
   - Checksum validation on read
   - Recovery from corrupted segment

3. **StateGraphTree Tests**:
   - User state fork creates valid branch
   - Checkpoint parent/child links
   - Graph traversal finds all paths
   - Merge conflicts detected correctly

4. **BrowserStorageAdapter Tests** (Jest + IndexedDB mock):
   - Event caching to IndexedDB
   - Quota exceeded handling
   - Offline queue persistence
   - Sync reconciliation logic

**Test Framework**: Google Test (C++), Jest (TypeScript browser SDK)

**Coverage Goal**: >90% line coverage, 100% branch coverage for error paths

### Property-Based Testing Approach

**Goal**: Find edge cases and invariant violations through generative testing

**Property Test Library**: RapidCheck (C++), fast-check (TypeScript)

**Key Properties**:

1. **Event Sequence Monotonicity**:
   - Generate: Random sequence of append operations
   - Property: `∀ events: isSorted(events.map(e => e.seq))`

2. **Replay Determinism**:
   - Generate: Random event log
   - Property: `replay(log) == replay(replay(log))`

3. **Cache Consistency**:
   - Generate: Random mix of cache/evict/get operations
   - Property: `∀ key: cache.get(key).exists() ⟹ log.contains(key)`

4. **User Checkpoint Reachability**:
   - Generate: Random state fork/checkpoint graph
   - Property: `∀ checkpoint: pathExists(root, checkpoint)`

5. **Browser Sync Idempotence**:
   - Generate: Random event queue with duplicate syncs
   - Property: `sync(events) == sync(sync(events))`

**Execution**: Run 1000 random test cases per property, shrink failures to minimal counterexample

### Integration Testing Approach

**Goal**: Verify component interactions and end-to-end workflows

**Key Integration Tests**:

1. **End-to-End Event Flow**:
   - Write events → Cache → Log → MetaDB → Replay → Verify state
   - Assert: Replayed state matches original state

2. **Multi-User State Branching**:
   - Fork 3 user states from main workspace
   - Create checkpoints in each user state
   - Merge one user checkpoint back to main
   - Assert: Main workspace contains merged changes, other user states unchanged

3. **Browser Offline-Online Cycle**:
   - Start browser client, go offline
   - Queue 100 events locally
   - Reconnect, sync with agent
   - Assert: All 100 events uploaded, no duplicates

4. **Agent Restart Durability**:
   - Write 1000 events
   - Kill agent process (SIGKILL)
   - Restart agent, replay from log
   - Assert: All 1000 events present, state consistent

5. **Cross-Device Sync**:
   - Device A writes 50 events
   - Device B syncs from hub
   - Device B writes 30 events
   - Device A syncs from hub
   - Assert: Both devices converge to same state (80 events total)

**Test Environment**: Docker containers with SQLite + filesystem, Mock HTTP server for browser tests

**Automation**: Run integration tests in CI on every commit

## Performance Considerations

### Throughput

**Target**: 10,000 events/second sustained write throughput on SSD

**Bottlenecks**:
- Disk fsync latency (1-10ms per fsync)
- SQLite WAL checkpoint overhead
- Event serialization/deserialization CPU

**Optimizations**:
1. **Group commits**: Batch events within 20ms window (reduces fsync calls)
2. **Parallel object writes**: Write multiple objects to ObjectStore concurrently
3. **Async I/O**: Use `io_uring` (Linux) or overlapped I/O (Windows) for log writes
4. **Lock-free cache**: Use concurrent hash map for EventCache to avoid lock contention

**Measurement**: Benchmark with `google/benchmark`, log p50/p95/p99 latencies

### Latency

**Target**: p99 event append latency < 50ms

**Critical Path**:
1. Serialize event (0.1ms)
2. Write to cache (0.1ms)
3. Append to log buffer (0.1ms)
4. Wait for 20ms commit window (up to 20ms)
5. fsync objects (5-10ms)
6. fsync log segment (5-10ms)
7. SQLite COMMIT (5-10ms)

**Optimizations**:
1. **Pipelined commits**: Start next batch commit while current batch is fsyncing
2. **SSD with power-loss protection**: Reduces fsync latency to <1ms
3. **Write-combining**: Coalesce multiple small writes into single disk I/O

**Measurement**: Instrument with `std::chrono::high_resolution_clock`, export metrics to Prometheus

### Memory Usage

**Target**: EventCache < 100MB, EventLog < 10MB memory footprint

**Cache Sizing**:
- Default 64MB cache holds ~10,000 events (6KB avg event size)
- LRU eviction prevents unbounded growth
- Configurable max size via constructor parameter

**Log Buffering**:
- Append buffer max 1000 events or 10MB
- Segment memory-maps active segment only (~64MB)
- Index kept in memory (~1MB per 1M events)

**Optimization**: Use memory-mapped files for log segments to let OS manage page cache

### Disk Space

**Target**: Log compaction keeps disk usage < 2x of live data

**Growth Rate**:
- Assuming 1 event/second average, 10KB event size
- Daily growth: 86,400 events × 10KB = 864MB
- Monthly growth: ~25GB

**Compaction Strategy**:
1. Keep last 30 days of events online
2. Archive older segments to cold storage (S3, Glacier)
3. Compact by removing redundant events (e.g., multiple FileModified for same file)

**Compression**: zstd compression in log segments (3-5x reduction)

## Security Considerations

### Threat Model

**Attacker Goals**:
1. Corrupt event log to hide malicious changes
2. Forge events with false authorship
3. Exfiltrate sensitive data from cache/log
4. Cause denial-of-service via log exhaustion

**Mitigations**:

1. **Checksum Integrity**: Every log record has CRC32 checksum
   - Detects bit flips, corruption, tampering
   - Verified on every read operation

2. **Audit Logging**: All event appends logged to BLAKE3 hash-chained audit log
   - Tamper-evident: changing event breaks hash chain
   - Non-repudiation: actor_ids cryptographically bound to events

3. **Access Control**: RBAC enforced at EventLog write boundary
   - Users can only append events for workspaces they own
   - SecretScanner rejects events containing secrets

4. **Encryption at Rest** (optional): Encrypt log segments with workspace key
   - Use AES-256-GCM with key derived from user password
   - Decrypt on demand during replay

5. **Rate Limiting**: Limit events/second per device to prevent log exhaustion
   - Default: 100 events/second per device
   - Rejects excess events with `Error::RateLimitExceeded`

### Secret Scanning

Extend existing `SecretScanner` to scan event payloads before append:

```cpp
auto scan_result = secret_scanner.scan_bytes(event.payload_json);
if (!scan_result.findings.empty()) {
    // Reject event with secret
    return Error::SecretDetected(scan_result.findings);
}
```

### Browser Security

**Threat**: Malicious script reads events from IndexedDB

**Mitigation**:
- Use `SameSite=Strict` cookies for auth tokens
- Content Security Policy (CSP) blocks inline scripts
- Encrypt sensitive event payloads in IndexedDB with session key (derived from auth token)

**Threat**: XSS attack exfiltrates cached data

**Mitigation**:
- Sanitize all user input before rendering
- Use framework XSS protections (React escaping, Angular sanitizer)
- Store auth tokens in `httpOnly` cookies (not accessible to JavaScript)

## Dependencies

### C++ Dependencies (via vcpkg)

- **blake3** (1.5.0): Content hashing, event ID generation
- **zstd** (1.5.5): Log segment compression
- **sqlite3** (3.43.0): Metadata persistence
- **spdlog** (1.12.0): Structured logging
- **nlohmann-json** (3.11.2): Event serialization
- **RapidCheck** (optional): Property-based testing

### TypeScript Dependencies (npm)

- **idb** (8.0.0): Promise-based IndexedDB wrapper
- **fast-check** (3.15.0): Property-based testing
- **jest** (29.7.0): Unit testing framework

### System Dependencies

- **Linux**: `io_uring` for async I/O (optional, requires kernel 5.1+)
- **Windows**: Overlapped I/O via Win32 API
- **Browser**: IndexedDB, Cache API, localStorage (all modern browsers)

### Existing Zwirl Components

- **zwirl::core**: UuidV7, Blake3Hash, JournalEvent, Result<T>
- **zwirl::store**: ObjectStore, MetaDb, content-addressed storage
- **zwirl::agent**: WorkspaceAgent, snapshot/checkpoint system
- **zwirl::capture**: SecretScanner, file watcher, ignore rules

### New Components (This Design)

- **zwirl::eventlog::EventCache**: In-memory cache layer
- **zwirl::eventlog::EventLog**: Append-only log layer
- **zwirl::eventlog::StateGraphTree**: User state branching
- **@zwirl/browser-sdk::BrowserStorageAdapter**: Browser persistence
