/*
Replication sender and receiver state machines plus session coordination.
*/
#ifndef _LEAVES__REPLICATION_FSM_HPP
#define _LEAVES__REPLICATION_FSM_HPP

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "../db/_cursor.hpp"
#include "../util/_merger.hpp"
#include "_big_value_receiver.hpp"
#include "_big_value_sender.hpp"
#include "_hash.hpp"
#include "_received_trie.hpp"
#include "_replication_protocol.hpp"
#include "_transfer.hpp"

namespace leaves {

// Receive Buffer for Zero-Copy Message Reception

// Buffer that tracks partial message reception
// The FSM allocates this buffer and provides it to the transport layer
// Transport writes directly into it, avoiding copies
struct ReceiveBuffer {
  uint8_t* _data;
  size_t _capacity;
  size_t _received;  // How much data has been received so far
  size_t _expected;  // Expected total size (from header, once known)

  ReceiveBuffer() : _data(nullptr), _capacity(0), _received(0), _expected(0) {}

  void init(uint8_t* data, size_t capacity) {
    _data = data;
    _capacity = capacity;
    _received = 0;
    _expected = 0;
  }

  // Returns pointer where transport should write next chunk
  uint8_t* write_ptr() { return _data + _received; }

  // How much space is available for writing
  size_t available() const { return _capacity - _received; }

  // How much more data is needed to complete the message
  // Returns 0 if we don't know expected size yet (need header first)
  size_t remaining() const {
    if (_expected == 0) {
      // Need at least header to know expected size
      if (_received < sizeof(ReplicationMsgHeader)) {
        return sizeof(ReplicationMsgHeader) - _received;
      }
      return 0;  // Have header but expected not set - caller should call
                 // parse_expected()
    }
    return _expected > _received ? _expected - _received : 0;
  }

  // Called by transport after writing data
  void advance(size_t bytes) { _received += bytes; }

  // Parse expected size from header once we have enough data
  // Returns true if successful, false if not enough data yet
  bool parse_expected() {
    if (_received < sizeof(ReplicationMsgHeader)) {
      return false;
    }
    auto* hdr = reinterpret_cast<const ReplicationMsgHeader*>(_data);
    if (!hdr->is_valid()) {
      return false;
    }
    _expected = sizeof(ReplicationMsgHeader) + hdr->payload_size;
    return true;
  }

  // Is the message header received?
  bool has_header() const { return _received >= sizeof(ReplicationMsgHeader); }

  // Is the complete message received?
  bool is_complete() const { return _expected > 0 && _received >= _expected; }

  // Get the complete message as a slice (only valid if is_complete())
  Slice message() const { return Slice(_data, _received); }

  // Get just the payload (only valid if is_complete())
  Slice payload() const {
    return Slice(_data + sizeof(ReplicationMsgHeader),
                 _received - sizeof(ReplicationMsgHeader));
  }

  // Reset for next message
  void reset() {
    _received = 0;
    _expected = 0;
  }

  // Check if buffer is valid
  bool is_valid() const { return _data != nullptr && _capacity > 0; }
};

// Transport Interface

// Abstract transport - the FSM tells it what to send
struct ReplicationTransport {
  virtual void send(const uint8_t* data, size_t size) = 0;
  virtual ~ReplicationTransport() = default;

  void send(Slice s) {
    send(reinterpret_cast<const uint8_t*>(s.data()), s.size());
  }
};

// Event Callbacks

// Events the FSM emits to the application
struct ReplicationEvents {
  virtual void on_complete(uint64_t session_id, size_t nodes_transferred) = 0;
  virtual void on_error(uint64_t session_id, ReplicationError error,
                        const char* reason) = 0;
  virtual void on_progress(uint64_t session_id, size_t bytes_transferred,
                           size_t nodes_transferred) = 0;
  virtual ~ReplicationEvents() = default;
};

// Message Builder Helper

struct ReplicationMsgBuilder {
  std::vector<uint8_t> _buffer;

  void begin(ReplicationMsgType type, uint64_t session_id) {
    _buffer.clear();
    _buffer.resize(sizeof(ReplicationMsgHeader));

    auto* hdr = reinterpret_cast<ReplicationMsgHeader*>(_buffer.data());
    hdr->magic = REPLICATION_MSG_MAGIC;
    hdr->msg_type = static_cast<uint8_t>(type);
    hdr->session_id = session_id;
    hdr->payload_size = 0;
    hdr->version = REPLICATION_PROTOCOL_VERSION;
    std::memset(hdr->reserved, 0, sizeof(hdr->reserved));
  }

  void append_payload(const uint8_t* data, size_t size) {
    size_t offset = _buffer.size();
    _buffer.resize(offset + size);
    std::memcpy(_buffer.data() + offset, data, size);

    auto* hdr = (ReplicationMsgHeader*)_buffer.data();
    hdr->payload_size = _buffer.size() - sizeof(ReplicationMsgHeader);
  }

  void append_payload(Slice s) { append_payload((uint8_t*)s.data(), s.size()); }

  Slice finalize() { return Slice(_buffer.data(), _buffer.size()); }
  const uint8_t* data() const { return _buffer.data(); }
  size_t size() const { return _buffer.size(); }
};

// Message Parser Helper

inline const ReplicationMsgHeader* parse_replication_msg(const uint8_t* data,
                                                         size_t size,
                                                         Slice* out_payload) {
  if (size < sizeof(ReplicationMsgHeader)) {
    return nullptr;
  }

  const auto* hdr = reinterpret_cast<const ReplicationMsgHeader*>(data);

  if (!hdr->is_valid()) {
    return nullptr;
  }

  size_t expected_size = sizeof(ReplicationMsgHeader) + hdr->payload_size;
  if (size < expected_size) {
    return nullptr;
  }

  if (out_payload) {
    *out_payload =
        Slice(data + sizeof(ReplicationMsgHeader), hdr->payload_size);
  }

  return hdr;
}

// Sender FSM

template <typename DB>
struct ReplicationSenderFSM {
  using Sender = TransferTrieSender<DB>;
  using Transfer = ReplicationTransferTrie<>;

  enum class State {
    IDLE,                          // Not started
    SENDING,                       // Sending trie data
    AWAITING_RESPONSE,             // Waiting for SUBTRIE_ACK
    AWAITING_BIG_VALUE_START_ACK,  // Waiting for BIG_VALUE_ACK after START
    SENDING_BIG_VALUES,            // Sending big value data
    AWAITING_BIG_VALUE_ACK,        // Waiting for BIG_VALUE_ACK
    AWAITING_COMPLETE,             // Waiting for receiver's commit acknowledgment
    COMPLETE,                      // Replication finished
    ERR                            // Error occurred
  };

