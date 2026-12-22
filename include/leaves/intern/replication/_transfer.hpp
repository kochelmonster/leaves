/*
Transfer buffer helpers for serializing and moving replication payloads.
*/
#ifndef _LEAVES__TRANSFER_HPP
#define _LEAVES__TRANSFER_HPP

#include <list>
#include <random>
#include <stdexcept>
#include <unordered_set>

#include "_hash.hpp"
#include "../db/_check.hpp"
#include "../memory/_bigmemory.hpp"
#include "../storage/_memstore.hpp"
#include "../util/_transfer_trie.hpp"

namespace leaves {

// Database type identifiers for replication
enum class DbType : uint8_t { DB_MAIN = 0x00, DB_DELETION = 0x01 };

// Wire format constants for replication protocol
constexpr uint32_t REPLICATION_TRANSFER_MAGIC = 0x4C565354;  // "LVST" little-endian
constexpr uint16_t REPLICATION_TRANSFER_VERSION = 0x0001;

// Backward compatibility aliases
constexpr uint32_t TRANSFER_MAGIC = REPLICATION_TRANSFER_MAGIC;
constexpr uint16_t TRANSFER_VERSION = REPLICATION_TRANSFER_VERSION;

// Wire format header for replication transfer messages
// All multi-byte fields are little-endian
// Nodes are stored in pre-order DFS (parent before children).
// One TRIE_DATA payload may concatenate multiple aligned transfer headers,
// each with its own root and node region.
#pragma pack(push, 1)
struct ReplicationTransferHeader {
  _little_uint32_t magic;
  _little_uint16_t version;
  _little_uint16_t subtrie_path_len;
  _Offset<_little_uint64_t> root;  // aligned 8
  _little_uint32_t node_count;
  _little_uint64_t total_size;
  _little_uint64_t session_id;
  _little_uint64_t snapshot_id;
  uint8_t db_type;
  // Followed by: subtrie_path bytes (variable), then nodes in post-order

