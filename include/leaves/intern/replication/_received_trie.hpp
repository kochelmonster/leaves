/*
Validation and staging of received replication trie fragments.
*/
#ifndef _LEAVES__RECEIVED_TRIE_HPP
#define _LEAVES__RECEIVED_TRIE_HPP

#include <bitset>
#include <cstring>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "_hash.hpp"
#include "_replication_protocol.hpp"
#include "_replication_staging_db.hpp"
#include "_transfer.hpp"

namespace leaves {

template <typename DB>
struct _ReceivedReplicationTrie {
  using Traits = typename DB::Traits;
  using Transfer = ReplicationTransferTrie<Traits::MAX_KEY_SIZE>;
  using TempOffset = typename Transfer::DBTraits::offset_e;
  using WireTraits = typename Transfer::DBTraits;
  using TempTrieNode = typename WireTraits::TrieNode;
  using TempLeafNode = typename WireTraits::LeafNode;
  using Staging = _ReplicationStaging<typename DB::Storage>;
  using StagingDB = typename Staging::DB;

  struct _Error {
    ReplicationError code = ReplicationError::NONE;
    const char* message = nullptr;
    explicit operator bool() const { return code != ReplicationError::NONE; }
  };

  // Leaf ACKs must not prune a trie continuation at the same path.
  std::vector<std::pair<std::string, bool>> prune_paths;
  bool first_trie = true;
  bool awaiting_big_values = false;
  size_t pending_children = 0;
  size_t new_leaves = 0;
  std::unordered_map<std::string, std::bitset<TempTrieNode::MAX_BRANCH_COUNT>>
      _pending_branches;

  _HashLookup<DB>& _hash_lookup;
  size_t _max_big_value_size;
  Staging _staging;
  typename StagingDB::cursor_ptr _staging_cursor;

  _ReceivedReplicationTrie(DB* db, _HashLookup<DB>& hash_lookup,
                           size_t max_big_value_size)
      : _hash_lookup(hash_lookup),
        _max_big_value_size(max_big_value_size),
        _staging(db->_storage) {}

  _ReceivedReplicationTrie(const _ReceivedReplicationTrie&) = delete;
  _ReceivedReplicationTrie& operator=(const _ReceivedReplicationTrie&) = delete;

  void clear() {
    _staging_cursor.reset();
    _staging.close();
    prune_paths.clear();
    first_trie = true;
    awaiting_big_values = false;
    pending_children = 0;
    new_leaves = 0;
    _pending_branches.clear();
  }

  bool has_data() const { return bool(_staging_cursor); }

  _Error add(const Slice& payload, const TransferTrieHeader& header,
             const Slice& path) {
    std::string path_buffer(path.data(), path.size());
    bool first = first_trie;
    first_trie = false;
    if (first) ++pending_children;
    if (!pending_children)
      return {ReplicationError::INVALID_MESSAGE, "Unexpected trie fragment"};
    if (!first && !header.root)
      return {ReplicationError::INVALID_MESSAGE, "Empty deferred trie fragment"};

    size_t nodes_start =
        (sizeof(TransferTrieHeader) + path.size() + 7) & ~size_t(7);
    if (auto error = _compare(&header.root, payload.data(),
                              payload.data() + payload.size(), path_buffer,
                              nodes_start))
      return error;

    if (!first) {
      int branch;
      if (header.root.type() == TRIE) {
        auto* trie = header.root.template resolve<TempTrieNode>();
        if (!trie->prefix_len())
          return {ReplicationError::INVALID_MESSAGE,
                  "Deferred trie has an empty prefix"};
        branch = trie->prefix()[0];
      } else {
        auto* leaf = header.root.template resolve<TempLeafNode>();
        branch = leaf->key_size ? leaf->data[0] : TempTrieNode::NONE;
      }
      auto pending = _pending_branches.find(path_buffer);
      size_t index = branch == TempTrieNode::NONE ? 256 : size_t(branch);
      if (pending == _pending_branches.end() || !pending->second.test(index))
        return {ReplicationError::INVALID_MESSAGE,
                "Unexpected deferred trie branch"};
      pending->second.reset(index);
      if (pending->second.none()) _pending_branches.erase(pending);
    }

    if (_staging_cursor && _staging_cursor->is_transaction_active() &&
        !_staging_cursor->commit())
      throw std::runtime_error("Replication staging commit rejected");
    return {};
  }