  // Constants for big value streaming
  static constexpr size_t BIG_VALUE_CHUNK_SIZE = 1024 * 1024;  // 1MB per chunk

  DB* _db;
  typename DB::txn_ptr _txn;
  ReplicationTransport* _transport;
  ReplicationEvents* _events;
  Sender _sender;
  ReplicationMsgBuilder _msg_builder;
  State _state;
  uint64_t _session_id;
  size_t _total_nodes;
  size_t _total_bytes;
  ReplicationError _error;
  DbType _db_type;
  std::string _prefix;

  _BigValueSender<Sender> _big_value_sender;

  // Activity tracking for application-level timeouts
  std::chrono::steady_clock::time_point _last_activity;

  ReplicationSenderFSM(DB* db, size_t buffer_size = Transfer::DEFAULT_MAX_SIZE)
      : _db(db),
        _txn(nullptr),
        _transport(nullptr),
        _events(nullptr),
        _sender(db, typename DB::txn_ptr(nullptr), buffer_size),
        _state(State::IDLE),
        _session_id(0),
        _total_nodes(0),
        _total_bytes(0),
        _error(ReplicationError::NONE),
        _db_type(DbType::DB_MAIN),
        _last_activity(std::chrono::steady_clock::now()) {}

  ~ReplicationSenderFSM() {
    if (_txn) _db->release_hash_trie(_txn);
  }

  // Start replication
  void begin(ReplicationTransport* transport, ReplicationEvents* events,
             DbType db_type = DbType::DB_MAIN,
             const Slice& prefix = Slice()) {
    _transport = transport;
    _events = events;
    _prefix.clear();
    if (!prefix.empty()) _prefix.assign(prefix.data(), prefix.size());

    // Acquire the _hash trie — updates it synchronously if stale, then pins
    // the matching txn for the duration of this replication session.
    _txn = _db->acquire_hash_trie();
    _sender._txn = _txn;
    _state = State::SENDING;
    _total_nodes = 0;
    _total_bytes = 0;
    _error = ReplicationError::NONE;
    _db_type = db_type;
    _last_activity = std::chrono::steady_clock::now();

    _sender.begin(db_type, Slice(_prefix));
    _session_id = _sender.session_id();

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Sender begin: session_id=%llu db_type=%d\n",
                        (unsigned long long)_session_id, (int)db_type);

    _send_next_buffer();
  }

  // Called by transport layer when a message is received
  void on_message_received(const uint8_t* data, size_t size) {
    Slice payload;
    const auto* hdr = parse_replication_msg(data, size, &payload);

    if (!hdr) {
      _transition_to_error(ReplicationError::INVALID_MESSAGE,
                           "Failed to parse message");
      return;
    }

    if (hdr->session_id != _session_id) {
      _transition_to_error(ReplicationError::SESSION_MISMATCH,
                           "Session ID mismatch");
      return;
    }

    _last_activity = std::chrono::steady_clock::now();

    auto msg_type = static_cast<ReplicationMsgType>(hdr->msg_type);

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Sender received message: type=%u session_id=%llu "
                        "payload_size=%u state=%u\n",
                        (unsigned)msg_type, (unsigned long long)hdr->session_id,
                        (unsigned)hdr->payload_size, (unsigned)_state);