  bool is_valid() const {
    return magic == REPLICATION_TRANSFER_MAGIC && version == REPLICATION_TRANSFER_VERSION;
  }
};
#pragma pack(pop)

static_assert(sizeof(ReplicationTransferHeader) == 45,
              "ReplicationTransferHeader must be 45 bytes");

// Private base to hold buffer before TransferTrie base initialization
struct ReplicationTransferTrieBufferHolder {
  std::vector<uint8_t> _buffer;
};

// ReplicationTransferTrie: Serializes trie nodes for replication transfer.
// Manages header and protocol framing, inherits node storage from _TransferTrie.
//
// WIRE_MAX_KEY_SIZE: Maximum key size for cursor navigation (default 8192)
template <size_t WIRE_MAX_KEY_SIZE = 8192>
struct ReplicationTransferTrie
    : private ReplicationTransferTrieBufferHolder,
      public _TransferTrie<HASH_SIZE, WIRE_MAX_KEY_SIZE> {
  using Base = _TransferTrie<HASH_SIZE, WIRE_MAX_KEY_SIZE>;
  using TrieNode = typename Base::TrieNode;
  using LeafNode = typename Base::LeafNode;

  static constexpr size_t DEFAULT_MAX_SIZE = 1024 * 1024;  // 1MB

  size_t _fragment_offset;
  size_t _nodes_offset;
  size_t _max_size;
  bool _finalized;
  bool full;

  explicit ReplicationTransferTrie(size_t max_size = DEFAULT_MAX_SIZE)
      : ReplicationTransferTrieBufferHolder(),
        Base(_buffer, 0),  // grow_delta=0: don't grow, bail out
        _fragment_offset(0),
        _nodes_offset(0),
        _max_size(max_size),
        _finalized(false),
        full(false) {
    _buffer.reserve(max_size);
  }

  // Generate a random session ID
  static uint64_t generate_session_id() {
    std::random_device rd;
    return uint64_t(rd()) | (uint64_t(rd()) << 32);
  }

  // Initialize buffer with header for sending
  bool begin(uint64_t session_id, uint64_t snapshot_id, DbType db_type,
             const Slice& subtrie_path, bool append = false) {
    if (subtrie_path.size() > 0xffffu) {
      throw std::length_error("Replication subtrie path exceeds wire limit");
    }
    if (append) {
      Base::_node_count = 0;
      size_t aligned_size = (_buffer.size() + 7) & ~size_t(7);
      if (aligned_size > _buffer.capacity()) {
        full = true;
        return false;
      }
      _buffer.resize(aligned_size, 0);
    } else {
      Base::clear();
    }
    _fragment_offset = _buffer.size();
    _finalized = false;
    full = false;

    // Reserve space for header + subtrie_path, aligned to 8 bytes for nodes
    size_t raw_header_size = sizeof(ReplicationTransferHeader) + subtrie_path.size();
    _nodes_offset = _fragment_offset + ((raw_header_size + 7) & ~size_t(7));
    if (_nodes_offset > _max_size) {
      full = true;
      return false;
    }
    _buffer.resize(_nodes_offset, 0);

    // Write header (node_count and total_size will be updated in finalize)
    auto* hdr = reinterpret_cast<ReplicationTransferHeader*>(
        _buffer.data() + _fragment_offset);
    hdr->magic = REPLICATION_TRANSFER_MAGIC;
    hdr->version = REPLICATION_TRANSFER_VERSION;
    hdr->db_type = static_cast<uint8_t>(db_type);
    hdr->node_count = 0;
    hdr->total_size = 0;
    hdr->session_id = session_id;
    hdr->snapshot_id = snapshot_id;
    hdr->subtrie_path_len = static_cast<uint16_t>(subtrie_path.size());

    // Write subtrie path
    if (!subtrie_path.empty()) {
      std::memcpy(_buffer.data() + _fragment_offset +
                      sizeof(ReplicationTransferHeader),
                  subtrie_path.data(), subtrie_path.size());
    }
    return true;
  }

  bool can_allocate(size_t size) const {
    const size_t aligned_size =
        (_buffer.size() + 7) & ~size_t(7);
    return aligned_size <= _max_size && size <= _max_size - aligned_size;
  }

  void clear_batch() {
    Base::clear();
    _fragment_offset = 0;
    _nodes_offset = 0;
    _finalized = false;
    full = false;
  }

  void rollback_fragment(size_t size) {
    _buffer.resize(size);
    Base::_node_count = 0;
    _finalized = false;
    full = false;
  }

  // Add a source trie node to the buffer (converts to wire format)
  // Returns pointer to copied wire-format node, or nullptr if doesn't fit
  template <typename SrcTrieNode>
  TrieNode* add_trie_node(const SrcTrieNode* src) {
    uint16_t prefix_size =
        padding(sizeof(TrieNode) + src->prefix_len(),
                sizeof(typename Base::Traits::uint32_e));
    uint16_t dest_size =
        align(prefix_size + src->branch_bits_size() +
              src->branch_offsets_size());
    if (!can_allocate(dest_size)) {
      full = true;
      return nullptr;
    }
    auto* result = Base::add_trie_node(src);
    if (!result) {
      full = true;
      return nullptr;
    }

    // Track first node (root is first in pre-order DFS)
    if (Base::node_count() == 1) {
      auto* hdr = reinterpret_cast<ReplicationTransferHeader*>(
          _buffer.data() + _fragment_offset);
      hdr->root.set_relative(reinterpret_cast<uint8_t*>(result));
      hdr->root.type(TRIE);
    }
    return result;
  }

  // Add a source leaf node to the buffer (converts to wire format)
  // Returns pointer to copied node, or nullptr if doesn't fit
  template <typename SrcLeafNode>
  LeafNode* add_leaf_node(const SrcLeafNode* src) {
    uint16_t dest_size = LeafNode::size(src->key_size, src->vsize());
    if (!can_allocate(dest_size)) {
      full = true;
      return nullptr;
    }
    auto* result = Base::add_leaf_node(src);
    if (!result) {
      full = true;
      return nullptr;
    }

    // Track first node (root is first in pre-order DFS)
    if (Base::node_count() == 1) {
      auto* hdr = reinterpret_cast<ReplicationTransferHeader*>(
          _buffer.data() + _fragment_offset);
      hdr->root.set_relative(reinterpret_cast<uint8_t*>(result));
      hdr->root.type(LEAF);
    }
    return result;
  }

  // Remaining capacity in bytes
  size_t remaining_capacity() const {
    return _buffer.capacity() > _buffer.size() ? _buffer.capacity() - _buffer.size() : 0;
  }

  // Current buffer size
  size_t size() const { return _buffer.size(); }

  // Number of nodes added
  size_t node_count() const { return Base::node_count(); }

  // Check if buffer is empty (no nodes added)
  bool empty() const { return Base::node_count() == 0; }

  // Finalize the buffer, updating header fields
  // Returns the complete buffer as a Slice
  Slice finalize() {
    if (_buffer.empty()) return Slice();

    auto* hdr = reinterpret_cast<ReplicationTransferHeader*>(
        _buffer.data() + _fragment_offset);
    hdr->node_count = static_cast<uint32_t>(Base::node_count());
    hdr->total_size = _buffer.size() - _fragment_offset;
    _finalized = true;

    return Slice(_buffer.data() + _fragment_offset,
                 _buffer.size() - _fragment_offset);
  }

  // Get the raw buffer data
  const uint8_t* data() const { return _buffer.data(); }

  // --- Parsing (receiver side) ---

  // Parse header from received data
  // Returns pointer to header in buffer, sets out_subtrie_path slice
  // Returns nullptr if invalid
  static const ReplicationTransferHeader* parse_header(
      const Slice& data, Slice* out_subtrie_path = nullptr) {
    if (data.size() < sizeof(ReplicationTransferHeader)) {
      return nullptr;
    }

    const auto* hdr = reinterpret_cast<const ReplicationTransferHeader*>(data.data());

    if (!hdr->is_valid()) {
      return nullptr;
    }

    size_t path_len = hdr->subtrie_path_len;
    if (data.size() < sizeof(ReplicationTransferHeader) + path_len) {
      return nullptr;
    }

    if (out_subtrie_path) {
      *out_subtrie_path =
          Slice(data.data() + sizeof(ReplicationTransferHeader), path_len);
    }

    return hdr;
  }

  // Get pointer to start of node data in received buffer
  // Nodes are aligned to 8 bytes after header + subtrie_path
  static const uint8_t* nodes_data(const Slice& data,
                                   const ReplicationTransferHeader& header) {
    size_t raw_offset = sizeof(ReplicationTransferHeader) + header.subtrie_path_len;
    size_t nodes_offset = (raw_offset + 7) & ~size_t(7);  // Align to 8
    return reinterpret_cast<const uint8_t*>(data.data()) + nodes_offset;
  }
};

// Backward compatibility aliases
using TransferTrieHeader = ReplicationTransferHeader;
template <typename Traits>
using TransferTrie = ReplicationTransferTrie<Traits::MAX_KEY_SIZE>;

// Request for children at specific paths
// Wire format: magic(4), session_id(8), db_type(1), path_count(4),
//              [path_len(2), path(var)]...
constexpr uint32_t REQUEST_CHILDREN_MAGIC = 0x4C565352;  // "LVSR"

#pragma pack(push, 1)
struct RequestChildrenHeader {
  _little_uint32_t magic;
  _little_uint64_t session_id;
  uint8_t db_type;
  _little_uint32_t path_count;

