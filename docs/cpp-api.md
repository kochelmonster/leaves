# Leaves C++ API

Include `<leaves/mmap.hpp>` for the core key-value API (storage, database, and cursor). Add `<leaves/confluence.hpp>` for Confluence, `<leaves/replication.hpp>` for replication, and `<leaves/replication_confluence.hpp>` for `MapStorage::ConfluenceReplicationDB`.

Include `<leaves/merger.hpp>` separately for the serial, cursor-based merger.
Include `<leaves/set_operations.hpp>` for in-place union and structural trie
intersection.

`MapStorage::ReplicationDB` is available only on native targets (`__EMSCRIPTEN__` builds exclude it).

For an architectural overview see [docs/architecture/architecture.md](/docs/architecture/architecture.md)

## Quick start

```cpp
#include <leaves/mmap.hpp>

int main() {
    auto storage = leaves::MapStorage::create("mydata.lvs");
    auto db = storage->open("main");
    auto cursor = db.cursor();

    // write
    cursor.find(leaves::Slice("hello"));
    cursor.value(leaves::Slice("world"));
    cursor.commit();

    // read
    cursor.find(leaves::Slice("hello"));
    if (cursor.is_valid()) {
        leaves::Slice value = cursor.value();
    }

    // scan
    for (cursor.first(); cursor.is_valid(); cursor.next()) {
        leaves::Slice key   = cursor.key();
        leaves::Slice value = cursor.value();
    }
}
```

---

## `Slice`

`Slice` is a non-owning view over a contiguous byte range. It is the fundamental type for passing keys and values through the API. `Slice` is available by including `mmap.hpp`.

- `Slice()`
  Constructs an empty view.

- `Slice(const char* str)`
  Constructs a view over a null-terminated string and computes its size with `strlen`.

- `Slice(const std::string& src)`
  Constructs a non-owning view over `src`'s internal buffer.

- `Slice(const void* data, size_t size)`
  Constructs a view over an arbitrary byte range.

- `const char* data() const`
  Returns a pointer to the first byte.

- `size_t size() const`
  Returns the byte length of the view.

- `std::string string() const`
  Returns a copied `std::string` from the view.

---

## `MapStorage` / `MapStorage_<Traits>`

`MapStorage` (an alias for `MapStorage_<MapTraits>`) manages a memory-mapped `.lvs` file and owns all databases inside it. MapStorage is multi-thread and multi-process safe (multiple processes can open the same `.lvs` file concurrently). `MapStorage` is available by including `mmap.hpp`.

- `static storage_ptr create(const char* path, size_t map_size = 4 * G, uint32_t copy_write_threshold = 0)`
  Creates and initializes storage backed by `path`. `map_size` is the virtual-address reservation limit. `copy_write_threshold` sets the value-size threshold for copy-write behavior: values at or above the threshold are written directly to the backing file instead of being copied into mmap, for speed. `copy_write_threshold = 0` automatically calibrates the threshold during creation.

- `static storage_ptr create(const std::filesystem::path& path, size_t map_size = 4 * G, uint32_t copy_write_threshold = 0)`
  Creates and initializes storage using a filesystem-native path. This overload is the preferred cross-platform option for path inputs from `std::filesystem`.

- `static storage_ptr create(const wchar_t* path, size_t map_size = 4 * G, uint32_t copy_write_threshold = 0)` (Windows)
  Windows compatibility overload for wide-character path pointers.

`std::string_view` is intentionally used for database names, not filesystem paths. Filesystem paths may require platform-native character types (for example `wchar_t` on Windows), which `std::string_view` alone cannot represent.

- `template <typename DBClass = DB, typename... Args> auto open(std::string_view name, Args&&... args)`
  Opens or creates a named database. `DBClass` must be one of the facade tags (`MapStorage::DB`, `MapStorage::ReplicationDB`, `MapStorage::ConfluenceDB`, or `MapStorage::ConfluenceReplicationDB`). Additional `args` are forwarded to the DB wrapper.

- `template <typename DBClass = DB> void remove(std::string_view name)`
  Removes the named database from storage using the selected DB facade tag.

- `void list_dbs(std::vector<std::string>& result)`
  Appends all known database names to `result`.

- `typename StorageImpl::PoolMixin& thread_pool()`
  Returns mutable access to the internal thread pool.

- `Slice filename() const`
  Returns the opened storage filename.

- `size_t file_size() const`
  Returns the current on-disk file size in bytes.

- `static uint32_t calibrate_copy_write_pivot(const char* calibration_file)`
  Runs copy-write pivot calibration against a temporary calibration file.

### Database facade types

- `MapStorage::DB`
  The default single-writer ACID database.

- `MapStorage::ReplicationDB`
  The default database plus replicated deletion tracking and compatibility with the replication sender/receiver API.

- `MapStorage::ConfluenceDB`
  A multi-writer database that lets multiple cursors commit concurrently through tributaries that are merged into the main database.

- `MapStorage::ConfluenceReplicationDB`
  A Confluence database backed by a replication-capable main database.

## Thread and process safety matrix

The matrix below summarizes intended concurrency usage for the public C++ API.