    switch (_state) {
      case State::AWAITING_RESPONSE:
      case State::AWAITING_BIG_VALUE_START_ACK:
      case State::AWAITING_BIG_VALUE_ACK:
      case State::AWAITING_COMPLETE:
        _handle_response(msg_type, payload);
        break;

      case State::SENDING:  // LCOV_EXCL_LINE
      case State::SENDING_BIG_VALUES:
        // Unexpected message while sending
        _transition_to_error(ReplicationError::INVALID_STATE,  // LCOV_EXCL_LINE
                             "Received message while sending");
        break;  // LCOV_EXCL_LINE

      case State::IDLE:
        // Already completed, ignore any late messages
        break;

      default:
        _transition_to_error(ReplicationError::INVALID_STATE,
                             "Received message in invalid state");
        break;
    }
  }

  State state() const { return _state; }
  uint64_t session_id() const { return _session_id; }
  ReplicationError error() const { return _error; }

  // Time of last received message (for application-level timeout detection)
  std::chrono::steady_clock::time_point last_activity() const {
    return _last_activity;
  }

  void _handle_response(ReplicationMsgType msg_type, const Slice& payload) {
    if ((_state == State::AWAITING_COMPLETE &&
         msg_type != ReplicationMsgType::COMPLETE &&
         msg_type != ReplicationMsgType::ERR) ||
        (msg_type == ReplicationMsgType::COMPLETE &&
         _state != State::AWAITING_COMPLETE) ||
        (msg_type == ReplicationMsgType::SUBTRIE_ACK &&
         _state != State::AWAITING_RESPONSE) ||
        (msg_type == ReplicationMsgType::BIG_VALUE_ACK &&
         _state != State::AWAITING_BIG_VALUE_START_ACK &&
         _state != State::AWAITING_BIG_VALUE_ACK)) {
      _transition_to_error(ReplicationError::INVALID_STATE,
                           "Unexpected response for replication state");
      return;
    }
    switch (msg_type) {
      case ReplicationMsgType::COMPLETE:
        LEAVES_INTERNAL_LOG(
            LEAVES_LOG_DEBUG,
            "Sender received COMPLETE: session_id=%llu total_nodes=%zu\n",
            (unsigned long long)_session_id, _total_nodes);
        _state = State::IDLE;
        if (_events) {
          _events->on_complete(_session_id, _total_nodes);
        }
        break;

      case ReplicationMsgType::SUBTRIE_ACK:
        _handle_subtrie_ack(payload);
        break;

      case ReplicationMsgType::BIG_VALUE_ACK:
        _handle_big_value_ack();
        break;

      case ReplicationMsgType::ERR:
        LEAVES_INTERNAL_LOG(
            LEAVES_LOG_ERROR,
            "[dbg] Sender received ERROR: session_id=%llu error=%d\n",
            (unsigned long long)_session_id,
            payload.size() > 0 ? (int)payload.data()[0] : -1);
        _db->release_hash_trie(_txn);
        _state = State::ERR;
        _error = payload.size() > 0
                     ? static_cast<ReplicationError>(payload.data()[0])
                     : ReplicationError::INTERNAL_ERROR;
        if (_events) {
          _events->on_error(_session_id, _error, "Remote error");
        }
        break;

      default:
        _transition_to_error(ReplicationError::INVALID_MESSAGE,
                             "Unexpected message type");
        break;
    }
  }

  void _handle_subtrie_ack(const Slice& payload) {
    // Parse SUBTRIE_ACK message (same format as old REQUEST_CHILDREN)
    RequestChildrenHeader req_hdr;
    if (!parse_request_children(payload, &req_hdr)) {
      _transition_to_error(ReplicationError::INVALID_MESSAGE,
                           "Failed to parse SUBTRIE_ACK");
      return;
    }

    // Pass iterator to sender - ACKed paths will be pruned from pending
    auto iter = request_children_iterator(payload, req_hdr);
    _sender.process_ack(iter);

    // Check for malformed message (bounds violation during iteration)
    if (iter.error()) {
      _transition_to_error(ReplicationError::INVALID_MESSAGE,  // LCOV_EXCL_LINE
                           "Malformed SUBTRIE_ACK: path length exceeds buffer");
      return;  // LCOV_EXCL_LINE
    }

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Sender SUBTRIE_ACK: session_id=%llu has_pending=%d "
                        "has_pending_bv=%d\n",
                        (unsigned long long)_session_id,
                        (int)_sender.has_pending(),
                        (int)_sender.has_pending_big_values());

    // Continue sending remaining nodes
    if (_sender.has_pending()) {
      _state = State::SENDING;
      _send_next_buffer();
    } else if (_sender.has_pending_big_values()) {
      // Trie sync done, now send big value start announcement
      _send_big_value_start();
    } else {
      // All done
      _send_complete();
    }
  }

  void _send_next_buffer() {
    // With the new strategy, each fill_buffer() produces exactly one complete
    // subtrie The subtrie_path in the header identifies where it connects to
    // the parent
    size_t node_count;
    try {
      node_count = _sender.fill_buffer();
    } catch (const std::length_error& e) {
      _transition_to_error(ReplicationError::RESOURCE_LIMIT, e.what());
      return;
    }
    Slice buffer = _sender.finalize();

    _total_nodes += node_count;
    _total_bytes += buffer.size();

    LEAVES_INTERNAL_LOG(
        LEAVES_LOG_DEBUG,
        "Sender sending buffer: session_id=%llu nodes=%zu bytes=%zu\n",
        (unsigned long long)_session_id, node_count, buffer.size());

    // Wrap in message envelope and send
    _msg_builder.begin(ReplicationMsgType::TRIE_DATA, _session_id);
    _msg_builder.append_payload(buffer);
    _transport->send(_msg_builder.data(), _msg_builder.size());

    if (_events) {
      _events->on_progress(_session_id, _total_bytes, _total_nodes);
    }

    // Transition to awaiting response
    _state = State::AWAITING_RESPONSE;
  }

  // Send BIG_VALUE_START message with total count and aligned size
  void _send_big_value_start() {
    const auto& big_values = _sender.pending_big_values();
    if (big_values.empty()) {  // LCOV_EXCL_LINE
      _send_complete();        // LCOV_EXCL_LINE
      return;                  // LCOV_EXCL_LINE
    }

    BigValueStartHeader hdr = _big_value_sender.begin(_sender);

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Sender sending BIG_VALUE_START: session_id=%llu "
                        "count=%zu total_aligned_size=%llu\n",
                        (unsigned long long)_session_id, big_values.size(),
                        (unsigned long long)hdr.total_aligned_size);

    // Send BIG_VALUE_START message
    _msg_builder.begin(ReplicationMsgType::BIG_VALUE_START, _session_id);
    _msg_builder.append_payload((const uint8_t*)&hdr, sizeof(hdr));
    _transport->send(_msg_builder.data(), _msg_builder.size());

    _state = State::AWAITING_BIG_VALUE_START_ACK;
  }

  // Handle BIG_VALUE_ACK - either continue sending or complete
  void _handle_big_value_ack() {
    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Sender BIG_VALUE_ACK: session_id=%llu state=%u\n",
                        (unsigned long long)_session_id, (unsigned)_state);

    if (_state == State::AWAITING_BIG_VALUE_ACK &&
        _big_value_sender.complete(_sender)) {
      _sender.clear_pending_big_values();
      _send_complete();
    } else {
      _state = State::SENDING_BIG_VALUES;
      _send_big_value_chunk();
    }
  }

  // Send a chunk of the big value stream (up to BIG_VALUE_CHUNK_SIZE bytes)
  // Stream format: [header1][data1][header2][data2]...
  // Headers and values may span chunk boundaries
  void _send_big_value_chunk() {
    if (_big_value_sender.complete(_sender)) {  // LCOV_EXCL_LINE
      // All values sent
      _sender.clear_pending_big_values();  // LCOV_EXCL_LINE
      _send_complete();                    // LCOV_EXCL_LINE
      return;                              // LCOV_EXCL_LINE
    }

    _msg_builder.begin(ReplicationMsgType::BIG_VALUE_DATA, _session_id);

    _total_bytes += _big_value_sender.append_chunk(
        _sender, _msg_builder, BIG_VALUE_CHUNK_SIZE);

    _transport->send(_msg_builder.data(), _msg_builder.size());

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Sender sent BIG_VALUE_DATA: session_id=%llu "
                        "chunk_bytes=%zu\n",
                        (unsigned long long)_session_id,
                        _msg_builder.size() - sizeof(ReplicationMsgHeader));

    if (_events) {
      _events->on_progress(_session_id, _total_bytes, _total_nodes);
    }

    _state = State::AWAITING_BIG_VALUE_ACK;
  }

  void _send_complete() {
    // If we just finished the main trie, check for deletion trie
    if (_db_type == DbType::DB_MAIN) {
      if (_start_deletion_phase()) return;
    }

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Sender sending COMPLETE: session_id=%llu db_type=%d "
                        "total_nodes=%zu total_bytes=%zu\n",
                        (unsigned long long)_session_id, (int)_db_type,
                        _total_nodes, _total_bytes);

    _db->release_hash_trie(_txn);
    _state = State::AWAITING_COMPLETE;
    _msg_builder.begin(ReplicationMsgType::COMPLETE, _session_id);
    _transport->send(_msg_builder.data(), _msg_builder.size());
  }

  // Check if deletion trie needs to be sent; if so, start sending it.
  // Returns true if deletion phase was started.
  bool _start_deletion_phase() {
    if constexpr (requires { _txn->deletion_root; }) {
      if (_txn->deletion_root) {
        LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                            "Sender starting deletion phase: session_id=%llu\n",
                            (unsigned long long)_session_id);
        _db_type = DbType::DB_DELETION;
        _sender.begin(_db_type, Slice(_prefix));
        _state = State::SENDING;
        _send_next_buffer();
        return true;
      }
    }
    return false;
  }

  void _transition_to_error(ReplicationError error, const char* reason) {
    LEAVES_INTERNAL_LOG(
        LEAVES_LOG_ERROR,
        "[dbg] Sender error: session_id=%llu error=%d reason=%s\n",
        (unsigned long long)_session_id, (int)error, reason ? reason : "");
    _db->release_hash_trie(_txn);
    _state = State::ERR;
    _error = error;

    // Send error to remote
    _msg_builder.begin(ReplicationMsgType::ERR, _session_id);
    uint8_t err_byte = static_cast<uint8_t>(error);
    _msg_builder.append_payload(&err_byte, 1);
    _transport->send(_msg_builder.data(), _msg_builder.size());

    if (_events) {
      _events->on_error(_session_id, error, reason);
    }
  }
};