  bool is_valid() const { return magic == REQUEST_CHILDREN_MAGIC; }
};
#pragma pack(pop)

static_assert(sizeof(RequestChildrenHeader) == 17,
              "RequestChildrenHeader must be 17 bytes");

// Builder for REQUEST_CHILDREN messages
struct RequestChildrenBuilder {
  std::vector<uint8_t> _buffer;
  std::vector<uint8_t>* _target = nullptr;
  size_t _offset = 0;

  void begin(uint64_t session_id, DbType db_type) {
    _target = nullptr;
    _offset = 0;
    _begin(_buffer, session_id, db_type);
  }

  void begin(std::vector<uint8_t>& buffer, size_t offset, uint64_t session_id,
             DbType db_type) {
    _target = &buffer;
    _offset = offset;
    _begin(buffer, session_id, db_type);
  }

  void _begin(std::vector<uint8_t>& buffer, uint64_t session_id,
              DbType db_type) {
    buffer.resize(_offset + sizeof(RequestChildrenHeader));

    auto* hdr = reinterpret_cast<RequestChildrenHeader*>(
        buffer.data() + _offset);
    hdr->magic = REQUEST_CHILDREN_MAGIC;
    hdr->session_id = session_id;
    hdr->db_type = static_cast<uint8_t>(db_type);
    hdr->path_count = 0;

    // Add padding byte after header to align first path_len to 2 bytes
    // Header is 17 bytes (odd), so we need 1 byte padding
    if (sizeof(RequestChildrenHeader) & 1) {
      buffer.push_back(0);
    }
  }

  void add_path(const std::string& path, bool is_leaf = false) {
    auto& buffer = _target ? *_target : _buffer;
    // path_len (2 bytes, aligned) + path data
    // Bit 15 of path_len is the leaf flag: set when the pruned node is a
    // NONE-branch leaf (a value stored at the exact path of an interior trie
    // node). A trie node can have both a NONE-branch leaf (value at "sender_7")
    // and non-NONE branches ('8', '9', ...) as children. An ACK for the
    // NONE-branch leaf must NOT cause the sender to discard its deferred
    // continuation for the trie's remaining children.
    size_t offset = buffer.size();
    buffer.resize(offset + 2 + path.size());

    uint16_t raw_len = (uint16_t)path.size();
    if (is_leaf) raw_len |= 0x8000u;  // set leaf flag in MSB
    _little_uint16_t path_len = raw_len;
    std::memcpy(buffer.data() + offset, &path_len, 2);
    std::memcpy(buffer.data() + offset + 2, path.data(), path.size());

    // Add padding if path length is odd to keep next path_len aligned
    if (path.size() & 1) {
      buffer.push_back(0);
    }

    // Increment path count
    auto* hdr = reinterpret_cast<RequestChildrenHeader*>(
        buffer.data() + _offset);
    hdr->path_count = hdr->path_count + 1;
  }

