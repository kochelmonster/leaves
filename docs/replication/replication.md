# Leaves Replication Framework

This document describes the replication framework in Leaves.

For a complete runnable peer-to-peer example, see
[examples/p2p_kv/README.md](/examples/p2p_kv/README.md).

## What Leaves replication is and is not

### Leaves replication is not a consensus system

Leaves does not provide:

- Leader election
- Quorum management
- Distributed consensus
- Automatic conflict-resolution policy
- A predefined global consistency model

### What Leaves does provide

Leaves provides:

- A transport-independent replication state machine (FSM)
- Mechanism-level atomicity for staged receiver apply and commit
- Deterministic replication mechanics and message ordering
- Serialization of replication events and payloads
- Application of remote changes
- Extension points via Aspects and handlers/policies

This design follows the mechanism-policy split:

- Leaves implements replication mechanism, including atomic and deterministic behavior at the protocol and apply layers.
- Applications implement consistency policy and conflict-resolution strategy.

## Architecture

![Replication pipeline sequence](rep-architecture.svg)

Core components:

- Public replication API wrappers
- Replication-capable DB wrapper (`ReplicationDB`) with main trie and
  deletion trie
- Sender and receiver FSMs
- Replication protocol message definitions
- Transfer trie serialization and chunk transfer support
- Received-trie assembly and hash comparison
- Merge and overwrite policy hooks

Code anchors:

- [include/leaves/replication.hpp](/include/leaves/replication.hpp)
- [include/leaves/intern/replication/_replication_fsm.hpp](/include/leaves/intern/replication/_replication_fsm.hpp)
- [include/leaves/intern/replication/_replication_protocol.hpp](/include/leaves/intern/replication/_replication_protocol.hpp)
- [include/leaves/intern/replication/_received_trie.hpp](/include/leaves/intern/replication/_received_trie.hpp)
- [include/leaves/intern/replication/_transfer.hpp](/include/leaves/intern/replication/_transfer.hpp)
- [include/leaves/intern/replication/_replication_db.hpp](/include/leaves/intern/replication/_replication_db.hpp)

## ReplicationDB data model

`ReplicationDB` extends the regular trie with a second trie used only for
deletions.

- Main trie: key/value data.
- Deletion trie: deleted keys replicated to peers.
- Hash tries: an additional replication hash cache is stored for both main and
  deletion tries and used for subtree hash comparison during sync.
- Deletion entries store a timestamp and optional metadata.
- A local write or reservation clears that key's local deletion marker in the
  same transaction. Markers already replicated to other peers are unaffected.

### Deletion retention and purge

Deletion markers are periodically removed to cap growth.

- `set_retention(seconds)` configures how long deletion markers are kept.
- Entries older than `retention_seconds` are removed by the background purge
  job.
- Default retention is `86400` seconds (24 hours).

## Replication lifecycle