// Receiver FSM

// Default overwrite handler for replication - always accepts source (wire) data
// Inherits free_big from StandardMergePolicy; overrides migrate_big_value for
// wire format
template <typename DstDB>
struct ReplicationMergePolicy : public StandardMergePolicy {
  using InternalCursor = _Cursor<typename DstDB::CursorTraits>;
  using BigMemory = _BigMemory<InternalCursor>;
  using BigValue = typename BigMemory::BigValue;
  struct ChunkData {
    char data;
  };
  using Aspect = typename DstDB::Aspect;
  using CursorContext = typename Aspect::CursorContext;

  const _BigValueReceiver<DstDB>* big_value_receiver = nullptr;
  typename DstDB::Traits::template Pointer<_BigValueChunk> _staged_value_owner;

  // Internal cursor pointing at main trie root — set during deletion phase
  // merge so that may_add_leaf can delete keys from main when merging new
  // deletion records.  Uses _Cursor (non-transactional) to avoid conflicting
  // with the already-active write transaction.
  InternalCursor* main_cursor = nullptr;

  // BigMemory for freeing big values when deleting keys from main trie
  BigMemory* bigmemory = nullptr;

  // Cursor over the local deletion snapshot, valid during a merge only.
  InternalCursor* _deletion_cursor = nullptr;

  // Aspect-based merge policy (owned by _DB, accessed via pointer)
  Aspect* aspect = nullptr;
  [[no_unique_address]] CursorContext _merge_context;

  // Main trie merge: check aspect before overwriting existing leaf
  bool may_overwrite(const std::string& key, const Slice& dst, const Slice& src,
                     bool dst_is_big, bool src_is_big) {
    if (!main_cursor) {
      // main_cursor == nullptr means we are merging the main trie
      return aspect->may_merge_overwrite(Slice(key), dst, dst_is_big, src,
                                         src_is_big, _merge_context);
    }
    return true;
  }

  // When merging the deletion trie, new deletion keys trigger removal
  // from the main trie within the same transaction.
  // When merging the main trie, delegates to the aspect.
  bool may_add_leaf(const std::string& key, const Slice& src, bool is_big) {
    if (main_cursor) {
      // Deletion trie merge — consult may_merge_delete
      // The deletion entry value is [uint64_le timestamp][meta...]
      Slice meta;
      if (src.size() > sizeof(uint64_t)) {
        meta =
            Slice(src.data() + sizeof(uint64_t), src.size() - sizeof(uint64_t));
      }
      if (!aspect->may_merge_delete(Slice(key), meta, _merge_context)) {
        return false;  // aspect rejected this deletion
      }

      main_cursor->find(Slice(key));
      if (main_cursor->is_valid()) {
        // Free big value storage before deleting, otherwise it leaks
        auto& back = main_cursor->stack.back();
        if (back.leaf()->is_big() && bigmemory) {
          BigValue* bvalue = (BigValue*)back.leaf()->vdata();
          bigmemory->free(bvalue);
        }
        main_cursor->remove();
      }
    } else {
      // Main trie merge — reject items the local client has already deleted
      if (_deletion_cursor) {
        _deletion_cursor->find(Slice(key));
        if (_deletion_cursor->is_valid()) return false;
      }
      if (!aspect->may_merge_add(Slice(key), src, is_big, _merge_context)) {
        return false;
      }
    }
    return true;
  }

  template <typename LeafNode, typename SrcCursor>
  MigratedValue source_value(LeafNode& leaf, SrcCursor& src_cursor) {
    Slice value = leaf.value();
    if (leaf.is_big()) {
      auto* big = reinterpret_cast<_BigValue*>(leaf.vdata());
      _staged_value_owner = big->data(src_cursor._db);
      value = Slice(static_cast<char*>(_staged_value_owner), big->value_size);
    } else {
      _staged_value_owner = nullptr;
    }
    if (value.empty() || (value.data()[0] != 0 && value.data()[0] != 1))
      throw std::runtime_error("Invalid staged replication value");
    bool is_big = value.data()[0] == 1;
    return {Slice(value.data() + 1, value.size() - 1), is_big};
  }

  // Copy a received wire-format big value into destination storage.
  template <typename LeafNode, typename SrcCursor, typename DstCursor>
  MigratedValue migrate_big_value(LeafNode& leaf, SrcCursor& src_cursor,
                                  DstCursor& dst_cursor) {
    if (!big_value_receiver) {
      throw std::runtime_error("Big value storage is unavailable");
    }

    auto value = source_value(leaf, src_cursor);
    if (!value.is_big || value.data.size() < sizeof(BigValueDataHeader))
      throw std::runtime_error("Invalid staged big value");
    const auto* bv =
        reinterpret_cast<const BigValueDataHeader*>(value.data.data());
    uint64_t wire_offset = bv->wire_chunk_offset;
    uint32_t value_size = bv->value_size;

    const auto& offsets = big_value_receiver->offsets();
    auto it = offsets.find(wire_offset);
    if (it == offsets.end()) {
      throw std::runtime_error("Received big value is missing");
    }
    if (it->second.size != value_size)
      throw std::runtime_error("Received big value size does not match leaf");

    if constexpr (requires(DstCursor& c) {
                    c.get_bigmemory();
                    c._db;
                  }) {
      const char* src_data = big_value_receiver->data(it->second);
      dst_cursor.get_bigmemory().alloc(value_size, &_big_value_storage);
      offset_t dst_offset(_big_value_storage.chunk_offset);
      auto dst_data =
          dst_cursor._db->template resolve<ChunkData>(&dst_offset, WRITE);
      dst_cursor._db->copy((char*)dst_data, src_data, value_size);
    } else {
      throw std::runtime_error("Destination cannot store big values");
    }

    return {Slice((uint8_t*)&_big_value_storage, sizeof(_BigValue)), true};
  }
};