  Slice finalize() {
    const auto& buffer = _target ? *_target : _buffer;
    return Slice(buffer.data() + _offset, buffer.size() - _offset);
  }

  size_t size() const {
    const auto& buffer = _target ? *_target : _buffer;
    return buffer.size() - _offset;
  }
  bool empty() const {
    const auto& buffer = _target ? *_target : _buffer;
    auto* hdr = reinterpret_cast<const RequestChildrenHeader*>(
        buffer.data() + _offset);
    return hdr->path_count == 0;
  }
};

// Iterator over paths in a REQUEST_CHILDREN message
struct RequestChildrenIterator {
  const uint8_t* _data;
  const uint8_t* _end;
  const uint8_t* _current;
  bool _error = false;
  RequestChildrenIterator(const uint8_t* data, size_t size)
      : _data(data), _end(data + size), _current(data) {}

  bool valid() const { return !_error && _current + 2 <= _end; }
  bool error() const { return _error; }

  // Raw 16-bit field: bit 15 = leaf flag, bits 0-14 = path length
  uint16_t raw_path_len() const {
    // _current is guaranteed to be 2-byte aligned
    return *(_little_uint16_t*)_current;
  }

  uint16_t path_len() const { return raw_path_len() & 0x7FFFu; }

  // True when the pruned node was a NONE-branch leaf (value at a trie node's
  // exact path), not a full trie subtrie match.
  bool is_leaf() const { return (raw_path_len() & 0x8000u) != 0; }

  Slice path() const {
    uint16_t len = path_len();
    if (_current + 2 + len > _end) return Slice();
    return Slice(_current + 2, len);
  }

  bool next() {
    if (!valid()) return false;
    uint16_t len = path_len();
    size_t advance = 2 + len + (len & 1 ? 1 : 0);
    if (_current + advance > _end) { _error = true; return false; }
    _current += advance;
    return valid();
  }

  void reset() { _current = _data; _error = false; }
};

// Parse REQUEST_CHILDREN message
inline bool parse_request_children(const Slice& data,
                                   RequestChildrenHeader* out_header) {
  if (data.size() < sizeof(RequestChildrenHeader)) {
    return false;
  }
  std::memcpy(out_header, data.data(), sizeof(RequestChildrenHeader));
  return out_header->is_valid();
}

// Get iterator over paths in REQUEST_CHILDREN message
inline RequestChildrenIterator request_children_iterator(
    const Slice& data, const RequestChildrenHeader& header) {
  size_t offset = sizeof(RequestChildrenHeader);
  // Skip padding byte after header if present
  if (sizeof(RequestChildrenHeader) & 1) {
    offset++;
  }
  return RequestChildrenIterator((uint8_t*)data.data() + offset,
                                 data.size() - offset);
}

// Sender Implementation

// Simple arena allocator for path strings
// Reduces heap allocations by batch-allocating memory for all paths
// Performance: ~60-70% reduction in allocations during DFS traversal
// Memory: Allocates fixed-size blocks; old blocks are never reallocated,
//         so returned string_views remain valid until reset().
struct _PathArena {
  std::list<std::vector<char>> _blocks;
  size_t _used = 0;
  static constexpr size_t _BLOCK_SIZE = 8192;  // 8KB per block

  _PathArena() { _blocks.emplace_back(_BLOCK_SIZE); }

  // Allocate space for a string and copy it.
  // The returned string_view is stable until reset() is called.
  std::string_view allocate(const std::string_view& str) {
    if (_used + str.size() > _blocks.back().size()) {
      // Current block is full — allocate a new one (old blocks stay intact)
      _blocks.emplace_back((std::max)(_BLOCK_SIZE, str.size()));
      _used = 0;
    }
    auto& block = _blocks.back();
    size_t offset = _used;
    std::memcpy(block.data() + offset, str.data(), str.size());
    _used += str.size();
    return std::string_view(block.data() + offset, str.size());
  }

  // Reset arena: free all memory. Only safe when no string_views remain
  // (e.g., when _pending is also cleared).
  void reset() {
    _blocks.clear();
    _blocks.emplace_back(_BLOCK_SIZE);
    _used = 0;
  }

  size_t memory_used() const {
    size_t total = 0;
    for (const auto& b : _blocks) total += b.capacity();
    return total;
  }
};

// Pending trie node awaiting child transmission
struct PendingTrieNode {
  std::string_view path;  // Path to this node (points into _PathArena)
  offset_t* offset;       // Absolute offset in sender's storage
  uint16_t next_child;  // Branch key to resume from (TrieNode::NONE = start, -2
                        // = node itself not sent)