This section is a high-level session view. Detailed phase behavior is defined
in [Replication pipeline](#replication-pipeline), and protocol message types
are listed in [Message exchange](#message-exchange).

1. Source commits local changes and starts a sender session.
2. Sender and receiver progress through the pipeline phases in deterministic
   order.
3. Receiver stages incoming records in temporary databases in its storage.
4. On completion, receiver merges and commits staged data atomically.
5. Both sides finalize the session or transition to `ERR` if a protocol/runtime
   error occurs.

## Replication pipeline

The pipeline is the canonical flow for one replication session.

For the default main-trie session, the sender performs these steps:

1. Main-Data replication

    - Sender transmits hash subtries of the main data trie.
    - Receiver compares subtree hashes, stages changed/missing nodes, and
      acknowledges matching subtrees.
    - Small values are transferred inline; large values are deferred.

2. Big Value transfer

    - Sender announces the deferred values and waits for an acknowledgment.
    - Sender streams `[header][value]` records in chunks of at most 1 MiB;
      headers and values can cross chunk boundaries.
    - Receiver acknowledges each chunk and stages the values for merging.
      Large transfers use a temporary database in the receiver's storage;
      smaller transfers remain in memory. The sender waits for the final
      acknowledgment before continuing.
    - At merge, accepted values are copied into normal destination
      allocations; temporary large-value storage is then released.

3. Deleted-Items replication

    - If the sender has a deletion trie, it transmits its hash subtries.
    - Receiver compares against local deletion trie state and stages changes.

Sender then emits `COMPLETE`; receiver merges deletion data before main data
in the final transaction and replies with `COMPLETE` after a successful commit.
The sender's completion callback occurs after the receiver's acknowledgment;
applications should use a timeout
to detect a lost acknowledgment or disconnected transport. Both peers must
support this completion handshake.
If a merge transaction is rejected, the receiver reports an error. If an aspect
also rejects rollback, the transaction remains open and a subsequent receiver
`begin()` retries rollback before starting a new session.
Malformed or incomplete trie data, incomplete large-value transfers, and
missing or size-mismatched large values are reported as receiver errors rather
than silently applied. No staged updates are committed to the destination on
an interrupted or failed session. The sender reports an invalid state if an
acknowledgment arrives outside the phase that expects it.

### Replicating a byte prefix

Pass a `Slice` prefix to `sender.begin(&transport, &events, prefix)` to
replicate only keys beginning with those bytes. Keys retain their full names;
updates, deletion markers, and big values follow the same rules as whole-trie
replication. Keys outside the prefix are unaffected. An empty prefix selects
the whole trie. The sender copies the prefix for the session.

Trie-message paths are limited to 65,535 bytes and acknowledgment paths to
32,767 bytes. If a path needed by the protocol exceeds its limit, replication
reports `ReplicationError::RESOURCE_LIMIT`.

## Message exchange

Protocol message inventory (independent of section narrative):

- Sender -> receiver: `TRIE_DATA`, `BIG_VALUE_START`, `BIG_VALUE_DATA`,
  `COMPLETE`, `ERR`
- Receiver -> sender: `SUBTRIE_ACK`, `BIG_VALUE_ACK`, `COMPLETE`, `ERR`

## Receiver apply and atomicity

Receiver apply is staged and then committed atomically.

- Unmatched records are inserted into aspect-neutral staging databases in the
  receiver's storage; the wire receive buffer is reused after each message.
- Main and deletion records are staged separately.
- At completion, the receiver merges deletion records first and main records
  second, committing them in one destination transaction.

The receiver compares wire-trie hashes and tracks deferred branches without
assembling the received trie in memory.

Temporary staging databases are removed on completion or interruption.
Abandoned databases are removed when staging next opens in a later storage
generation; an orphan may remain while another process keeps the storage open.

This atomicity is a mechanism-level guarantee: Leaves ensures that a session reaches a consistent committed state in a deterministic way. The application still chooses the consistency policy and conflict-resolution strategy that determine how competing updates are interpreted and ordered.

## Tuning and configuration

Replication throughput, memory footprint, and latency are shaped by retention,
transfer sizing, and session driving strategy.

### Public tuning knobs

| Knob | Where | Effect | Trade-off |
|---|---|---|---|
| `set_retention(seconds)` | `ReplicationDB` | Controls how long deletion markers are retained before purge. | Larger values improve late-peer catch-up safety but increase deletion-trie footprint and purge work. Smaller values reduce footprint but shorten offline recovery windows. |
| `db_type` in `sender.begin(...)` | `ReplicationSender` | Selects which logical trie family is synchronized in a session. | Narrower scope can reduce transfer size and duration. |
| `prefix` in `sender.begin(...)` | `ReplicationSender` | Limits synchronization to keys starting with a byte prefix. | A narrower prefix can reduce transfer size and duration. |
| `max_rounds` in `run_replication(...)` | In-process replication helper | Bounds loop work before exit. | Higher values reduce premature exit on large sessions; lower values reduce worst-case loop time per call. |

### Internal receiver limits (not exposed by public `ReplicationReceiver` wrapper)

| Internal parameter | Default | Effect | Operational impact |
|---|---|---|---|
| `receive_buffer_size` | `64 KB` | Initial wire receive buffer size (grows as needed). | Larger initial size can reduce reallocations for larger frames; smaller size lowers baseline memory. |
| `max_payload_size` | `64 MB` | Upper bound for accepted message payload size. | Lower values tighten safety bounds but may reject larger protocol frames. |
| `max_big_value_size` | `256 MB` | Upper bound for a single streamed big value and the total aligned size of a batch. | Lower values can reject large values or batches; higher values permit larger temporary allocations. |

Notes:
- Start receiver before sender and keep transport pumping to avoid idle stalls.
- Choose retention according to worst-case peer offline duration.


## Synchronization model

Synchronization is incremental and deterministic per session:

- Sender and receiver progress by explicit message transitions.
- Ordering is controlled by FSM transitions and message typing.
- Destination updates become visible together when the session completes.
- Applications decide scheduling, retries, and peer topology.

## Transport abstraction

Replication logic does not assume TCP, WebSocket, QUIC, or shared memory.

The transport contract is abstracted through send/receive callbacks and error/event propagation. Applications can bind the same replication mechanism to different transports.

## Extensibility

Extensibility points include:

- Aspect hooks for cross-cutting instrumentation and behavior injection
- Merge/overwrite policy handlers
- Application-level conflict resolution policies

Code anchors:

- [include/leaves/intern/db/_aspect.hpp](/include/leaves/intern/db/_aspect.hpp)
- [include/leaves/intern/util/_merger.hpp](/include/leaves/intern/util/_merger.hpp)

## Implementing conflict resolution strategy

Leaves does not resolve write conflicts for you. It provides the mechanism for deterministic replication and atomic apply, but applications must define their consistency policy and conflict-resolution strategy. A typical strategy is:

1. Define domain conflict keys and ordering metadata.
2. Implement overwrite/merge policy callbacks.
3. Apply deterministic rules (for example version vectors, timestamp + tie-break key, or domain-priority ordering).
4. Record decisions for auditability where required.

### Example: deterministic last-writer-wins by logical version

```cpp
struct VersionedPolicy {
  bool may_overwrite(leaves::Slice key,
                     leaves::Slice dst_value,
                     leaves::Slice src_value) {
    auto dst_v = decode_version(dst_value);
    auto src_v = decode_version(src_value);
    return src_v >= dst_v;
  }
};
```

### Example: domain merge policy

```cpp
struct AccountBalancePolicy {
  bool may_overwrite(leaves::Slice key,
                     leaves::Slice dst_value,
                     leaves::Slice src_value) {
    auto dst = decode_account(dst_value);
    auto src = decode_account(src_value);
    if (src.ledger_epoch != dst.ledger_epoch) {
      return src.ledger_epoch > dst.ledger_epoch;
    }
    return src.sequence > dst.sequence;
  }
};
```

### Example: transport binding sketch

```cpp
struct WsTransport : ReplicationTransport {
  void send(const uint8_t* data, size_t size) override {
    websocket_send(data, size);
  }
};
```

## Related documents

- [docs/architecture/architecture.md](/docs/architecture/architecture.md)
- [docs/cpp-api.md](/docs/cpp-api.md)
- [docs/js-api.md](/docs/js-api.md)
- [docs/lessons-learned/lessons-learned.md](/docs/lessons-learned/lessons-learned.md)
- [docs/performance/performance.md](/docs/performance/performance.md)