template <typename DB, typename MergePolicy = ReplicationMergePolicy<DB>>
struct ReplicationReceiverFSM {
  using Traits = typename DB::Traits;
  using Transfer = ReplicationTransferTrie<Traits::MAX_KEY_SIZE>;
  using LocalCursor = typename DB::Cursor;
  using BigValueRx = _BigValueReceiver<DB>;

  enum class State {
    IDLE,                  // Not started
    RECEIVING,             // Receiving and processing trie data
    RECEIVING_BIG_VALUES,  // Receiving big value data
    COMPLETE,              // Replication finished
    ERR                    // Error occurred
  };

  DB* _db;
  typename DB::txn_ptr _txn;
  typename DB::cursor_ptr _cursor;
  ReplicationMsgBuilder _msg_builder;
  RequestChildrenBuilder _request_builder;
  ReplicationTransport* _transport;
  ReplicationEvents* _events;
  State _state;
  uint64_t _session_id;
  size_t _total_nodes;
  size_t _total_bytes;
  ReplicationError _error;
  DbType _current_db_type;  // Tracks which trie we're currently receiving
  size_t _max_payload_size;  // Max single-message payload size (reject larger)
  // Activity tracking for application-level timeouts
  std::chrono::steady_clock::time_point _last_activity;

  _HashLookup<DB> _hash_lookup;
  BigValueRx _big_value;
  _ReceivedReplicationTrie<DB> _main_trie;
  _ReceivedReplicationTrie<DB> _deletion_trie;
  std::vector<uint8_t> _incoming_buffer;
  ReceiveBuffer _receive_buffer;
  size_t _initial_buffer_size;
  static constexpr size_t DEFAULT_RECEIVE_BUFFER_SIZE =
      64 * 1024;  // 64KB, grows as needed

  // Overwrite handler for merge conflicts
  MergePolicy _merge_policy;

  static constexpr size_t DEFAULT_MAX_PAYLOAD_SIZE = 64 * 1024 * 1024;  // 64MB
  static constexpr size_t DEFAULT_MAX_BIG_VALUE_SIZE =
      256 * 1024 * 1024;  // 256MB

  ReplicationReceiverFSM(
      DB* db, MergePolicy handler = MergePolicy(),
      size_t receive_buffer_size = DEFAULT_RECEIVE_BUFFER_SIZE,
      size_t max_payload_size = DEFAULT_MAX_PAYLOAD_SIZE,
      size_t max_big_value_size = DEFAULT_MAX_BIG_VALUE_SIZE)
      : _db(db),
        _txn(nullptr),
        _cursor(db->create_cursor()),
        _transport(nullptr),
        _events(nullptr),
        _state(State::IDLE),
        _session_id(0),
        _total_nodes(0),
        _total_bytes(0),
        _error(ReplicationError::NONE),
        _current_db_type(DbType::DB_MAIN),
        _max_payload_size(max_payload_size),
        _last_activity(std::chrono::steady_clock::now()),
        _hash_lookup(db, &db->_header->hash_control.hash_root),
        _big_value(db, max_big_value_size),
        _main_trie(db, _hash_lookup, max_big_value_size),
        _deletion_trie(db, _hash_lookup, max_big_value_size),
        _incoming_buffer(receive_buffer_size),
        _initial_buffer_size(receive_buffer_size),
        _merge_policy(std::move(handler)) {
    // Allocate first receive buffer
    _alloc_receive_buffer();

    // Wire up the aspect from the DB for merge decisions
    _merge_policy.aspect = &_db->aspect();
    _merge_policy.big_value_receiver = &_big_value;
    _db->aspect().init_cursor_context(_merge_policy._merge_context);
  }

  ~ReplicationReceiverFSM() {
    if (_txn) {
      _db->release_hash_trie(_txn);
    }
  }

  // Non-copyable, non-movable (owns receive state)
  ReplicationReceiverFSM(const ReplicationReceiverFSM&) = delete;
  ReplicationReceiverFSM& operator=(const ReplicationReceiverFSM&) = delete;
  ReplicationReceiverFSM(ReplicationReceiverFSM&&) = delete;
  ReplicationReceiverFSM& operator=(ReplicationReceiverFSM&&) = delete;

  // Received nodes are copied into phase storage, so this buffer is reusable.
  void _alloc_receive_buffer() {
    if (_incoming_buffer.empty()) _incoming_buffer.resize(_initial_buffer_size);
    _receive_buffer.init(_incoming_buffer.data(), _incoming_buffer.size());
  }

  _ReceivedReplicationTrie<DB>& _phase() {
    return _current_db_type == DbType::DB_DELETION ? _deletion_trie
                                                   : _main_trie;
  }

  // Start receiving - called when ready to accept data
  void begin(ReplicationTransport* transport, ReplicationEvents* events) {
    _transport = transport;
    _events = events;
    _session_id = 0;

    // A previous failed merge may still own its transaction if an aspect
    // vetoed rollback. Retry cleanup before starting another session.
    if (_cursor->is_transaction_active()) {
      bool rolled_back;
      try {
        rolled_back = _cursor->rollback(TransactionOrigin::merge);
      } catch (const std::exception& e) {
        _transition_to_error(ReplicationError::INTERNAL_ERROR, e.what());
        return;
      }
      if (!rolled_back) {
        _transition_to_error(ReplicationError::INTERNAL_ERROR,
                             "Replication merge rollback rejected");
        return;
      }
    }

    // Acquire the _hash trie — updates it synchronously if stale, then pins
    // the matching txn for the duration of this replication session.
    _txn = _db->acquire_hash_trie();
    _state = State::RECEIVING;
    _total_nodes = 0;
    _total_bytes = 0;
    _error = ReplicationError::NONE;
    _current_db_type = DbType::DB_MAIN;
    _last_activity = std::chrono::steady_clock::now();

    _clear_trie_state();
    _alloc_receive_buffer();

    // Reset _hash lookup for fresh session (root may have changed)
    _hash_lookup.set_root(&_db->_header->hash_control.hash_root);

    // Reset temporary large-value storage for the new session.
    _big_value.begin_session();

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Receiver begin: awaiting first message\n");
  }