  PendingTrieNode(std::string_view p, offset_t* off, uint16_t next = 0)
      : path(p), offset(off), next_child(next) {}
};

struct _PendingTrieBatchTraits : _MemoryTraits {
  static constexpr size_t AREA_SIZE = 32 * K;
};

template <typename Value>
struct _PendingBatch {
  using Storage = _MemoryStorageT<_PendingTrieBatchTraits>;
  Storage _storage;
  Storage::DB::cursor_ptr _cursor = _storage.create_cursor();
  size_t _size = 0;

  void clear() {
    if (!_size) return;
    _cursor->clear();
    _storage.reset();
    _size = 0;
  }

  bool empty() const { return _size == 0; }

  void insert(const Value& value) {
    _cursor->find(Slice(value.path.data(), value.path.size()));
    if (_cursor->is_valid())
      throw std::logic_error("Duplicate pending replication path");
    auto* destination =
      static_cast<Value*>(_cursor->reserve(sizeof(Value)));
    std::memcpy(destination, &value, sizeof(Value));
    ++_size;
  }

  void remove_prefix(const Slice& path) {
    _cursor->find(path);
    try {
      const size_t removed = _cursor->remove_trie();
      assert(removed <= _size);
      _size -= removed;
    } catch (const NoValidPosition&) {
      return;
    }
  }

  void remove(const Slice& path) {
    _cursor->find(path);
    if (!_cursor->is_valid()) return;
    _cursor->remove();
    --_size;
  }

  template <typename Container>
  void move_to(Container& pending) {
    for (_cursor->first(); _cursor->is_valid(); _cursor->next()) {
      pending.emplace_back(
        *reinterpret_cast<const Value*>(_cursor->value().data()));
    }
    clear();
  }
};

// Pending big value awaiting transmission after trie sync
struct PendingBigValue {
  offset_t leaf_offset;  // Source leaf offset for resolving data
  uint64_t
      wire_chunk_offset;  // The chunk_offset sent in wire format (for lookup)
  uint32_t value_size;    // Size of the actual value
  std::string_view path;  // Path to the containing leaf (points into _PathArena)

  PendingBigValue(offset_t off, uint64_t wire_off, uint32_t size,
                  std::string_view p = {})
      : leaf_offset(off), wire_chunk_offset(wire_off), value_size(size),
        path(p) {}
};

// Sender for transferring trie nodes with relative offsets
// Uses pre-order DFS where children set their relative offsets in parent's
// array
// Walks the _hash trie structure, but for leaf nodes looks up actual data
// from the data trie via cursor (combining _hash + key/value).
template <typename DB>
struct TransferTrieSender {
  using Traits = typename DB::Traits;
  using DataCursorTraits = typename DB::CursorTraits;
  using HashTraits = HashTrieTraits<Traits>;

  using offset_e = typename Traits::offset_e;
  using hash_offset_e = typename HashTraits::offset_e;

  // Data trie node types (for cursor lookup)
  using DataTrieNode = typename DataCursorTraits::TrieNode;
  using DataLeafNode = typename DataCursorTraits::LeafNode;

  // Hash trie node types (for walking)
  using HashTrieNode = typename HashTraits::TrieNode;
  using HashLeafNode = typename HashTraits::LeafNode;
  using HashLookup = _HashLookup<DB>;

  using Transfer = ReplicationTransferTrie<Traits::MAX_KEY_SIZE>;
  using WireOffset = typename Transfer::Offset;

  // Chunk placeholder for big value data
  struct Chunk {
    char data[1];
  };
  using chunk_ptr = typename Traits::template Pointer<Chunk>;

  // BigValue uses the standalone _BigValue with fixed little-endian layout
  using BigValue = _BigValue;

  DB* _db;
  typename DB::txn_ptr _txn;
  typename DB::cursor_ptr _cursor;  // Reusable cursor for data trie lookup
  HashLookup _hash_lookup;
  Transfer _transfer;
  size_t _batch_nodes = 0;
  size_t _max_batch_size;
  std::list<PendingTrieNode> _pending;  // Nodes awaiting transmission
  _PendingBatch<PendingTrieNode> _last_batch;  // Awaiting ACK
  std::vector<PendingBigValue>
      _pending_big_values;  // Big values to send after trie sync
  _PendingBatch<PendingBigValue> _last_big_values;  // Awaiting ACK
  _PathArena _path_arena;    // Arena allocator for path strings
  std::string _path_buffer;  // Reusable buffer for path manipulation
  std::string _prefix;
  hash_offset_e _selected_root;
  uint64_t _session_id;
  uint64_t _snapshot_id;
  DbType _db_type;
  size_t _max_depth;  // Maximum recursion depth for DFS