  _Error _compare_leaf(const TempOffset* wire_node, const char* buffer_end,
                       std::string& path, int expected_branch) {
    auto* leaf = wire_node->template resolve<TempLeafNode>();
    size_t remaining = buffer_end - reinterpret_cast<const char*>(leaf);
    if (remaining < TempLeafNode::HEADER_SIZE || leaf->size() > remaining)
      return {ReplicationError::INVALID_MESSAGE, "Truncated wire leaf"};
    if (leaf->is_big() && leaf->vsize() < sizeof(BigValueDataHeader))
      return {ReplicationError::INVALID_MESSAGE,
              "Truncated big value header in wire leaf"};
    int branch = leaf->key_size ? leaf->data[0] : TempTrieNode::NONE;
    if (expected_branch != TempTrieNode::OUT_OF_RANGE &&
        branch != expected_branch)
      return {ReplicationError::INVALID_MESSAGE,
              "Wire leaf does not match parent branch"};

    size_t path_len = path.size();
    auto key = leaf->key();
    path.append(key.data(), key.size());
    const uint8_t* local_hash = _hash_lookup.find(path, LEAF);
    if (local_hash && std::memcmp(leaf->_hash, local_hash, HASH_SIZE) == 0) {
      bool is_big = leaf->is_big();
      if (is_big) prune_paths.emplace_back(path, true);
      path.resize(path_len);
      return {};
    }

    ++new_leaves;
    LEAVES_INTERNAL_LOG(LEAVES_LOG_DEBUG, "New leaf: %s (size=%u)\n",
                        path.c_str(), leaf->vsize());

    if (leaf->is_big()) {
      const auto* bv_hdr =
          reinterpret_cast<const BigValueDataHeader*>(leaf->vdata());
      if (bv_hdr->value_size > _max_big_value_size)
        return {ReplicationError::RESOURCE_LIMIT,
                "Big value size exceeds limit"};
      awaiting_big_values = true;
    }
    if (path.size() > Traits::MAX_KEY_SIZE)
      return {ReplicationError::RESOURCE_LIMIT, "Replication key exceeds limit"};
    if (!_staging_cursor) _staging_cursor = _staging.open()->create_cursor();
    _staging_cursor->find(Slice(path));
    if (_staging_cursor->is_valid())
      return {ReplicationError::INVALID_MESSAGE, "Duplicate replicated key"};
    auto* data =
        static_cast<uint8_t*>(_staging_cursor->reserve(leaf->vsize() + 1));
    data[0] = leaf->is_big() ? 1 : 0;
    std::memcpy(data + 1, leaf->vdata(), leaf->vsize());
    path.resize(path_len);
    return {};
  }

  _Error _compare_trie(const TempOffset* wire_node, const char* buffer_start,
                       const char* buffer_end, std::string& path,
                       int expected_branch) {
    auto* trie = wire_node->template resolve<TempTrieNode>();
    size_t remaining = buffer_end - reinterpret_cast<const char*>(trie);
    if (remaining < sizeof(TempTrieNode) || trie->size() > remaining)
      return {ReplicationError::INVALID_MESSAGE, "Truncated wire trie"};
    size_t count = trie->branch_count();
    size_t offsets_start = trie->branch_offsets_start();
    if (count == 0 || count > TempTrieNode::MAX_BRANCH_COUNT ||
        trie->branch_bits_start() != trie->calc_branch_bits_start() ||
        offsets_start != trie->calc_branch_offsets_start() ||
        offsets_start > remaining ||
        count * sizeof(TempOffset) > remaining - offsets_start) {
      return {ReplicationError::INVALID_MESSAGE, "Invalid wire trie layout"};
    }
    size_t branches = trie->has_none() ? 1 : 0;
    for (size_t i = 0; i < bits::count(trie->_branch_bits_index); ++i)
      branches += bits::count(trie->branch_bits()[i]);
    if (branches != count)
      return {ReplicationError::INVALID_MESSAGE, "Invalid wire trie bitmap"};
    if (expected_branch != TempTrieNode::OUT_OF_RANGE &&
        (!trie->prefix_len() || expected_branch == TempTrieNode::NONE ||
         trie->prefix()[0] != expected_branch))
      return {ReplicationError::INVALID_MESSAGE,
              "Wire trie does not match parent branch"};

    size_t path_len = path.size();
    path.append((char*)trie->prefix(), trie->prefix_len());
    const uint8_t* local_hash = _hash_lookup.find(path, TRIE);
    if (local_hash && std::memcmp(trie->_hash, local_hash, HASH_SIZE) == 0) {
      prune_paths.emplace_back(path, false);
      path.resize(path_len);
      return {};
    }

    pending_children += count;
    _Error error;
    size_t children_start =
        reinterpret_cast<const char*>(trie) - buffer_start + trie->size();
    trie->for_each_branch([&](int branch, auto* child) {
      if (error) return;
      if (!*child) {
        size_t branch_index =
            branch == TempTrieNode::NONE ? 256 : size_t(branch);
        _pending_branches[path].set(branch_index);
      } else {
        error = _compare(child, buffer_start, buffer_end, path, children_start,
                         branch);
      }
    });
    path.resize(path_len);
    return error;
  }

  _Error _compare(const TempOffset* wire_node, const char* buffer_start,
                  const char* buffer_end, std::string& path,
                  size_t minimum_node_position,
                  int expected_branch = TempTrieNode::OUT_OF_RANGE) {
    if ((const char*)wire_node < buffer_start ||
        (const char*)(wire_node + 1) > buffer_end) {
      return {ReplicationError::INVALID_MESSAGE, "Wire node offset out of bounds"};
    }

    --pending_children;
    if (*wire_node == 0) return {};
    if (!wire_node->is_relative() ||
        (wire_node->type() != TRIE && wire_node->type() != LEAF))
      return {ReplicationError::INVALID_MESSAGE, "Invalid wire node offset"};
    ptrdiff_t position = reinterpret_cast<const char*>(wire_node) - buffer_start;
    int64_t delta = wire_node->as_signed();
    if (delta < -position || delta >= (buffer_end - buffer_start) - position)
      return {ReplicationError::INVALID_MESSAGE, "Wire node offset out of bounds"};
    if (static_cast<size_t>(position + delta) < minimum_node_position)
      return {ReplicationError::INVALID_MESSAGE, "Invalid wire node ordering"};

    if (wire_node->type() == LEAF) {
      return _compare_leaf(wire_node, buffer_end, path, expected_branch);
    }
    return _compare_trie(wire_node, buffer_start, buffer_end, path,
                         expected_branch);
  }
};

}  // namespace leaves

#endif  // _LEAVES__RECEIVED_TRIE_HPP