| Surface | Concurrent use from multiple threads | Multi-process sharing | Notes |
|---|---|---|---|
| `MapStorage` | Yes | Yes (default build) | Multiple processes can open the same `.lvs` file. |
| `MapStorage` with `LEAVES_SINGLE_PROCESS` | Yes | No | Single-process mode disables multi-process support. |
| `MapStorage::DB` / `MapStorage::ReplicationDB` handles | Yes | Via owning `MapStorage` | Share DB handles across threads, but do not share one cursor instance. |
| `Cursor` | No | No | Each cursor instance must be confined to one thread at a time. |
| `MapStorage::ConfluenceDB` / `MapStorage::ConfluenceReplicationDB` handles | Yes | Via owning `MapStorage` | Concurrent writers use separate cursor instances (tributaries). |
| `ConfluenceCursor` | No | No | Each cursor instance must be confined to one thread at a time. |
| `ReplicationSender` / `ReplicationReceiver` | Single-threaded usage recommended | Depends on transport and process model | Drive each FSM instance from one thread/event loop, or externally serialize access. |

Practical rule:
- Share storage and DB handles.
- Do not share cursor objects across threads.
- Create one cursor per thread.

---

## `MapStorage::DB`

A lightweight handle that represents one named database inside a storage file. Obtain one via `storage->open(...)`. DB is thread-safe and can be shared across threads, but each thread should use its own `Cursor` for read/write operations. `MapStorage::DB` is available by including `mmap.hpp`.

- `Cursor cursor()`
  Returns a new `Cursor` bound to this database.

- `Slice name() const`
  Returns the database name.

- `storage_ptr storage() const`
  Returns the owning storage shared pointer.