  TransferTrieSender(DB* db, typename DB::txn_ptr txn,
                     size_t buffer_size = Transfer::DEFAULT_MAX_SIZE,
                     size_t max_depth = 3)
      : _db(db),
        _txn(txn),
      _hash_lookup(db, db->hash_root_ptr()),
        _transfer(buffer_size),
        _max_batch_size(buffer_size),
        _session_id(Transfer::generate_session_id()),
        _snapshot_id(txn ? txn->txn_id : tid_t(0)),
        _db_type(DbType::DB_MAIN),
        _max_depth(max_depth) {
    // Pre-reserve capacity to avoid reallocations during DFS
    _path_buffer.reserve(max_depth * 16);
  }

  // Start from root
  void begin(DbType db_type = DbType::DB_MAIN,
             const Slice& prefix = Slice()) {
    _db_type = db_type;
    _prefix.clear();
    if (!prefix.empty()) _prefix.assign(prefix.data(), prefix.size());
    _snapshot_id = _txn->txn_id;  // Update snapshot for potentially new txn
    _pending.clear();
    _last_batch.clear();
    _pending_big_values.clear();
    _last_big_values.clear();
    _path_arena.reset();

    // Create cursor on the appropriate data trie root
    _cursor = _db->create_cursor();
    if (_db_type == DbType::DB_DELETION) {
      // Set cursor root to deletion trie for deletion database
      _cursor->set_root(&_txn->deletion_root);
      _hash_lookup.set_root(_db->deletion_hash_root_ptr());
    } else {
      _cursor->set_root(&_txn->root);
      _hash_lookup.set_root(_db->hash_root_ptr());
    }
  }

  // Process ACK: remove matching paths from _last_batch, then merge remaining
  // to _pending. No need to prune descendants from _pending — they're only
  // added when transmitted.
  template <typename Iter>
  void process_ack(Iter& iter) {
    iter.reset();
    while (iter.valid()) {
      if (iter.is_leaf()) {
        _last_big_values.remove(iter.path());
      } else {
        _last_batch.remove_prefix(iter.path());
        _last_big_values.remove_prefix(iter.path());
      }
      iter.next();
    }

    _last_batch.move_to(_pending);
    _last_big_values.move_to(_pending_big_values);

    // Note: Don't reset arena here - pending nodes still reference it
    // Arena is reset in begin() when all pending lists are cleared
  }

  // Check if there are pending nodes to process
  bool has_pending() const { return !_pending.empty() || !_last_batch.empty(); }

  // Check if there are pending big values to send
  bool has_pending_big_values() const {
    return !_pending_big_values.empty() || !_last_big_values.empty();
  }

  // Check if transfer is complete (trie + big values)
  bool is_complete() const {
    return _pending.empty() && _last_batch.empty() &&
           _pending_big_values.empty() && _last_big_values.empty();
  }

  // Get pending big values for transmission
  const std::vector<PendingBigValue>& pending_big_values() const {
    return _pending_big_values;
  }

  // Clear pending big values after they've been sent and ACKed
  void clear_pending_big_values() { _pending_big_values.clear(); }

  // Resolve big value data from leaf offset
  // Returns pointer to actual value data and size
  std::pair<const uint8_t*, uint32_t> resolve_big_value(
      const PendingBigValue& bv) {
    offset_t off = bv.leaf_offset;
    auto leaf = _db->template resolve<DataLeafNode>(&off);
    BigValue* big_val = (BigValue*)leaf->vdata();

    // Resolve the chunk pointer
    offset_t chunk_offset(big_val->chunk_offset);
    chunk_ptr chunk = _db->template resolve<Chunk>(&chunk_offset, READ);
    const uint8_t* data_ptr = reinterpret_cast<const uint8_t*>(&*chunk);
    return {data_ptr, bv.value_size};
  }