  // Zero-Copy Receive Interface
  // The transport layer uses these methods to write directly into FSM's buffer:
  // 1. Call receive_buffer() to get the buffer
  // 2. Write data to buffer.write_ptr(), up to buffer.available() bytes
  // 3. Call buffer.advance(bytes_written) after each write
  // 4. Call on_data_received() after each write to check if message is complete
  // 5. When on_data_received() returns true, the message has been processed

  // Get the receive buffer for zero-copy reception
  ReceiveBuffer& receive_buffer() { return _receive_buffer; }

  // Called by transport after writing data to the receive buffer
  // Returns true if a complete message was processed (buffer is reset for next
  // message) Returns false if more data is needed
  bool on_data_received() {
    // Try to parse expected size if we don't have it yet
    if (!_receive_buffer.has_header()) {
      return false;  // Need more data for header
    }

    if (_receive_buffer._expected == 0) {
      if (!_receive_buffer.parse_expected()) {
        _transition_to_error(ReplicationError::INVALID_MESSAGE,
                             "Invalid message header");
        return true;  // Error is a "complete" state
      }

      // Reject messages that exceed the configured payload limit
      size_t payload_size =
          _receive_buffer._expected - sizeof(ReplicationMsgHeader);
      if (payload_size > _max_payload_size) {
        _transition_to_error(ReplicationError::PAYLOAD_TOO_LARGE,
                             "Message payload exceeds size limit");
        return true;
      }

      // Check if message fits in current buffer
      if (_receive_buffer._expected > _receive_buffer._capacity) {
        // Need to grow the current buffer
        _incoming_buffer.resize(_receive_buffer._expected);
        // Data is already at the beginning, just update the buffer pointer
        _receive_buffer._data = _incoming_buffer.data();
        _receive_buffer._capacity = _incoming_buffer.size();
      }
    }

    if (!_receive_buffer.is_complete()) {
      return false;  // Need more data
    }

    _process_received_message();

    _alloc_receive_buffer();
    return true;
  }

  // Process a complete message from the receive buffer
  void _process_received_message() {
    auto* hdr = (ReplicationMsgHeader*)_receive_buffer._data;

    // Validate header
    if (!hdr->is_valid()) {  // LCOV_EXCL_LINE — caught earlier by
                             // parse_expected
      _transition_to_error(ReplicationError::INVALID_MESSAGE,  // LCOV_EXCL_LINE
                           "Invalid message magic");
      return;  // LCOV_EXCL_LINE
    }

    // First message sets session ID
    if (_session_id == 0) {
      _session_id = hdr->session_id;
    } else if (hdr->session_id != _session_id) {
      _transition_to_error(ReplicationError::SESSION_MISMATCH,
                           "Session ID mismatch");
      return;
    }

    _last_activity = std::chrono::steady_clock::now();

    auto msg_type = static_cast<ReplicationMsgType>(hdr->msg_type);
    Slice payload = _receive_buffer.payload();

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Receiver processing message: type=%u session_id=%llu "
                        "payload_size=%zu state=%u\n",
                        (unsigned)msg_type, (unsigned long long)_session_id,
                        payload.size(), (unsigned)_state);