- `auto& aspect()`
  Returns mutable access to the database aspect object (see [Aspects](#aspects)).

- `const auto& aspect() const`
  Returns read-only access to the database aspect object (see [Aspects](#aspects)).

- `auto txn() const`
  Returns the current transaction descriptor.

- `tid_t transaction_active() const`
  Returns the active transaction id used for crash-recovery tracking.

- `bool commit(bool sync = true)`
  Commits current database transaction state and returns `false` if no transaction is active, the commit is vetoed by an aspect hook, or the underlying transaction commit fails. Set `sync = false` to skip `fsync`.

- `bool rollback()`
  Discards changes made since the last commit and returns `false` if no transaction is active or the rollback is vetoed by an aspect hook.

- `void defrag()`
  Performs in-place compaction to reclaim fragmented storage.

- `void set_retention(uint64_t seconds)`
  Sets replication-history retention time.

---

## `Cursor`

The cursor is the workhorse of the API. Every read and write goes through a cursor. Cursors are copyable and movable; a default-constructed cursor is empty. A cursor must be used in a single thread. `Cursor` is available by including `mmap.hpp`.

- `void find(const Slice& key)`
  Seeks to `key` or to the insertion position for that key.

- `void first()`
  Moves to the smallest key.

- `void last()`
  Moves to the largest key.

- `void next()`
  Advances to the next entry.

- `void prev()`
  Moves to the previous entry.

- `bool is_valid() const`
  Returns `true` if the cursor is currently positioned on an existing record.

- `Slice key() const`
  Returns the current key as a non-owning `Slice`.

- `Slice value() const`
  Returns the current value as a non-owning `Slice`.

- `void value(const Slice& value)`
  Inserts or overwrites the record at the current position.

- `void* reserve(size_t size)`
  Reserves `size` bytes for in-place value construction and returns a writable pointer.

- `void remove()`
  Deletes the current record.

- `void update()`
  Refreshes the cursor to the newest committed transaction snapshot. If the
  tree root changed, re-seeks the cursor's current key in that snapshot.

- `bool start_transaction(bool non_blocking = false, bool use_wal = false)`
  Opens a write transaction and returns `false` if the cursor already owns a transaction, an aspect hook rejects the start, or the storage layer cannot acquire a write transaction. Set `non_blocking = true` to fail instead of waiting. Set `use_wal = true` to enable WAL-based ACID durability for the transaction.

  Leaves provides two durability options for write transactions:

  1. Synchronous commit (`use_wal = false`): the transaction flushes the memory-mapped file to disk on commit, which provides strong durability but can significantly reduce write throughput.
  2. WAL (`use_wal = true`): the transaction still writes the affected nodes into memory as usual, but the commit path triggers an asynchronous flush instead of waiting for a synchronous fsync. A write-ahead log is maintained as a crash-recovery backup: if the process crashes before the in-memory state is fully persisted, the WAL can be replayed to reconstruct the lost updates. This is the second durability option discussed in [WAL Semantics as a Second ACID Option](../lessons-learned/lessons-learned.md#wal-semantics-as-a-second-acid-option).

  In practice, WAL can outperform synchronous commit for multi-write transactions because it avoids the latency of blocking on fsync, although the exact benefit depends on workload characteristics. By default each `value()` / `remove()` call starts a transaction if none is active. Use `start_transaction()` to group multiple opeations into a singrle transaction.

- `tid_t prepare_commit(bool sync = false)`
  Moves the transaction to prepared state and returns the prepared transaction id, or `0` if no transaction is active for this cursor.

- `bool commit(bool sync = false)`
  Finalizes the active transaction and returns `false` if no transaction is active, a commit hook rejects the operation, or the underlying commit fails.

- `bool rollback()`
  Discards all changes since `start_transaction()` and returns `false` if no transaction is active or a rollback hook rejects the operation.

- `bool is_transaction_active() const`
  Returns `true` while a transaction is active.

- `tid_t txn_id() const`
  Returns the transaction id associated with the cursor read snapshot.

- `auto& aspect_context()`
  Returns mutable cursor-level aspect context (see [Aspects](#aspects)).

- `const auto& aspect_context() const`
  Returns read-only cursor-level aspect context (see [Aspects](#aspects)).

---

## `Merger`

`Merger<DestinationCursor, SourceCursor>` merges one `DB` cursor into another.
Include `<leaves/merger.hpp>` alongside the relevant storage header. Template
arguments are deduced from the supplied cursors:

```cpp
#include <leaves/mmap.hpp>
#include <leaves/merger.hpp>

int main() {
    auto storage = leaves::MapStorage::create("merge.lvs");
    auto source_db = storage->open("source");
    auto destination_db = storage->open("destination");
    auto source = source_db.cursor();
    auto destination = destination_db.cursor();

    source.find("key");
    source.value("source value");
    if (!source.commit()) return 1;
    if (!destination.start_transaction()) return 1;

    leaves::Merger merger(destination, source);
    try {
        if (!merger.exec() || !destination.commit(true)) {
            destination.rollback();
            return 1;
        }
    } catch (...) {
        destination.rollback();
        throw;
    }
}
```

- `Merger(const DestinationCursor& destination, const SourceCursor& source)`
  Retains shared copies of both cursor handles and their owning storage.
  These copies share the caller's cursor state, not independent cursors.

- `bool exec()`
  Merges the entire source cursor snapshot using `StandardMergePolicy`.
  Source values overwrite conflicts, destination-only keys survive, and big
  values are copied into destination storage. An empty source is a successful
  no-op.

- `template <typename MergePolicy> bool exec(MergePolicy& policy)`
  Uses the supplied policy synchronously by reference, without copying or
  retaining it. Derive from `StandardMergePolicy` to customize only selected
  hooks:

```cpp
struct KeepDestination : leaves::StandardMergePolicy {
    bool may_overwrite(const std::string&, const leaves::Slice&,
                       const leaves::Slice&, bool, bool) {
        return false;
    }
};

// With an already-active destination transaction:
KeepDestination policy;
leaves::Merger merger(destination, source);
bool merged = merger.exec(policy);
```

The policy hooks are `may_overwrite(key, dst, src, dst_is_big, src_is_big)`,
`may_add_leaf(key, src, is_big)`, and `may_add_trie(prefix)`. Keys and prefixes
are reconstructed full byte strings. The default policy also provides the
advanced `free_big`, `migrate_big_value`, and `after_trie_merged` hooks. Migration
returns `MigratedValue`, containing a `Slice data` and `bool is_big`.

### Transactions and snapshots

The destination cursor must already own a non-WAL write transaction. `exec()`
never starts, prepares, commits, or rolls back a transaction. Earlier writes,
later writes, and repeated merges can all be part of that transaction. Perform
all merges before calling `prepare_commit()`. Use `commit(true)` when a
synchronous durable commit is required.

The source must be a read-only cursor on a distinct database. Execution uses
its existing snapshot, regardless of its position; it does not refresh the
snapshot or change its position, validity, or transaction ID. Call
`source.update()` beforehand when the latest committed snapshot is wanted.

On success or an exception, destination positioning is cleared. Call
`find()`, `first()`, or `last()` before further record operations. Both cursors,
including all copies, must remain confined to one thread and must not be
modified concurrently or from policy callbacks during execution.

### Failures and limitations

`exec()` returns `false` before mutation if either cursor is uninitialized,
the destination does not own a transaction, the destination transaction uses
WAL, the source owns a write transaction, or both cursors refer to the same
internal database. Rejected calls preserve cursor positioning and transaction
state. Do not merge the same logical database opened through separate storage
mappings; such aliases are not detected.

Policy and allocation exceptions propagate. The destination transaction
remains active and may contain partial changes; roll it back before reuse.

This interface supports ordinary `DB` cursors with compatible storage traits.
Replication and Confluence cursors are rejected at compile time. Execution is
serial; no parallel or WAL merge path is provided.

Merging copies stored representations directly. Normal aspect `on_read` and
`on_write` transformations and aspect merge gates are not invoked; customization
is through the supplied merge policy. Source and destination representations
must therefore be compatible. Policy value slices for big leaves describe the
stored big-value descriptor, not the materialized payload. Policies must not
retain non-owning slices or node references after their callback returns.

## Set operations

Include `<leaves/set_operations.hpp>` alongside the relevant storage header.
The public functions accept ordinary `DB` cursors, including compatible mmap
and cached-file storage combinations. Replication and Confluence cursors are
rejected at compile time. The nontransactional internal memory DB is not a
public cursor target for this API.

### Union

```cpp
template <typename DestinationCursor, typename SourceCursor>
bool set_union(const DestinationCursor& destination, const SourceCursor& source);
```

`leaves::set_union(destination, source)` delegates to `Merger::exec()`: source
records are added to the existing destination, destination-only keys remain,
and source values overwrite values at shared keys. All merger transaction,
snapshot, aspect and failure rules above apply. Use `Merger` directly when a
custom policy is needed. The C++ keyword `union` cannot be a function name.

### Intersection

```cpp
template <typename DestinationCursor, typename FirstCursor, typename SecondCursor>
bool set_intersection(const DestinationCursor& destination, const FirstCursor& first,
                      const SecondCursor& second, size_t key_size);
```

The destination must be empty. The function retains the **complete keys from
the first input** whose comparison keys occur in the second input. Every
output value has zero bytes; source values are never read or copied.

- `key_size == 0` compares complete keys, including their lengths.
- `key_size > 0` compares exactly the first `key_size` bytes. All keys in both
  inputs must be at least that long, including keys in unmatched subtrees.
- All matching first-input suffixes survive. Multiple second-input records
  sharing a comparison prefix do not multiply the output.
- Swapping inputs can change full output keys in prefix mode. The second input
  is a membership filter, not a source of output records or joined values.

For fixed-width unsigned 64-bit IDs encoded big-endian, an index key
`BE64(customer_id) || BE64(order_id)` is 16 bytes and a customer primary key is
8 bytes. With `key_size = 8`, matching customer IDs retain all corresponding
complete order-index keys, with empty values. Index keys `(7,10), (7,11), (9,12)`
and customer key `7` produce `(7,10), (7,11)`. Encoding is caller-owned.

```cpp
bool select_orders(const leaves::MapStorage::storage_ptr& storage) {
    auto index = storage->open("orders_by_customer").cursor();
    auto customers = storage->open("selected_customers").cursor();
    auto result = storage->open("selected_orders").cursor();
    if (!result.start_transaction()) return false;
    try {
        if (!leaves::set_intersection(result, index, customers, 8)) {
            result.rollback();
            return false;
        }
        return result.commit();
    } catch (...) {
        result.rollback();
        throw;
    }
}
```

The intersection walks compressed trie nodes directly. It rejects mismatched
prefixes as whole subtrees and intersects branch bitmaps at aligned branch
points. When a comparison prefix is proven, it copies the selected first-input
structure without comparing second-input descendants below the boundary.
Destination nodes and zero-valued leaves are constructed directly, not through
record iteration or per-key cursor insertion. Source child offsets, value
descriptors, metadata and cached hashes are not copied into destination nodes.
Aspect `on_read`, `on_write` and merge gates are not invoked.

### Intersection lifecycle

The destination must own an active, unprepared, non-WAL transaction and must
refer to a different DB from both inputs. Inputs must be read-only; they may
refer to the same DB or even the same cursor. No transaction is automatically
started, prepared, committed or rolled back.

Execution uses the existing input snapshots regardless of cursor positions and
preserves their positions, validity and transaction IDs. It never refreshes the
inputs. Keep all cursors confined to one thread during execution. Consistent
snapshots across independently updated databases are the caller's responsibility.
Aliases of the same logical destination DB through separate storage mappings
are unsupported and are not detected.

The function returns `false` before destination mutation for uninitialized
cursors, invalid transaction states, destination/input aliases, a nonempty
destination, or short input keys. Rejected calls preserve cursor positioning.
Short-key validation is structural and stops below any path already proven
long enough. Both input sets are validated even when one is empty.

On success, including an empty intersection, destination positioning is cleared;
call `find()`, `first()` or `last()` before further record operations. Allocation
and storage exceptions propagate and clear destination positioning once
execution has started. Unlinked output nodes are reclaimed by ownership guards;
the result root is installed only when construction completes. The transaction
remains active, and the caller controls rollback or subsequent work.

Work depends on structural validation, candidate node pairs, compared prefix
bytes and materialized output nodes. Disjoint subtrees are skipped, but worst-case
work may still be linear in input structure, and every result node must be
created. No flattened input sets or source payload buffers are constructed.

---

## Aspects

Aspects are Leaves extension points for cross-cutting behavior such as value
transformation, validation, transaction policy, merge policy, and metrics.
They are configured through storage traits and are enabled for all cursors and
operations in a database.

### Ownership and lifecycle

- One aspect instance exists per database object.
- One cursor context (`Aspect::CursorContext`) exists per cursor.
- `db.aspect()` gives access to the shared database aspect object.
- `cursor.aspect_context()` gives access to that cursor's per-cursor context.
- `DefaultAspect` is the no-op baseline implementation.

### Configure a custom Aspect

```cpp
#include <cstring>
#include <string>
#include <leaves/mmap.hpp>

struct MyAspect : leaves::DefaultAspect {
  struct CursorContext : DefaultAspect::CursorContext {
    std::string scratch;
  };

  void init_cursor_context(CursorContext& ctx) {
    ctx.scratch.clear();
  }

  leaves::Slice on_write(const leaves::Slice&, const leaves::Slice& value,
                         CursorContext& ctx) {
    // Example transform: prefix stored payload.
    ctx.scratch.assign("ENC:");
    ctx.scratch.append(value.data(), value.size());
    return leaves::Slice(ctx.scratch);
  }

  leaves::Slice on_read(const leaves::Slice&, const leaves::Slice& data,
                        const leaves::Slice&, CursorContext&) {
    if (data.size() >= 4 && std::memcmp(data.data(), "ENC:", 4) == 0) {
      return leaves::Slice(data.data() + 4, data.size() - 4);
    }
    return data;
  }

  bool may_delete(const leaves::Slice& key, const leaves::Slice&,
                  CursorContext&) {
    return key.string() != "protected";
  }
};

struct MyTraits : leaves::MapTraits {
  using Aspect = MyAspect;
};

int main() {
  auto storage = leaves::MapStorage_<MyTraits>::create("data.lvs");
  auto db = storage->open("main");
  auto cursor = db.cursor();

  cursor.find(leaves::Slice("k"));
  cursor.value(leaves::Slice("v"));
  cursor.commit();

  // Shared DB-level aspect object.
  auto& db_aspect = db.aspect();
  (void)db_aspect;

  // Per-cursor mutable context.
  auto& ctx = cursor.aspect_context();
  (void)ctx;
}
```

### Hook categories

All custom aspects should derive from `leaves::DefaultAspect` and override only
the hooks they need.

The inline value limit accounts for the page and leaf headers and up to 255
bytes of the full key, allowing trie compaction to grow a leaf's key suffix.
Larger values use big-value storage.

- Cursor read/write/delete hooks
  - `Slice on_write(const Slice& key, const Slice& value, CursorContext& ctx)`:
    transform outbound value bytes before storage.
  - `Slice on_read(const Slice& key, const Slice& data, const Slice& big_meta, CursorContext& ctx)`:
    transform inbound bytes after read.
  - `bool may_delete(const Slice& key, const Slice& value, CursorContext& ctx)`:
    return `false` to veto `remove()`.
  - `void init_big_meta(const Slice& key, char* meta_ptr, CursorContext& ctx)`:
    initialize inline metadata for big values.

- Cursor transaction hooks
  - `template <typename DB> constexpr bool before_start_transaction(DB& db, TransactionOrigin origin, CursorContext& ctx)`:
    return `false` to veto transaction start.
  - `template <typename DB> constexpr void on_start_transaction(DB& db, tid_t txn_id, TransactionOrigin origin, CursorContext& ctx)`:
    post-start notification.
  - `template <typename DB> constexpr bool before_commit(DB& db, TransactionOrigin origin, CursorContext& ctx)`:
    return `false` to veto commit.
  - `template <typename DB> constexpr void on_commit(DB& db, TransactionOrigin origin, CursorContext& ctx)`:
    post-commit notification.
  - `template <typename DB> constexpr bool before_rollback(DB& db, tid_t txn_id, TransactionOrigin origin, CursorContext& ctx)`:
    return `false` to veto rollback.
  - `template <typename DB> constexpr void on_rollback(DB& db, tid_t txn_id, TransactionOrigin origin, CursorContext& ctx)`:
    post-rollback notification.

- Cursor navigation hooks
  - `constexpr bool before_find(const Slice& key, CursorContext& ctx)`:
    can veto `find()`.
  - `constexpr void on_find(const Slice& key, bool found, CursorContext& ctx)`:
    notification after `find()`.
  - `constexpr void on_next(bool has_next, CursorContext& ctx)`:
    notification after `next()`.
  - `constexpr void on_prev(bool has_prev, CursorContext& ctx)`:
    notification after `prev()`.

- DB maintenance hooks
  - `template <typename DB> constexpr void on_sanitize(DB& db)`:
    notification during sanitize.
  - `template <typename DB> constexpr bool before_defrag(DB& db)`:
    return `false` to veto defrag.
  - `template <typename DB> constexpr void on_defrag(DB& db)`:
    notification after defrag.
  - `template <typename DB> constexpr bool before_reset(DB& db)`:
    return `false` to veto reset.
  - `template <typename DB> constexpr void on_reset(DB& db)`:
    notification after reset.
  - `template <typename DB> constexpr void on_purge(DB& db, size_t purged)`:
    notification after each deletion marker is purged; `purged` is the total
    number removed by the current purge operation.

- Merge policy hooks
  - `bool may_merge_overwrite(const Slice& key, const Slice& dst, bool dst_is_big, const Slice& src, bool src_is_big, CursorContext& ctx)`:
    return `false` to reject overwrite merges.
  - `bool may_merge_add(const Slice& key, const Slice& value, bool is_big, CursorContext& ctx)`:
    return `false` to reject add merges.
  - `bool may_merge_delete(const Slice& key, const Slice& meta, CursorContext& ctx)`:
    return `false` to reject delete merges.

### Hook semantics

- `before_*` and `may_*` hooks are gatekeepers: returning `false` rejects the
  operation.
- `on_*` hooks are notifications called after the corresponding operation point.
- For cursor-level transforms, return `Slice` values that reference memory with
  a lifetime valid for the call (for example, data stored in
  `CursorContext::scratch`).

---

## Confluence API

Confluence is a multi-writer layer. Every `ConfluenceCursor` writes to its own tributary database, which is merged to the main database automatically if certain thresholds are met.

- Include `<leaves/confluence.hpp>` for `MapStorage::ConfluenceDB`.
- Include `<leaves/replication_confluence.hpp>` for `MapStorage::ConfluenceReplicationDB`.

See [examples/confluence_multithread](/examples/confluence_multithread) for a complete multi-threaded demo.


#### Opening and removing a Confluence database

```cpp
auto storage = leaves::MapStorage::create("data.lvs");

// Open or create Confluence database "events".
auto cdb = storage->open<leaves::MapStorage::ConfluenceDB>("events");

// Open or create replication-enabled Confluence database "events_repl".
auto rcdb =
  storage->open<leaves::MapStorage::ConfluenceReplicationDB>("events_repl");

// Remove Confluence database "events" when using the default DB backend.
storage->remove<leaves::MapStorage::ConfluenceDB>("events");

// If ConfluenceDB is configured with ReplicationDB, remove with ReplicationDB.
storage->remove<leaves::MapStorage::ConfluenceReplicationDB>("events_repl");
```

Conflict resolution in Confluence uses the database Aspect hooks, the same as
replication. Override merge hooks in your `Traits::Aspect` (see
[Aspects](#aspects)):

```cpp
struct MyAspect : leaves::DefaultAspect {
  bool may_merge_overwrite(const Slice& key, const Slice& dst, bool dst_is_big,
                           const Slice& src, bool src_is_big, CursorContext&) {
    // Example: keep lexicographically greater value
    return src.string() > dst.string();
  }

  bool may_merge_delete(const Slice&, const Slice&, CursorContext&) {
    return true;
  }
};

struct MyTraits : leaves::MapTraits {
  using Aspect = MyAspect;
};

auto storage = leaves::MapStorage_<MyTraits>::create("data.lvs");
auto cdb = storage->open<leaves::MapStorage_<MyTraits>::ConfluenceDB>("events");
```

### Typical workflow

```cpp
auto storage = leaves::MapStorage::create("data.lvs");
auto cdb = storage->open<leaves::MapStorage::ConfluenceDB>("events");

cdb.set_merge_write_threshold(64);
cdb.set_max_attached_age_ms(250);

auto cursor = cdb.cursor();
cursor.start_transaction();
cursor.find(leaves::Slice("k"));
cursor.value(leaves::Slice("v"));
cursor.commit();

// Trigger merges explicitly when needed.
cdb.merge_now();
```

### `MapStorage::ConfluenceDB`

- `ConfluenceCursor cursor()`
  Returns a `ConfluenceCursor` bound to this database.

- `void set_merge_write_threshold(uint32_t n)`
  Sets the tributary write-count threshold for merge eligibility. The tributary is merged to the main db when its write count exceeds this threshold.  

- `void set_max_attached_age_ms(uint64_t ms)`
  Sets the max attach age before a tributary becomes merge-eligible. If a tributary has not been merged for `ms` milliseconds, it is merged to the main db.

- `void merge_now()`
  Performs synchronous merge of threshold- or idle-eligible tributaries.

- `void merge_all_now()`
  Forces merge of all free tributaries.

- `std::exception_ptr get_merge_error()`
  Returns and clears the last asynchronous merge error.

### `MapStorage::ConfluenceReplicationDB`

`MapStorage::ConfluenceReplicationDB` combines the Confluence multi-writer API with a replication-capable main database.

- Open it with `storage->open<leaves::MapStorage::ConfluenceReplicationDB>(...)`.
- Remove it with `storage->remove<leaves::MapStorage::ConfluenceReplicationDB>(...)`.
- Use the same `ConfluenceDB` methods documented above.
- Use it when you need concurrent writers locally and replication against peers.

### `ConfluenceCursor`

Multiple ConfluenceCursors can write simultaneously to the database. But each cursor must be used in one thread.

- `bool start_transaction(bool non_blocking = false)`
  Starts a write transaction on this cursor's tributary and returns `false` if
  the slot cannot be claimed, another transaction is already active, or the
  tributary cannot open a write transaction.

- `bool commit(bool sync = false)`
  Commits the active transaction and returns `false` if no transaction is
  active or the tributary commit fails.

- `bool rollback()`
  Rolls back the active transaction and returns `false` if no transaction is
  active or the tributary rollback fails.

- `bool is_transaction_active() const`
  Returns `true` while a transaction is active.

- `void find(const Slice& key)`
  Seeks to `key`.

- `void value(const Slice& v)`
  Inserts or updates value at current position.

- `void remove()`
  Deletes current record.

- `bool first()`
  Moves to first key and returns validity.

- `bool next()`
  Moves to next key and returns validity.

- `bool last()`
  Moves to last key and returns validity.

- `bool prev()`
  Moves to previous key and returns validity.

- `bool is_valid() const`
  Returns current cursor validity.

- `Slice key() const`
  Returns current key.

- `Slice value() const`
  Returns current value.

---

## Replication API

Include `<leaves/replication.hpp>`. A complete peer-to-peer example is provided in `examples/p2p_kv`.

`MapStorage::ReplicationDB` in this section is a native-only API (excluded when building with `__EMSCRIPTEN__`).

For a high-level overview see [docs/replication/replication.md](/docs/replication/replication.md)

### Opening and removing a ReplicationDB database

```cpp
auto storage = leaves::MapStorage::create("data.lvs");

// Open or create replication-enabled database "repl".
auto rdb = storage->open<leaves::MapStorage::ReplicationDB>("repl");

// Remove replication-enabled database "repl".
storage->remove<leaves::MapStorage::ReplicationDB>("repl");
```

`MapStorage::ReplicationDB` uses the same cursor and transaction API as `MapStorage::DB`. The additional public behavior is:

- replication sender/receiver compatibility,
- replicated deletion tracking,
- retention control through `db.set_retention(seconds)`.

### `ReplicationState`

- `enum class ReplicationState { IDLE, ACTIVE, ERR };`
  `IDLE` means not started or completed, `ACTIVE` means session in progress, and `ERR` means session failure.

### Transport and events

The replication wrappers operate on two public callback interfaces:

- `ReplicationTransport`
  Implement `void send(const uint8_t* data, size_t size)` to move protocol bytes to the peer.

- `ReplicationEvents`
  Override `on_complete(...)`, `on_error(...)`, and `on_progress(...)` to observe session lifecycle.
  The sender completes after the receiver acknowledges its commit; use a
  timeout to detect a lost acknowledgment or disconnected peer.

### `ReplicationSender<Storage, DBClass>`

- `explicit ReplicationSender(DB& db)`
  Constructs a sender bound to source replication database `db`.

- `void begin(ReplicationTransport* transport, ReplicationEvents* events, DbType db_type = DbType::DB_MAIN, const Slice& prefix = Slice())`
- `void begin(ReplicationTransport* transport, ReplicationEvents* events, const Slice& prefix)`
  Starts replication using `transport` and optional `events`. A nonempty
  byte prefix limits replication to matching keys, preserving their full keys
  and the usual update and deletion semantics. An empty prefix replicates the
  whole selected database. The prefix is copied when the session starts.
  Protocol paths are limited to 65,535 bytes in trie messages and 32,767 bytes
  in acknowledgments; exceeding either limit reports `RESOURCE_LIMIT`.

- `void on_message_received(const uint8_t* data, size_t size)`
  Feeds receiver responses into the sender FSM.

- `ReplicationState state() const`
  Returns current FSM state.

- `uint64_t session_id() const`
  Returns current session identifier.

- `ReplicationError error() const`
  Returns the last replication error code.

- `size_t bytes_transferred() const`
  Returns transferred bytes in current session.

- `size_t nodes_transferred() const`
  Returns transferred node count in current session.

- `std::chrono::steady_clock::time_point last_activity() const`
  Returns timestamp of last FSM activity.

### `ReplicationReceiver<Storage, DBClass>`

- `explicit ReplicationReceiver(DB& db)`
  Constructs a receiver bound to destination replication database `db`.

- `void begin(ReplicationTransport* transport, ReplicationEvents* events)`
  Starts a receiver session with transport and optional event callbacks.

- `ReceiveBuffer& receive_buffer()`
  Returns mutable internal receive buffer for zero-copy ingest.

- `bool on_data_received()`
  Processes newly received buffer data and returns `true` if a full message was handled.

- `ReplicationState state() const`
  Returns current FSM state.

- `uint64_t session_id() const`
  Returns current session identifier.

- `ReplicationError error() const`
  Returns the last replication error code.

- `size_t bytes_transferred() const`
  Returns transferred bytes in current session.

- `size_t nodes_transferred() const`
  Returns transferred node count in current session.

- `std::chrono::steady_clock::time_point last_activity() const`
  Returns timestamp of last FSM activity.

### Replication workflow

The usual native control flow is:

1. Open a `MapStorage::ReplicationDB` on each side.
2. Construct `ReplicationSender` on the source side and `ReplicationReceiver` on the destination side.
3. Provide a `ReplicationTransport` implementation that forwards protocol bytes.
4. Start the receiver with `receiver.begin(...)`.
5. Start the sender with `sender.begin(...)`.
6. Feed peer responses back into the sender with `sender.on_message_received(...)`.
7. Feed incoming sender data into `receiver.receive_buffer()` and call `receiver.on_data_received()`.

### `run_replication`

- `template <typename Sender, typename Receiver, typename Transport> void run_replication(Sender& sender, Receiver& receiver, Transport& sender_transport, Transport& receiver_transport, int max_rounds = 1000)`
  Runs an in-process replication loop until both sides finish, no progress remains, or `max_rounds` is reached.

### Wiring example

```cpp
#include <cstdint>
#include <iostream>
#include <queue>
#include <vector>
#include <leaves/mmap.hpp>
#include <leaves/replication.hpp>

struct LoopbackTransport : leaves::ReplicationTransport {
  std::queue<std::vector<uint8_t>> incoming;
  LoopbackTransport* peer = nullptr;

  void set_peer(LoopbackTransport* p) { peer = p; }

  void send(const uint8_t* data, size_t size) override {
    if (peer) {
      peer->incoming.emplace(data, data + size);
    }
  }

  bool has_message() const {
    return !incoming.empty();
  }

  std::vector<uint8_t> receive() {
    if (incoming.empty()) {
      return {};
    }
    auto msg = std::move(incoming.front());
    incoming.pop();
    return msg;
  }
};

struct PrintEvents : leaves::ReplicationEvents {
  void on_complete(uint64_t session_id, size_t nodes) override {
    std::cout << "replication complete: session_id=" << session_id
              << ", nodes=" << nodes << "\n";
  }

  void on_error(uint64_t session_id, leaves::ReplicationError err,
                const char* msg) override {
    std::cerr << "replication error: session_id=" << session_id
              << ", code=" << static_cast<int>(err)
              << ", message=" << (msg ? msg : "") << "\n";
  }

  void on_progress(uint64_t session_id, size_t bytes,
                   size_t nodes) override {
    std::cout << "replication progress: session_id=" << session_id
              << ", bytes=" << bytes
              << ", nodes=" << nodes << "\n";
  }
};

int main() {
  auto src_storage = leaves::MapStorage::create("src.lvs");
  auto dst_storage = leaves::MapStorage::create("dst.lvs");

  auto src_db = src_storage->open<leaves::MapStorage::ReplicationDB>("main");
  auto dst_db = dst_storage->open<leaves::MapStorage::ReplicationDB>("main");

  {
    auto cursor = src_db.cursor();
    cursor.start_transaction();
    cursor.find(leaves::Slice("hello"));
    cursor.value(leaves::Slice("world"));
    cursor.commit();
  }

  LoopbackTransport sender_transport;
  LoopbackTransport receiver_transport;
  sender_transport.set_peer(&receiver_transport);
  receiver_transport.set_peer(&sender_transport);

  PrintEvents events;

  leaves::ReplicationSender<leaves::MapStorage> sender(src_db);
  leaves::ReplicationReceiver<leaves::MapStorage> receiver(dst_db);

  receiver.begin(&receiver_transport, &events);
  sender.begin(&sender_transport, &events, leaves::DbType::DB_MAIN);

  leaves::run_replication(sender, receiver, sender_transport, receiver_transport);

  auto verify = dst_db.cursor();
  verify.find(leaves::Slice("hello"));
  if (verify.is_valid()) {
    std::cout << verify.value().string() << "\n";
  }
  return 0;
}
```

---

## Metrics

Include `<leaves/metrics.hpp>`, then instantiate storage with metrics-enabled traits:

```cpp
#include <iostream>
#include <leaves/mmap.hpp>
#include <leaves/metrics.hpp>

using MetricsMapStorage = leaves::MapStorage_<leaves::MetricsMapTraits>;
```

`MetricsMapTraits` enables all metric aspects for map-backed storage. For file-backed storage, use `leaves::MetricsFileTraits` with `FileStorage_`.

### Example 1: collect operation, transaction, and navigation metrics

```cpp
#include <iostream>
#include <leaves/mmap.hpp>
#include <leaves/metrics.hpp>

int main() {
  using Storage = leaves::MapStorage_<leaves::MetricsMapTraits>;

  auto storage = Storage::create("metrics.lvs");
  auto db = storage->open("main");
  auto cursor = db.cursor();

  // Write two keys.
  cursor.find(leaves::Slice("a"));
  cursor.value(leaves::Slice("value-a"));
  cursor.commit();

  cursor.find(leaves::Slice("b"));
  cursor.value(leaves::Slice("value-b"));
  cursor.commit();

  // Read one key.
  cursor.find(leaves::Slice("a"));
  if (cursor.is_valid()) {
    (void)cursor.value();
  }

  // Navigate.
  cursor.first();
  if (cursor.is_valid()) {
    cursor.next();
    cursor.prev();
  }

  // Delete one key.
  cursor.find(leaves::Slice("b"));
  if (cursor.is_valid()) {
    cursor.remove();
    cursor.commit();
  }

  const auto& aspect = db.aspect();
  auto ops = aspect.ops_snapshot();
  auto txns = aspect.txn_snapshot();
  auto nav = aspect.nav_snapshot();

  std::cout << "writes=" << ops.writes
            << ", reads=" << ops.reads
            << ", deletes=" << ops.deletes << "\n";
  std::cout << "user_txns_started=" << txns.user_txns_started
            << ", user_txns_committed=" << txns.user_txns_committed << "\n";
  std::cout << "finds=" << nav.finds
            << ", finds_hit=" << nav.finds_hit
            << ", navigations=" << nav.navigations << "\n";
}
```

### Example 2: observe rollback in transaction metrics

```cpp
#include <iostream>
#include <leaves/mmap.hpp>
#include <leaves/metrics.hpp>

int main() {
  using Storage = leaves::MapStorage_<leaves::MetricsMapTraits>;

  auto storage = Storage::create("metrics_txn.lvs");
  auto db = storage->open("main");
  auto cursor = db.cursor();

  // Start a user transaction and roll it back.
  cursor.start_transaction();
  cursor.find(leaves::Slice("k"));
  cursor.value(leaves::Slice("v"));
  cursor.rollback();

  // Start a new transaction and commit it.
  cursor.start_transaction();
  cursor.find(leaves::Slice("k"));
  cursor.value(leaves::Slice("v2"));
  cursor.commit();

  auto txns = db.aspect().txn_snapshot();
  std::cout << "started=" << txns.user_txns_started
            << ", committed=" << txns.user_txns_committed
            << ", rolled_back=" << txns.user_txns_rolled_back << "\n";
}
```

### Available metrics

Read metrics from `db.aspect()` through snapshot helpers:

- `OperationSnapshot ops_snapshot()`
  - `writes`: successful write operations.
  - `bytes_written`: total bytes returned by write hook.
  - `reads`: read operations through value access.
  - `bytes_read`: total bytes returned by read hook.
  - `deletes`: successful delete operations.

- `TransactionSnapshot txn_snapshot()`
  - `user_txns_started`: user-origin transactions started.
  - `user_txns_committed`: user-origin transactions committed.
  - `merge_txns_committed`: merge-origin transactions committed.
  - `defrag_txns_committed`: defrag-origin transactions committed.
  - `user_txns_rolled_back`: user-origin transactions rolled back.

- `NavigationSnapshot nav_snapshot()`
  - `finds`: total `find(...)` calls.
  - `finds_hit`: `find(...)` calls that found a key.
  - `navigations`: total `next()` + `prev()` calls.

- `MaintenanceSnapshot maintenance_snapshot()`
  - `sanitize_count`: sanitize operations.
  - `defrag_count`: defrag operations.
  - `reset_count`: reset operations.

- `MergeSnapshot merge_snapshot()`
  - `merge_overwrites`: applied merge overwrites.
  - `merge_adds`: applied merge inserts.
  - `merge_deletes`: applied merge deletes.

### Notes on when counters change

- Merge counters (`merge_*`) are driven by merge/apply hooks, so they typically change during merge or replication-style apply flows, not ordinary point writes.
- Maintenance counters increase when sanitize/defrag/reset paths run.
- Metrics are exposed via the existing aspect mechanism; there is no separate metrics service API.