  // Return the highest hash node whose subtree contains the prefix.
  // path receives the absolute path to the selected node's parent.
  bool _find_prefix_root(std::string& path) {
    auto& cursor = _hash_lookup.find_position(Slice(_prefix));
    if (cursor.stack.size == 0) return false;

    auto& transition = cursor.stack.back();
    path.assign(cursor.current_key.data(), transition.keypos);
    _selected_root = *transition.offset;

    if (transition.is_trie()) {
      return cursor.rest_key.empty();
    }

    auto leaf = transition.leaf();
    std::string probe = path;
    probe.append(reinterpret_cast<const char*>(leaf->data), leaf->key_size);
    _cursor->find(Slice(probe));
    if (!_cursor->stack.size || !_cursor->stack.back().is_leaf()) return false;

    auto& data_transition = _cursor->stack.back();
    auto& data_leaf = *data_transition.leaf();
    std::string key(_cursor->current_key.data(), data_transition.keypos);
    key.append(reinterpret_cast<const char*>(data_leaf.data),
               data_leaf.key_size);
    bool matches = key.size() >= _prefix.size() &&
                   key.compare(0, _prefix.size(), _prefix) == 0;
    if (matches) {
      // An exact prefix key is the parent's NONE branch. Longer keys beginning
      // with that prefix are sibling branches of the same trie. For example,
      // "tenant/\0" is the NONE branch alongside "tenant/\0apple" and
      // "tenant/\0banana". Promote to that parent only when its full compressed
      // path matches the prefix, avoiding an unrelated ancestor.
      if (cursor.stack.size >= 2 &&
          cursor.stack.data[cursor.stack.size - 2].is_trie()) {
        auto& parent = cursor.stack.data[cursor.stack.size - 2];
        std::string parent_path(cursor.current_key.data(), parent.keypos);
        auto trie = parent.trie();
        parent_path.append(reinterpret_cast<const char*>(trie->prefix()),
                           trie->prefix_len());
        if (parent_path.size() >= _prefix.size() &&
            parent_path.compare(0, _prefix.size(), _prefix) == 0) {
          path.assign(cursor.current_key.data(), parent.keypos);
          _selected_root = *parent.offset;
        }
      }
    }
    return matches;
  }

  // Writes a batch of bounded transfer fragments to the buffer.
  // If _pending is empty, starts at the selected root; otherwise, writes the
  // next deferred child as the fragment root. Nodes that do not fit remain
  // pending in _last_batch for later messages. Multiple pending children are
  // packed into the remaining batch capacity before sending.
  // Walks the _hash trie structure, looking up data via cursor for leaves.
  size_t fill_buffer() {
    _batch_nodes = 0;

    if (_pending.empty()) {
      if (!_append_initial_fragment()) {
        throw std::length_error(
            "Replication transfer buffer is too small for a fragment");
      }
      return _batch_nodes;
    }

    _transfer.clear_batch();
    while (!_pending.empty() && _transfer.size() < _max_batch_size) {
      if (!_append_pending_fragment()) break;
    }
    if (_batch_nodes == 0) {
      throw std::length_error(
          "Replication transfer buffer is too small for a fragment");
    }
    return _batch_nodes;
  }

  size_t _append_initial_fragment() {
    _path_buffer.clear();

    bool found = _find_prefix_root(_path_buffer);
    if (!found) _path_buffer.clear();
    if (!_transfer.begin(_session_id, _snapshot_id, _db_type,
                         Slice(_path_buffer))) {
      return 0;
    }
    if (found) {
      _write_subtree(_path_buffer, &_selected_root, 0, nullptr, true);
    }
    return _append_transfer_fragment();
  }

  bool _append_pending_fragment() {
    const size_t batch_size = _transfer.size();
    // LIFO lets later-inserted branch-key subtries go first.
    auto& pending = _pending.back();
    auto hash_trie = _db->template resolve<HashTrieNode>(pending.offset);
    assert(hash_trie);  // Should always resolve since it was transmitted before
    assert(pending.next_child < hash_trie->branch_count());

    // pending.path already includes the trie node's full compressed,
    // so _path_buffer is the complete parent path for the subtrie.
    _path_buffer.assign(pending.path.data(), pending.path.size());

    // _path_buffer holds the parent trie's full path.  Use it as the
    // subtrie_path so the receiver knows where this subtrie attaches.
    // The child's own compressed/key is NOT included — the receiver
    // unconditionally appends it from the wire node during _hash comparison.
    if (!_transfer.begin(_session_id, _snapshot_id, _db_type,
                         Slice(_path_buffer), true)) {
      _transfer.rollback_fragment(batch_size);
      return false;
    }
    // Note: root=false because we're writing a CHILD of the pending node, not
    // the root. The leaf case in _write_subtree handles branch-char push/pop.
    if (!_write_subtree(_path_buffer,
                        hash_trie->branch_offsets() + pending.next_child, 0,
                        nullptr, false)) {
      _transfer.rollback_fragment(batch_size);
      return false;
    }

    if (++pending.next_child >= hash_trie->branch_count()) {
      _pending.pop_back();
    }
    return _append_transfer_fragment() != 0;
  }

  size_t _append_transfer_fragment() {
    Slice fragment = _transfer.finalize();
    if (fragment.empty()) return 0;
    _batch_nodes += _transfer.node_count();
    return fragment.size();
  }