    switch (_state) {
      case State::RECEIVING:
      case State::RECEIVING_BIG_VALUES:
        _handle_incoming(msg_type, payload);
        break;

      case State::IDLE:
        // Already completed, ignore any late messages
        break;

      default:
        _transition_to_error(ReplicationError::INVALID_STATE,
                             "Received message in invalid state");
        break;
    }
  }

  State state() const { return _state; }
  uint64_t session_id() const { return _session_id; }
  ReplicationError error() const { return _error; }

  // Time of last received message (for application-level timeout detection)
  std::chrono::steady_clock::time_point last_activity() const {
    return _last_activity;
  }

  void _handle_incoming(ReplicationMsgType msg_type, const Slice& payload) {
    switch (msg_type) {
      case ReplicationMsgType::TRIE_DATA:
        if (_state != State::RECEIVING) {
          _transition_to_error(ReplicationError::INVALID_STATE,
                               "Trie data received during big value transfer");
          break;
        }
        _handle_trie_data(payload);
        break;

      case ReplicationMsgType::BIG_VALUE_START:
        if (_state != State::RECEIVING) {
          _transition_to_error(ReplicationError::INVALID_STATE,
                               "Big value transfer already in progress");
          break;
        }
        _handle_big_value_start(payload);
        break;

      case ReplicationMsgType::BIG_VALUE_DATA:
        if (_state != State::RECEIVING_BIG_VALUES) {
          _transition_to_error(ReplicationError::INVALID_STATE,
                               "Big value data received without a start");
          break;
        }
        _handle_big_value_data(payload);
        break;

      case ReplicationMsgType::COMPLETE:
        if (_main_trie.pending_children || _deletion_trie.pending_children) {
          _transition_to_error(ReplicationError::INVALID_MESSAGE,
                               "Replication completed before trie data arrived");
          break;
        }
        if (_main_trie.awaiting_big_values ||
            _deletion_trie.awaiting_big_values ||
            _state == State::RECEIVING_BIG_VALUES) {
          _transition_to_error(ReplicationError::INVALID_MESSAGE,
                               "Replication completed before big values arrived");
          break;
        }
        LEAVES_INTERNAL_LOG(
            LEAVES_LOG_DEBUG,
            "Receiver COMPLETE: session_id=%llu merging all phases\n",
            (unsigned long long)_session_id);
        // Sender indicates sync is complete — merge all pending main and
        // current temp data in one short atomic transaction.
        if (!_merge_all_phases()) break;  // error already reported
        _clear_trie_state();
        _big_value.finish_session();
        _db->release_hash_trie(_txn);
        _state = State::IDLE;
        _msg_builder.begin(ReplicationMsgType::COMPLETE, _session_id);
        _transport->send(_msg_builder.data(), _msg_builder.size());
        if (_events) {
          _events->on_complete(_session_id, _total_nodes);
        }
        break;

      case ReplicationMsgType::ERR:
        LEAVES_INTERNAL_LOG(LEAVES_LOG_ERROR,
                            "[dbg] Receiver ERROR: session_id=%llu error=%d\n",
                            (unsigned long long)_session_id,
                            payload.size() > 0 ? (int)payload.data()[0] : -1);
        _db->release_hash_trie(_txn);
        _big_value.abort();
        _clear_trie_state();
        _state = State::ERR;
        _error = payload.size() > 0
                     ? static_cast<ReplicationError>(payload.data()[0])
                     : ReplicationError::INTERNAL_ERROR;
        if (_events) {
          _events->on_error(_session_id, _error, "Remote error");
        }
        break;

      default:
        _transition_to_error(ReplicationError::INVALID_MESSAGE,
                             "Unexpected message type");
        break;
    }
  }

   void _handle_trie_data(const Slice& payload) {
    Slice subtrie_path;
    const TransferTrieHeader* hdr =
        Transfer::parse_header(payload, &subtrie_path);

    if (!hdr) {
      _transition_to_error(ReplicationError::INVALID_MESSAGE,
                           "Failed to parse TRIE_DATA header");
      return;
    }

    // Detect transition from main trie to deletion trie
    auto msg_db_type = static_cast<DbType>(hdr->db_type);
    if (msg_db_type != _current_db_type) {
      if (_phase().pending_children || _phase().awaiting_big_values) {
        _transition_to_error(ReplicationError::INVALID_MESSAGE,
                             "Replication changed phase before data arrived");
        return;
      }
      _transition_db_type(msg_db_type);
    }

    _total_bytes += payload.size();
    _total_nodes += hdr->node_count;

    LEAVES_INTERNAL_LOG(
        LEAVES_LOG_DEBUG,
        "Receiver TRIE_DATA: session_id=%llu db_type=%d node_count=%u "
        "path='%.*s' pending_children=%zu new_leaves=%zu\n",
        (unsigned long long)_session_id, (int)_current_db_type,
        (unsigned)hdr->node_count, (int)subtrie_path.size(),
        subtrie_path.data(), _phase().pending_children, _phase().new_leaves);

    if (_events) {
      _events->on_progress(_session_id, _total_bytes, _total_nodes);
    }

    // Process nodes: compare hashes and collect paths where we differ
    _process_received_nodes(payload, *hdr, subtrie_path);
  }

  void _handle_big_value_start(const Slice& payload) {
    auto err = _big_value.begin(payload);
    if (err) {
      _transition_to_error(err.code, err.message.c_str());
      return;
    }
    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Receiver BIG_VALUE_START: session_id=%llu\n",
                        (unsigned long long)_session_id);
    _state = State::RECEIVING_BIG_VALUES;
    _send_big_value_ack();
  }

  void _handle_big_value_data(const Slice& payload) {
    size_t bytes_delta = 0;
    bool all_received = false;
    auto err = _big_value.append(payload, bytes_delta, all_received);
    if (err) {
      _transition_to_error(err.code, err.message.c_str());
      return;
    }
    _total_bytes += bytes_delta;

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Receiver BIG_VALUE_DATA: session_id=%llu "
                        "bytes_delta=%zu all_received=%d\n",
                        (unsigned long long)_session_id, bytes_delta,
                        (int)all_received);

    if (_events) {
      _events->on_progress(_session_id, _total_bytes, _total_nodes);
    }

    if (all_received) {
      _phase().awaiting_big_values = false;
      _state = State::RECEIVING;
    }
    _send_big_value_ack();
  }

  void _send_big_value_ack() {
    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Receiver sending BIG_VALUE_ACK: session_id=%llu\n",
                        (unsigned long long)_session_id);
    _msg_builder.begin(ReplicationMsgType::BIG_VALUE_ACK, _session_id);
    _transport->send(_msg_builder.data(), _msg_builder.size());
  }

  void _process_received_nodes(const Slice& payload,
                               const TransferTrieHeader& hdr,
                               const Slice& path) {
    if (hdr.node_count == 0) {
      if (hdr.root || !_phase().first_trie || _phase().pending_children) {
        _transition_to_error(ReplicationError::INVALID_MESSAGE,
                             "Unexpected empty trie fragment");
        return;
      }
      _send_prune_ack();
      return;
    }
    if (!hdr.root) {
      _transition_to_error(ReplicationError::INVALID_MESSAGE,
                           "Trie fragment has no root");
      return;
    }

    auto& phase = _phase();
    if (phase.first_trie) {
      _cursor->update();
      _ensure_cursor_root(_current_db_type);
    }

    try {
      if (auto error = phase.add(payload, hdr, path)) {
        _transition_to_error(error.code, error.message);
        return;
      }
    } catch (const std::exception& e) {
      _transition_to_error(ReplicationError::INTERNAL_ERROR, e.what());
      return;
    }

    _send_prune_ack();
  }

  void _transition_db_type(DbType new_db_type) {
    LEAVES_INTERNAL_LOG(
        LEAVES_LOG_DEBUG,
        "Receiver db_type transition: %d -> %d (session=%llu)\n",
        (int)_current_db_type, (int)new_db_type,
        (unsigned long long)_session_id);
    _current_db_type = new_db_type;

    // Point _hash lookup at the correct _hash trie root for the new db type
    auto& hc = _db->_header->hash_control;
    auto* root = (new_db_type == DbType::DB_DELETION) ? &hc.deletion_hash_root
                                                      : &hc.hash_root;
    _hash_lookup.set_root(root);
  }

  // After any cursor operation that calls _set_txn() (update(),
  // start_transaction()), re-set the cursor root for a deletion phase.
  void _ensure_cursor_root(DbType db_type) {
    if (db_type == DbType::DB_DELETION) {
      if constexpr (requires { _txn->deletion_root; }) {
        using Transaction = typename DB::Transaction;
        auto* txn = static_cast<Transaction*>(&*_cursor->_txn);
        _cursor->set_root(&txn->deletion_root);
      }
    }
  }

  // Merge staged records into the local trie.
  // If is_deletion_phase, sets up main_cursor/bigmemory so that merged
  // deletion entries are applied to the main trie within the same transaction.
  // Otherwise performs a standard merge with big value storage.
  void _merge_phase(_ReceivedReplicationTrie<DB>& phase,
                    bool is_deletion_phase) {
    LEAVES_INTERNAL_LOG(
        LEAVES_LOG_DEBUG,
        "Receiver merge_phase: session_id=%llu is_deletion=%d\n",
        (unsigned long long)_session_id, (int)is_deletion_phase);
    std::optional<_Cursor<typename DB::CursorTraits>> main_cursor;
    if (is_deletion_phase) {
      using Transaction = typename DB::Transaction;
      auto* txn = static_cast<Transaction*>(&*_cursor->_txn);
      main_cursor.emplace(_db, &txn->root);
      _merge_policy.main_cursor = &*main_cursor;
      _merge_policy.bigmemory = &_cursor->get_bigmemory();
    }

    auto& staged = *phase._staging_cursor;
    staged.clear();
    _cursor->clear();
    _Merger<LocalCursor, typename _ReceivedReplicationTrie<DB>::StagingDB::Cursor,
            MergePolicy>
        merger(*_cursor, staged, _merge_policy);
    merger.exec();
    _merge_policy._staged_value_owner = nullptr;
    _merge_policy.main_cursor = nullptr;
    _merge_policy.bigmemory = nullptr;
  }

  void _clear_trie_state() {
    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Receiver clear_trie_state: session_id=%llu\n",
                        (unsigned long long)_session_id);
    _merge_policy._staged_value_owner = nullptr;
    _main_trie.clear();
    _deletion_trie.clear();
  }

  // Merge all phases (deletion trie + pending main trie) in one
  // atomic transaction, called at COMPLETE.
  //
  // Deletion trie is merged FIRST so that any re-inserted keys are
  // restored by the subsequent main trie merge (Phase 2).
  // Returns true on success, false on error (already reported via
  // _transition_to_error).  Callers must check and skip post-merge work.
  bool _merge_all_phases() {
    bool has_main = _main_trie.has_data();
    bool has_deletion = _deletion_trie.has_data();

    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG,
                        "Merging phases: main=%d, deletion=%d\n",
                        has_main, has_deletion);

    if (!has_main && !has_deletion) return true;

    try {
      if (!_cursor->start_transaction(false, false, TransactionOrigin::merge)) {
        throw std::runtime_error("Replication merge transaction start rejected");
      }
      // Snapshot the local deletion trie root so may_add_leaf() can reject
      // re-delivery of locally deleted keys during main trie merge.
      typename DB::CursorTraits::offset_e deletion_root{};
      std::optional<_Cursor<typename DB::CursorTraits>> deletion_cursor;
      if constexpr (requires {
                      std::declval<typename DB::Transaction>().deletion_root;
                    }) {
        using Transaction = typename DB::Transaction;
        auto* txn = static_cast<Transaction*>(&*_cursor->_txn);
        deletion_root = txn->deletion_root;
        if (deletion_root) {
          deletion_cursor.emplace(_db, &deletion_root);
          _merge_policy._deletion_cursor = &*deletion_cursor;
        }
      }

      if (has_deletion) {
        _ensure_cursor_root(DbType::DB_DELETION);
        _merge_phase(_deletion_trie, true);
      }

      if (has_main) {
        if (has_deletion) {
          using Transaction = typename DB::Transaction;
          auto* txn = static_cast<Transaction*>(&*_cursor->_txn);
          _cursor->set_root(&txn->root);
        }

        _merge_phase(_main_trie, false);
      }

      _merge_policy._deletion_cursor = nullptr;
      if (!_cursor->commit(false, TransactionOrigin::merge)) {
        throw std::runtime_error("Replication merge transaction commit rejected");
      }
    } catch (const std::exception& e) {
      _merge_policy._deletion_cursor = nullptr;
      _merge_policy.main_cursor = nullptr;
      _merge_policy.bigmemory = nullptr;
      bool rolled_back = true;
      try {
        if (_cursor->is_transaction_active())
          rolled_back = _cursor->rollback(TransactionOrigin::merge);
      } catch (const std::exception& rollback_error) {
        std::string reason = std::string(e.what()) +
                             "; replication merge rollback failed: " +
                             rollback_error.what();
        _transition_to_error(ReplicationError::INTERNAL_ERROR, reason.c_str());
        return false;
      }
      if (!rolled_back) {
        std::string reason = std::string(e.what()) +
                             "; replication merge rollback rejected";
        _transition_to_error(ReplicationError::INTERNAL_ERROR, reason.c_str());
        return false;
      }
      _transition_to_error(ReplicationError::INTERNAL_ERROR, e.what());
      return false;
    }

    return true;
  }

  // Send ACK with prune paths (where hashes matched)
  // Sender will respond with next subtrie or COMPLETE
  void _send_prune_ack() {
    _request_builder.begin(_session_id, _current_db_type);

    // Add all paths where hashes matched (sender should prune these)
    for (const auto& [path, is_leaf] : _phase().prune_paths) {
      if (path.size() > 0x7fffu) {
        _transition_to_error(ReplicationError::RESOURCE_LIMIT,
                             "Replication ACK path exceeds wire limit");
        return;
      }
      _request_builder.add_path(path, is_leaf);
    }

    LEAVES_INTERNAL_LOG(
        LEAVES_LOG_DEBUG,
        "Receiver sending SUBTRIE_ACK: session_id=%llu prune_paths=%zu\n",
        (unsigned long long)_session_id, _phase().prune_paths.size());

    _phase().prune_paths.clear();

    _msg_builder.begin(ReplicationMsgType::SUBTRIE_ACK, _session_id);
    _msg_builder.append_payload(_request_builder.finalize());
    _transport->send(_msg_builder.data(), _msg_builder.size());
  }

  void _transition_to_error(ReplicationError error, const char* reason) {
    LEAVES_INTERNAL_LOG(
        LEAVES_LOG_ERROR,
        "[dbg] Receiver error: session_id=%llu error=%d reason=%s\n",
        (unsigned long long)_session_id, (int)error, reason ? reason : "");
    _db->release_hash_trie(_txn);
    _state = State::ERR;
    _error = error;

    // Remove any temporary big-value storage.
    _big_value.abort();

    // Prevent double-release in destructor: _txn is now null
    _txn = nullptr;

    _clear_trie_state();

    if (_session_id != 0) {
      _msg_builder.begin(ReplicationMsgType::ERR, _session_id);
      uint8_t err_byte = static_cast<uint8_t>(error);
      _msg_builder.append_payload(&err_byte, 1);
      _transport->send(_msg_builder.data(), _msg_builder.size());
    }

    if (_events) {
      _events->on_error(_session_id, error, reason);
    }
  }
};

}  // namespace leaves

#endif  // _LEAVES__REPLICATION_FSM_HPP