  // Write a bounded portion of a subtrie with DFS up to max_depth.
  // Walks the _hash trie structure, looking up data via cursor for leaves.
  // All written nodes are added to _last_batch for ACK tracking
  // Nodes at max_depth have their children NOT written (will be handled later
  // if not pruned)
  // wire_link: If provided, the root node stores its relative offset here (for
  // linking to parent)
  // returns false if the node is not written
  bool _write_subtree(std::string& path, hash_offset_e* hash_offset, size_t depth,
                      WireOffset* wire_link, bool root = false) {
    size_t path_len = path.size();

    if (hash_offset->type() == LEAF) {
      // Hash leaf: need to combine _hash + data from data trie
      auto hash_leaf = _db->template resolve<HashLeafNode>(hash_offset);
      assert(hash_leaf);

      // Hash leaves store their branch char in data[0] (key_size == 1).
      // NONE-branch leaves have key_size == 0 and path is already the full key.
      if (hash_leaf->key_size > 0) path.push_back((char)hash_leaf->data[0]);

      // Navigate cursor to the data leaf at this trie position.
      // Hash leaves do not store the full key — path is only a prefix of the
      // actual data key. find() lands on the correct leaf (is_leaf()==true)
      // without an exact match (is_valid()==false).
      _cursor->find(Slice(path.data(), path.size()));
      assert(_cursor->stack.size && _cursor->stack.back().is_leaf() &&
             "_hash trie entry missing from data trie - corruption");
      assert(_cursor->key().size() >= path.size() &&
             memcmp(_cursor->key().data(), path.data(), path.size()) == 0 &&
             "cursor landed on wrong leaf - _hash/data trie mismatch");

      // Get the data leaf from cursor's stack
      auto& data_trans = _cursor->stack.back();
      auto& data_leaf = *data_trans.leaf();

      // Add data leaf to wire buffer (copies key/value, zeroes _hash)
      auto* dest = _transfer.add_leaf_node(&data_leaf);
      if (!dest) {
        path.resize(path_len);
        return false;
      }

      // Copy _hash from _hash trie leaf into wire leaf
      std::memcpy(dest->_hash, hash_leaf->_hash, HASH_SIZE);

      // Track big values for later transmission
      if (data_leaf.is_big()) {
        BigValue* bv = (BigValue*)data_leaf.vdata();
        std::string full_key(_cursor->key().data(), data_trans.keypos);
        full_key.append(reinterpret_cast<const char*>(data_leaf.data),
                        data_leaf.key_size);
        auto arena_path = _path_arena.allocate(full_key);
        _last_big_values.insert(PendingBigValue(
            *data_trans.offset, bv->chunk_offset, bv->value_size, arena_path));
      }

      // Set relative offset in parent if wire_link provided
      if (wire_link) {
        wire_link->set_relative(dest);
        wire_link->type(LEAF);
      }
      // Leaves don't need tracking in _last_batch (no children to process)
      path.resize(path_len);
      return true;
    }

    // Hash trie node: add directly (_hash is in the node)
    auto hash_trie = _db->template resolve<HashTrieNode>(hash_offset);
    assert(hash_trie);

    auto* dest = _transfer.add_trie_node(&*hash_trie);
    if (!dest) return false;

    if (wire_link) {
      wire_link->set_relative(dest);
      wire_link->type(TRIE);
    }

    // Get wire array for setting ch  ild offsets
    auto* wire_trie = const_cast<typename Transfer::TrieNode*>(dest);
    WireOffset* wire_array = wire_trie->branch_offsets();

    // Process children
    path.append((char*)hash_trie->prefix(), hash_trie->prefix_len());

    if (depth >= _max_depth) {
      // path already includes the full compressed (appended above).
      // Store the complete path used by the receiver during hash comparison.
      auto arena_path = _path_arena.allocate(path);
      _last_batch.insert(PendingTrieNode(arena_path, hash_offset, 0));
      path.resize(path_len);
      return true;
    }

    int count = hash_trie->branch_count(), i;
    hash_offset_e* children = hash_trie->branch_offsets();
    // Hash leaves carry their branch char in data[0] (key_size > 0);
    // _write_subtree pushes it before find() and restores path on return.
    for (i = 0; i < count && !_transfer.full;) {
      if (!_write_subtree(path, children + i, depth + 1, wire_array + i)) break;
      ++i;
    }

    path.resize(path_len);
    if (i < count) {
      // Re-append full compressed so _last_batch stores the complete
      // path that matches the receiver's _hash-comparison path.
      path.append((char*)hash_trie->prefix(), hash_trie->prefix_len());
      auto arena_path = _path_arena.allocate(path);
      _last_batch.insert(PendingTrieNode(arena_path, hash_offset, i));
      path.resize(path_len);
    }

    return true;
  }

  Slice finalize() {
    return Slice(_transfer.data(), _transfer.size());
  }
  uint64_t session_id() const { return _session_id; }
  uint64_t snapshot_id() const { return _snapshot_id; }
};

}  // namespace leaves

#endif  // _LEAVES__TRANSFER_HPP
