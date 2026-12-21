/*
Ordered merge helpers for combining sorted trie and cursor streams.
*/
#ifndef _LEAVES_MERGER_HPP
#define _LEAVES_MERGER_HPP

#include <cstdio>
#include <array>
#include "../core/_bits.hpp"
#include "../core/_node.hpp"
#include "../db/_cursor.hpp"

namespace leaves {

// _NodeIterator is now defined in _cursor.hpp

/**
 * @brief Result of migrate_big_value
 *
 * Contains the value data to store and whether it should be marked as big.
 * This allows policies to convert big values to small values during migration.
 */
struct MigratedValue {
  Slice data;   // Value data (BigValue struct if is_big, actual data if not)
  bool is_big;  // Whether destination leaf should be marked as big
};

/**
 * @brief Standard MergePolicy with default big value migration
 *
 * Provides a default implementation for migrate_big_value that allocates
 * space in the destination BigMemory and copies the value data.
 * Policies can inherit from this or implement their own migrate_big_value.
 */
struct StandardMergePolicy {
  // Always overwrite destination with source.
  // Thread safety: may be called concurrently during parallel merge.
  bool may_overwrite(const std::string& /*key*/, const Slice& /*dst*/, const Slice& /*src*/,
                     bool /*dst_is_big*/, bool /*src_is_big*/) {
    return true;
  }

  // Always add new leaves from source.
  // Thread safety: may be called concurrently during parallel merge.
  bool may_add_leaf(const std::string& /*key*/, const Slice& /*src*/, bool /*is_big*/) {
    return true;
  }

  // Always recurse into source tries.
  // Thread safety: may be called concurrently during parallel merge.
  bool may_add_trie(const std::string& /*key*/) { return true; }

  // Called after a trie node is created/merged during the merge process.
  // Override to compute the trie's _hash based on its children's hashes.
  // |trie| is the newly created trie node, |db| is the destination database.
  // Children's hashes are already computed (either copied or computed earlier).
  template <typename TriePtr, typename DB>
  void after_trie_merged(TriePtr& trie, DB* db) {}

  // Free big value from destination BigMemory
  template <typename LeafNode, typename DstCursor>
  void free_big(LeafNode& leaf, DstCursor& dst_cursor) {
    _BigValue* bvalue = (_BigValue*)leaf->vdata();
    dst_cursor.get_bigmemory().free(bvalue);
  }

  // Storage for the _BigValue returned by migrate_big_value
  mutable _BigValue _big_value_storage;

  // Copy a source big value into destination storage and return its descriptor.
  template <typename LeafNode, typename SrcCursor, typename DstCursor>
  MigratedValue migrate_big_value(LeafNode& leaf, SrcCursor& src_cursor,
                                  DstCursor& dst_cursor) {
    _BigValue* src_bvalue = (_BigValue*)leaf.vdata();
    offset_t src_offset(src_bvalue->chunk_offset);
    struct ChunkData {
      char data;
    };
    auto src_data =
        src_cursor._db->template resolve<ChunkData>(&src_offset, READ);
    uint32_t value_size = src_bvalue->value_size;

    _BigValue* dst_bvalue = &_big_value_storage;
    dst_cursor.get_bigmemory().alloc(value_size, dst_bvalue);
    offset_t dst_offset(dst_bvalue->chunk_offset);
    auto dst_data =
        dst_cursor._db->template resolve<ChunkData>(&dst_offset, WRITE);
    dst_cursor._db->copy((char*)dst_data, (char*)src_data, value_size);

    return {Slice((uint8_t*)&_big_value_storage, sizeof(_BigValue)), true};
  }
};

/**
 * @brief Merger for combining two tries
 *
 * Merges source trie into destination trie, using a MergePolicy to control
 * which nodes are copied, overwritten, or filtered. The policy's may_add_leaf,
 * may_add_trie, and may_overwrite methods determine merge behavior.
 *
 * Big values are migrated via the policy's migrate_big_value method, which
 * can copy them to the destination's BigMemory or convert them to small values.
 */
template <typename CursorDst, typename CursorSrc, typename MergePolicy>
struct _Merger {
  typedef _Merger<CursorDst, CursorSrc, MergePolicy> Merger;
  using Traits = typename CursorDst::Traits;
  using SrcTraits = typename CursorSrc::Traits;
  using Transition = typename CursorDst::Transition;
  using TrieNode = typename Transition::TrieNode;
  using LeafNode = typename Transition::LeafNode;
  using page_ptr = typename Transition::page_ptr;
  using trie_ptr = typename Transition::trie_ptr;
  using leaf_ptr = typename Transition::leaf_ptr;
  using offset_e = typename Transition::offset_e;
  using SrcTransition = typename CursorSrc::Transition;
  using SrcTrieNode = typename SrcTransition::TrieNode;
  using SrcLeafNode = typename SrcTransition::LeafNode;
  using src_offset_e = typename SrcTransition::offset_e;
  using BigMemory = typename CursorDst::BigMemory;

  struct _BranchBuilder {
    offset_e* _offsets;
    uint32_t _bitmap[8]{};
    uint16_t _count = 0;
    uint8_t _upper;
    bool _has_none = false;

    explicit _BranchBuilder(offset_e* offsets, uint8_t upper = 0)
        : _offsets(offsets), _upper(upper) {
      _offsets[TrieNode::NONE] = offset_e();
    }

    void add(int key, const offset_e& offset) {
      assert(!contains(key));
      _offsets[key] = offset;
      ++_count;
      if (key == TrieNode::NONE) {
        _has_none = true;
        return;
      }

      _upper |= 1u << TrieNode::branch_bits_group(key);
      _bitmap[key >> 5] |= uint32_t(1) << (key & 31);
    }

    bool contains(int key) const {
      if (key == TrieNode::NONE) return _has_none;
      return (_bitmap[key >> 5] & (uint32_t(1) << (key & 31))) != 0;
    }

    offset_e* offsets() const { return _offsets; }
    uint32_t* bitmap() { return _bitmap; }
    uint16_t count() const { return _count; }
    uint8_t upper() const { return _upper; }
  };

  static constexpr bool _has_may_add_leaf = !std::is_same_v<decltype(&MergePolicy::may_add_leaf), decltype(&StandardMergePolicy::may_add_leaf)>;
  static constexpr bool _has_may_add_trie = !std::is_same_v<decltype(&MergePolicy::may_add_trie), decltype(&StandardMergePolicy::may_add_trie)>;
  static constexpr bool _has_may_overwrite = !std::is_same_v<decltype(&MergePolicy::may_overwrite), decltype(&StandardMergePolicy::may_overwrite)>;

  CursorDst& dst_cursor;
  CursorSrc& src_cursor;
  MergePolicy& handler;
  std::array<offset_e, TrieNode::MAX_BRANCH_COUNT> _branch_offsets{};

  // Bind the cursors and policy used throughout this merge.
  _Merger(CursorDst& dest, CursorSrc& src, MergePolicy& handler)
      : dst_cursor(dest), src_cursor(src), handler(handler) {}


  // Allocate a destination node of the requested pointer type and size.
  template <typename NodePtr>
  NodePtr alloc_node(uint16_t node_size) {
    return dst_cursor._db->template alloc_node<NodePtr>(node_size);
  }

  // Free a destination node and, for a big leaf, its value through the policy.
  template <typename NodePtr>
  void free_node(NodePtr& node) {
    using PageHeader = typename Traits::PageHeader;
    static_assert(
        !std::is_same_v<NodePtr, page_ptr>,
        "free_node must be called with node pointers, not page pointers");

    if constexpr (NodePtr::type == LEAF) {
      if (node->is_big()) {
        handler.free_big(node, dst_cursor);
      }
    }

    page_ptr page = node - sizeof(PageHeader);
    dst_cursor._db->free(page);
  }

  // Create a destination leaf with the supplied key suffix and source value.
  // Big values are migrated through the policy before the leaf is allocated.
  MigratedValue source_value(SrcLeafNode& leaf) {
    if constexpr (requires { handler.source_value(leaf, src_cursor); }) {
      return handler.source_value(leaf, src_cursor);
    } else {
      return {leaf.value(), leaf.is_big()};
    }
  }

  leaf_ptr fill_leaf(const Slice& key, SrcLeafNode& src_leaf) {
    MigratedValue source = source_value(src_leaf);
    Slice src_value = source.data;
    bool is_big = source.is_big;
    if (is_big) {
      MigratedValue migrated =
          handler.migrate_big_value(src_leaf, src_cursor, dst_cursor);
      src_value = migrated.data;
      is_big = migrated.is_big;
    }
    src_cursor._db->prefetch(src_value.data(), READ);

    uint16_t vsize = src_value.size();
    leaf_ptr leaf = alloc_node<leaf_ptr>(LeafNode::size(key.size(), vsize));
    dst_cursor._db->prefetch(leaf->vdata(), WRITE);
    leaf->set(key, vsize);
    if (is_big) {
      leaf->set_big();
    }
    memcpy(leaf->vdata(), src_value.data(), vsize);

    return leaf;
  }

  // Resolve a source offset using the source database's addressing rules.
  template <typename T>
  typename SrcTraits::template Pointer<T> resolve_src(
      const src_offset_e* offset_ptr) {
    return src_cursor._db->template resolve<T>(offset_ptr);
  }

  // Prefetch a window of source branch offsets during sequential traversal.
  template <typename SrcTriePtr, typename SrcOffset>
  void prefetch_source_branch_window(const SrcTriePtr& src_trie,
                                    SrcOffset* src_child,
                                    size_t branch_index) {
    constexpr size_t prefetch_distance = 4;
    size_t branch_count = src_trie->branch_count();
    if (branch_index == 0) {
      for (size_t i = 0; i < prefetch_distance && i < branch_count; i++) {
        src_cursor._db->prefetch(src_child + i, READ);
      }
    }

    size_t lookahead = branch_index + prefetch_distance;
    if (lookahead < branch_count) {
      src_cursor._db->prefetch(src_child + prefetch_distance, READ);
    }
  }

  // Resolve a destination offset to a node pointer.
  template <typename T>
  typename Traits::template Pointer<T> resolve_dst(const offset_e* offset_ptr) {
    return dst_cursor._db->template resolve<T>(offset_ptr);
  }

  // Convert a destination node pointer to its database offset.
  template <typename T>
  offset_t resolve_offset(T ptr) {
    return dst_cursor._db->resolve(ptr);
  }

  // Merge the source cursor's current subtree into the destination.
  void exec() {
    // Pre-init BigMemory to avoid lazy-init race
    dst_cursor.get_bigmemory();
    std::string current_key = src_cursor.current_key;
    current_key.reserve(255);
    merge_node(current_key);
  }

  // Locate the current source node in the destination and dispatch its merge.
  // current_key holds the path to the source node's parent on entry.
  void merge_node(std::string& current_key) {
    if (!src_cursor.stack.size) return;
    size_t size = current_key.size();
    auto src = src_cursor.stack.back();
    if (src.is_leaf()) {
      auto& leaf = src.leaf();
      auto key = leaf->key();
      current_key.append((const char*)key.data(), key.size());
    } else {
      auto& trie = src.trie();
      current_key.append((const char*)trie->prefix(), trie->prefix_len());
    }

    dst_cursor.find(current_key);

    // Handle empty destination - deep copy entire source tree
    if (!dst_cursor.stack.size) {
      // Get root from source - it's the first element in the stack.
      // Undo the prefix append above — selective_deep_copy_trie will
      // re-append it when it resolves the root node.
      current_key.resize(size);
      selective_deep_copy_subtree(src_cursor.stack.front().offset,
                                  dst_cursor._root, current_key);
      src_cursor.pop();
      return;
    }

    assert(dst_cursor.current_key.size() <= current_key.size());
    assert(dst_cursor.current_key ==
           current_key.substr(0, dst_cursor.current_key.size()));

    auto& dst = dst_cursor.stack.back();
    if (dst.is_trie()) {
      merge_trie_node(dst, src, current_key);
    } else {
      if (!dst.leaf()->key_size && src.is_trie() && !dst.is_root()) {
        // dst is a none branch leaf and src is a trie -> we want to merge the
        // trie
        dst_cursor.pop();
        merge_trie_node(dst_cursor.stack.back(), src, current_key);
      } else {
        merge_leaf_node(dst, src, current_key);
      }
    }
    current_key.resize(size);
    src_cursor.pop();
  }

  // Overwrite a matching destination leaf or split it at the divergent prefix.
  void merge_leaf_node(typename CursorDst::Transition& dst,
                       typename CursorSrc::Transition& src,
                       std::string& current_key) {
    auto& dst_leaf = dst.leaf();
    assert(dst.prefix <= dst_leaf->key_size);

    // Check for exact key match: src is leaf and both keys end at split point
    if (src.is_leaf() && dst.cmp == 0) {
      auto& src_leaf = src.leaf();
      auto source = source_value(*src_leaf);
      // Exact match — check may_overwrite before touching anything
      if (!handler.may_overwrite(current_key, dst_leaf->value(),
                                 source.data, dst_leaf->is_big(),
                                 source.is_big)) {
        return;  // Keep dst unchanged
      }
      if (_same_inline_value(*dst_leaf, source)) return;
      // Overwrite: create new leaf with src's value, keeping dst's stored
      // key suffix. src may be positioned at a different trie depth than dst,
      // so src_leaf->key() may include bytes that already belong to dst's
      // parent path. The dst leaf already sits in the correct slot with the
      // correct suffix length.
      leaf_ptr new_leaf = fill_leaf(dst_leaf->key(), *src_leaf);
      leaf_ptr old_leaf = dst_leaf;
      dst_leaf = new_leaf;
      dst.update_leaf_offset();
      free_node(old_leaf);
      return;
    }

    int key = dst.prefix < dst_leaf->key_size
                  ? dst_leaf->data[dst.prefix]
                  : TrieNode::NONE;
    resolve_divergence(dst, src, key, [&]() {
      if (!dst.prefix) return resolve_offset(dst_leaf);
      _Inserter inserter(&dst, 0);
      leaf_ptr copy = inserter.copy_reduced_leaf(dst.prefix, dst_leaf);
      inserter.free_node(dst_leaf);
      return resolve_offset(copy);
    }, current_key);
  }

  // Merge into a matching destination trie or split its divergent prefix.
  void merge_trie_node(typename CursorDst::Transition& dst,
                       typename CursorSrc::Transition& src,
                       std::string& current_key) {
    auto& dst_trie = dst.trie();
    assert(dst.prefix <= dst_trie->prefix_len());
    uint8_t suffix_len = dst_trie->prefix_len() - dst.prefix;

    if (suffix_len == 0) {
      merge_into_trie(dst, src, current_key);
    } else {
      int key = dst_trie->prefix()[dst.prefix];
      resolve_divergence(dst, src, key, [&]() {
        trie_ptr new_trie =
            alloc_node<trie_ptr>(dst_trie->changed_len(suffix_len));
        new_trie->create(*dst_trie,
                         Slice(&dst_trie->prefix()[dst.prefix], suffix_len));
        free_node(dst_trie);
        return resolve_offset(new_trie);
      }, current_key);
    }
  }

  // Join divergent source and destination paths, filtering source nodes first.
  // prepare_child defers rewriting the destination until a split is needed.
  template <typename PrepareChild>
  void resolve_divergence(typename CursorDst::Transition& dst,
                          typename CursorSrc::Transition& src, int key1,
                          PrepareChild&& prepare_child, std::string& current_key) {
    uint16_t split_pos = dst.keypos + dst.prefix;
    assert(split_pos >= src.keypos);
    uint16_t src_split_pos = split_pos - src.keypos;
    assert(src_split_pos < 256);

    if (src.is_leaf()) {
      merge_divergent_leaf(dst, src, key1, src_split_pos, prepare_child,
                           current_key);
    } else if (split_pos < current_key.size()) {
      merge_divergent_trie(dst, src, key1, src_split_pos, prepare_child,
                           current_key);
    } else {
      assert(split_pos == current_key.size());
      merge_divergent_matching_prefix(dst, src, key1, prepare_child,
                                      current_key);
    }
  }

  // Split around an accepted source leaf and the existing destination child.
  template <typename PrepareChild>
  void merge_divergent_leaf(typename CursorDst::Transition& dst,
                            typename CursorSrc::Transition& src, int key1,
                            uint16_t src_split_pos, PrepareChild& prepare_child,
                            std::string& current_key) {
    uint16_t split_pos = dst.keypos + dst.prefix;
    int key = split_pos < current_key.size() ? (uint8_t)current_key[split_pos]
                                             : TrieNode::NONE;
    auto& src_leaf = src.leaf();
    assert(src_leaf->key_size >= src_split_pos);
    uint8_t suffix_len = src_leaf->key_size - src_split_pos;

    auto source = source_value(*src_leaf);
    if (!handler.may_add_leaf(current_key, source.data, source.is_big))
      return;

    offset_t child1 = prepare_child();
    trie_ptr new_trie =
        alloc_node<trie_ptr>(TrieNode::size(src_split_pos, key1, key));
    auto idxs = new_trie->create(
        Slice(current_key.data() + dst.keypos, dst.prefix), key1, key);
    new_trie->branch_offsets()[idxs.first] = child1;
    dst.trie() = new_trie;
    dst.link_idx = idxs.second;
    dst.update_trie_offset();

    leaf_ptr new_leaf = fill_leaf(
        Slice(&src_leaf->data[src_split_pos], suffix_len), *src_leaf);
    *dst.link() = resolve_offset(new_leaf);
    handler.after_trie_merged(new_trie, dst_cursor._db);
  }

  // Split a divergent source trie after filtering its subtree.
  template <typename PrepareChild>
  void merge_divergent_trie(typename CursorDst::Transition& dst,
                            typename CursorSrc::Transition& src, int key1,
                            uint16_t src_split_pos, PrepareChild& prepare_child,
                            std::string& current_key) {
    uint16_t split_pos = dst.keypos + dst.prefix;
    int key = (uint8_t)current_key[split_pos];
    auto& src_trie = src.trie();
    assert(src_trie->prefix_len() >= src_split_pos);
    uint8_t suffix_len = src_trie->prefix_len() - src_split_pos;
    Slice suffix_prefix((const char*)&src_trie->prefix()[src_split_pos],
                        suffix_len);

    size_t saved_key_len = current_key.size();
    if constexpr (_has_may_add_trie) {
      if (!handler.may_add_trie(current_key)) return;
    }

    offset_e offsets_raw[TrieNode::MAX_BRANCH_COUNT];
    _BranchBuilder branches(&offsets_raw[1]);
    size_t branch_index = 0;
    src_trie->for_each_branch([&](int k, auto* src_off) {
      prefetch_source_branch_window(src_trie, src_off, branch_index++);
      offset_e child_offset;
      if (selective_deep_copy_subtree(src_off, &child_offset, current_key)) {
        branches.add(k, child_offset);
      }
    });

    current_key.resize(saved_key_len);
    if (!branches.count()) return;

    trie_ptr suffix_trie =
        alloc_node<trie_ptr>(TrieNode::size(suffix_prefix.size(), branches.count()));
    suffix_trie->create(suffix_prefix, branches.offsets(), branches.bitmap(),
                        branches.upper());
    handler.after_trie_merged(suffix_trie, dst_cursor._db);

    offset_t child1 = prepare_child();
    trie_ptr new_trie =
        alloc_node<trie_ptr>(TrieNode::size(src_split_pos, key1, key));
    auto idxs = new_trie->create(
        Slice(current_key.data() + dst.keypos, dst.prefix), key1, key);
    new_trie->branch_offsets()[idxs.first] = child1;
    dst.trie() = new_trie;
    dst.link_idx = idxs.second;
    dst.update_trie_offset();
    *dst.link() = resolve_offset(suffix_trie);
    handler.after_trie_merged(new_trie, dst_cursor._db);
  }

  // Combine a source trie whose prefix ends at the destination split.
  template <typename PrepareChild>
  void merge_divergent_matching_prefix(
      typename CursorDst::Transition& dst,
      typename CursorSrc::Transition& src, int key1,
      PrepareChild& prepare_child, std::string& current_key) {
    auto src_trie = src.trie();
    bool shared = (src_trie->isset)(key1);
    offset_e offsets_raw[TrieNode::MAX_BRANCH_COUNT];
    _BranchBuilder branches(&offsets_raw[1]);
    branches.add(key1, prepare_child());

    size_t branch_index = 0;
    src_trie->for_each_branch([&](int k, auto* src_off) {
      prefetch_source_branch_window(src_trie, src_off, branch_index++);
      if (shared && k == key1) return;
      offset_e child_offset;
      if (selective_deep_copy_subtree(src_off, &child_offset, current_key)) {
        branches.add(k, child_offset);
      }
    });

    Slice prefix(current_key.data() + dst.keypos, dst.prefix);
    trie_ptr new_trie =
        alloc_node<trie_ptr>(TrieNode::size(prefix.size(), branches.count()));
    new_trie->create(prefix, branches.offsets(), branches.bitmap(),
                     branches.upper());
    dst.trie() = new_trie;
    dst.update_trie_offset();

    // Revisit a shared branch from its parent, unless its source is incomplete.
    if (shared && *src_trie->branch_offset(key1) != 0) {
      src_cursor.current_key.resize(current_key.size());
      src_cursor.push(src_trie->branch_offset(key1));
      size_t stack_before = dst_cursor.stack.size - 1;
      size_t keypos = dst.keypos;
      dst_cursor.stack.clear(stack_before);
      dst_cursor.current_key.resize(keypos);
      merge_node(current_key);
    }

    handler.after_trie_merged(new_trie, dst_cursor._db);
  }

  // Add source branches to a matching destination trie and merge shared ones.
  void merge_into_trie(typename CursorDst::Transition& dst,
                       typename CursorSrc::Transition& src,
                       std::string& current_key) {
    using SrcTrieNode = typename CursorSrc::Transition::TrieNode;
    using DstTrieNode = typename CursorDst::Transition::TrieNode;
    assert(dst.is_trie());
    assert(dst.prefix == dst.trie()->prefix_len());
    assert(current_key.size() >= dst_cursor.current_key.size());
    assert(current_key.size() < dst_cursor.current_key.size() + 256);
    uint8_t suffix_len = current_key.size() - dst_cursor.current_key.size();
    auto dst_trie = dst.trie();

    if (src.is_leaf()) return merge_leaf_into_trie(dst, src, suffix_len, current_key);

    auto& src_trie = src.trie();
    if (suffix_len) {
      // src prefix is longer -> selectively copy children, then build
      // a correctly-sized suffix trie from survivors only.

      offset_e offsets_raw[TrieNode::MAX_BRANCH_COUNT];
      _BranchBuilder branches(&offsets_raw[1]);
      size_t branch_index = 0;
      src_trie->for_each_branch([&](int k, auto* src_off) {
        prefetch_source_branch_window(src_trie, src_off, branch_index++);
        offset_e child_offset;
        if (selective_deep_copy_subtree(src_off, &child_offset, current_key)) {
          branches.add(k, child_offset);
        }
      });

      if (!branches.count()) return;  // nothing from source survived may_add

      Slice suffix_prefix(
          (const char*)&src_trie->prefix()[src_trie->prefix_len() - suffix_len],
          suffix_len);
      trie_ptr suffix_trie =
          alloc_node<trie_ptr>(TrieNode::size(suffix_prefix.size(), branches.count()));
      suffix_trie->create(suffix_prefix, branches.offsets(), branches.bitmap(),
                          branches.upper());

      uint16_t loffset;
      trie_ptr new_trie =
          expand_trie_with_branch(dst_trie, suffix_len, &loffset, current_key);

      dst.trie() = new_trie;
      dst.link_idx = loffset;
      *dst.link() = resolve_offset(suffix_trie);
      dst.update_trie_offset();

      // Compute _hash for suffix_trie - children have valid hashes from deep copy
      handler.after_trie_merged(suffix_trie, dst_cursor._db);

      // Compute _hash for new_trie - all children have valid hashes
      handler.after_trie_merged(new_trie, dst_cursor._db);
      return;
    }

    // Merge children of both tries into a flat offset array.
    // Shared branches are merged recursively after building the new trie.

    offset_e* offsets_buf = _branch_offsets.data() + 1;
    _BranchBuilder branches(offsets_buf, dst_trie->_branch_bits_index);

    struct SharedBranch {
      int key;
      src_offset_e* src_off;
      uint64_t dst_off;
    };
    SharedBranch shared[257];
    int shared_count = 0;
    // Copy all dst branches (they all survive)
    dst_trie->for_each_branch([&](int k, auto* off) {
      branches.add(k, *off);
    });

    // Record shared branches for later merge and add surviving source-only
    // branches directly to the builder.
    size_t source_branch_index = 0;
    src_trie->for_each_branch([&](int k, auto* src_off) {
      prefetch_source_branch_window(src_trie, src_off, source_branch_index++);
      const bool in_destination = branches.contains(k);
      if (in_destination) {
        // Shared branch — merge recursively later (skip incomplete src).
        if (*src_off != 0) {
          shared[shared_count++] = {
              k, src_off,
              branches.offsets()[k].raw()};
        }
      } else {
        // Src-only — selectively deep copy
        offset_e child_offset;
        if (selective_deep_copy_subtree(src_off, &child_offset, current_key)) {
          branches.add(k, child_offset);
        }
      }
    });

    // Build merged trie
    Slice prefix((const char*)dst_trie->prefix(), dst_trie->prefix_len());
    using PageHeader = typename Traits::PageHeader;
    page_ptr destination_page = dst_trie - sizeof(PageHeader);
    const bool reuse = branches.count() == dst_trie->branch_count() &&
                       !destination_page->needs_cow(dst_cursor._db);
    trie_ptr new_trie = dst_trie;
    if (reuse) {
      dst_cursor._db->make_dirty(new_trie);
    } else {
      new_trie =
          alloc_node<trie_ptr>(DstTrieNode::size(prefix.size(), branches.count()));
      new_trie->create(prefix, branches.offsets(), branches.bitmap(),
                       branches.upper());
      dst.trie() = new_trie;
      dst.update_trie_offset();
    }

    // Capture new_trie's parent stack depth and keypos once before the loop.
    // Each merge_node() call may deepen the stack; trim back before the next.
    size_t _stack_before_new_trie = dst_cursor.stack.size - 1;
    size_t _new_trie_keypos = dst.keypos;

    // Recursively merge shared branches.
    for (int si = 0; si < shared_count; si++) {
      int k = shared[si].key;
      auto* destination_child = new_trie->branch_offset(k);
      *destination_child = shared[si].dst_off;
      if (_merge_shared_leaf(destination_child, shared[si].src_off, current_key))
        continue;

      src_cursor.current_key.resize(current_key.size());
      src_cursor.push(shared[si].src_off);
      if (destination_child->type() == LEAF && shared[si].src_off->type() == LEAF) {
        dst_cursor.stack.clear(_stack_before_new_trie + 1);
        dst_cursor.stack.back().link_idx = new_trie->branch_index(k);
        dst_cursor.current_key = current_key;
        dst_cursor.rest_key.reset();
        dst_cursor.push(destination_child);
        auto& destination_leaf = dst_cursor.stack.back();
        auto& source_leaf = src_cursor.stack.back();
        destination_leaf.prefix = get_prefix(
          reinterpret_cast<const char*>(source_leaf.leaf()->data),
          reinterpret_cast<const char*>(destination_leaf.leaf()->data),
          source_leaf.leaf()->key_size, destination_leaf.leaf()->key_size,
          destination_leaf.cmp);
        const auto saved = current_key.size();
        current_key.append(reinterpret_cast<const char*>(source_leaf.leaf()->data),
                           source_leaf.leaf()->key_size);
        merge_leaf_node(destination_leaf, source_leaf, current_key);
        current_key.resize(saved);
        src_cursor.pop();
        continue;
      }
      dst_cursor.stack.clear(_stack_before_new_trie);
      dst_cursor.current_key.resize(_new_trie_keypos);
      merge_node(current_key);
    }

    // Compute _hash for new_trie - all children now have valid hashes
    handler.after_trie_merged(new_trie, dst_cursor._db);

    if (!reuse) free_node(dst_trie);
  }

  // Compare inline values; big values are never considered equal here.
  bool _same_inline_value(const LeafNode& destination, const MigratedValue& source) const {
    return !destination.is_big() && !source.is_big &&
           destination.vsize() == source.data.size() &&
           (!destination.vsize() ||
            std::memcmp(destination.vdata(), source.data.data(), destination.vsize()) == 0);
  }

  // Handle matching leaf branches directly; return false when they need
  // general merge traversal instead.
  bool _merge_shared_leaf(offset_e* destination, const src_offset_e* source,
                          std::string& current_key) {
    if (destination->type() != LEAF || source->type() != LEAF) return false;
    auto dst_leaf = resolve_dst<LeafNode>(destination);
    auto src_leaf = resolve_src<SrcLeafNode>(source);
    if (dst_leaf->key_size != src_leaf->key_size ||
        (dst_leaf->key_size &&
         std::memcmp(dst_leaf->data, src_leaf->data, dst_leaf->key_size) != 0))
      return false;
    auto value = source_value(*src_leaf);
    if constexpr (_has_may_overwrite) {
      const auto saved = current_key.size();
      current_key.append(reinterpret_cast<const char*>(src_leaf->data), src_leaf->key_size);
      const bool overwrite = handler.may_overwrite(
          current_key, dst_leaf->value(), value.data,
          dst_leaf->is_big(), value.is_big);
      current_key.resize(saved);
      if (!overwrite) return true;
    }
    if (_same_inline_value(*dst_leaf, value)) return true;
    auto replacement = fill_leaf(dst_leaf->key(), *src_leaf);
    *destination = resolve_offset(replacement);
    free_node(dst_leaf);
    return true;
  }

  // Add an accepted source leaf as a new branch of the destination trie.
  void merge_leaf_into_trie(typename CursorDst::Transition& dst,
                            typename CursorSrc::Transition& src,
                            int suffix_len, std::string& current_key) {
    // src is a leaf -> insert into dst trie (if may_add allows)
    auto& src_leaf = src.leaf();

    auto source = source_value(*src_leaf);
    if (!handler.may_add_leaf(current_key, source.data, source.is_big))
      return;  // rejected

    uint16_t loffset;
    trie_ptr new_trie =
        expand_trie_with_branch(dst.trie(), suffix_len, &loffset, current_key);

    assert(src_leaf->key_size >= suffix_len);
    uint8_t split_pos = src_leaf->key_size - suffix_len;
    leaf_ptr new_leaf =
        fill_leaf(Slice(&src_leaf->data[split_pos], suffix_len), *src_leaf);

    dst.trie() = new_trie;
    dst.link_idx = loffset;
    *dst.link() = resolve_offset(new_leaf);
    dst.update_trie_offset();

    // Compute _hash for new_trie - all children have valid hashes
    handler.after_trie_merged(new_trie, dst_cursor._db);
  }

  // Replace a destination trie with a copy containing an additional branch;
  // return the new trie and write the new branch's index to loffset.
  typename CursorDst::Transition::trie_ptr expand_trie_with_branch(
      typename CursorDst::Transition::trie_ptr& dst_trie, int suffix_len,
      uint16_t* loffset, std::string& current_key) {
    int branch_key = suffix_len ? (uint8_t)current_key[dst_cursor.current_key.size()]
                                : TrieNode::NONE;
    assert(!(branch_key == TrieNode::NONE ? dst_trie->has_none()
                                          : (dst_trie->isset)(branch_key)));
    // otherwise find would have walked down

    trie_ptr new_trie =
        alloc_node<trie_ptr>(dst_trie->increment_size(branch_key));
    *loffset = new_trie->create(*dst_trie, branch_key);
    free_node(dst_trie);
    return new_trie;
  }

  // ── Selective (filtered) deep copy ────────────────────────────────────
  // These variants consult handler.may_add() for every leaf and propagate
  // rejections upward: if a whole sub-trie becomes empty, the branch is
  // dropped from its parent.  Returns true iff at least one leaf survived.

  /**
   * @brief Selectively deep copy an entire subtree, filtering leaves via
   * may_add.
   * @param src_offset Source offset to copy from
   * @param parent_link Pointer to parent's offset slot to set (zeroed when
   * rejected)
   * @return true if at least one leaf was copied into the destination
   */
  bool selective_deep_copy_subtree(const src_offset_e* src_offset,
                                   offset_e* parent_link,
                                   std::string& current_key) {
    if (*src_offset == 0) {
      *parent_link = offset_e();
      return false;
    }

    if (src_offset->type() == LEAF) {
      return selective_deep_copy_leaf(src_offset, parent_link, current_key);
    } else {
      return selective_deep_copy_trie(src_offset, parent_link, current_key);
    }
  }

  /**
   * @brief Selectively deep copy a single leaf, consulting may_add.
   *
   * Reconstructs the full key from current_key + the leaf's own suffix,
   * calls handler.may_add_leaf(), and only copies the leaf if allowed.
   */
  bool selective_deep_copy_leaf(const src_offset_e* src_offset,
                                offset_e* parent_link,
                                std::string& current_key) {
    auto src_leaf = resolve_src<SrcLeafNode>(src_offset);

    if constexpr (_has_may_add_leaf) {
      size_t saved = current_key.size();
      current_key.append((const char*)src_leaf->data, src_leaf->key_size);

      auto source = source_value(*src_leaf);
      bool accepted = handler.may_add_leaf(current_key, source.data,
                                            source.is_big);
      current_key.resize(saved);

      if (!accepted) {
        *parent_link = offset_e();
        return false;
      }
    }

    leaf_ptr new_leaf = fill_leaf(Slice(src_leaf->key()), *src_leaf);
    *parent_link = resolve_offset(new_leaf);
    return true;
  }

  // Remove empty child links after filtering; free the trie if none survive.
  bool clean_filtered_trie(trie_ptr& trie) {
    offset_e offsets_raw[TrieNode::MAX_BRANCH_COUNT];
    _BranchBuilder branches(&offsets_raw[1]);

    trie->for_each_branch([&](int key, auto* child) {
      if (*child == 0) return;
      branches.add(key, *child);
    });

    if (!branches.count()) {
      free_node(trie);
      return false;
    }

    Slice prefix((const char*)trie->prefix(), trie->prefix_len());
    using PageHeader = typename Traits::PageHeader;
    page_ptr old_page = trie - sizeof(PageHeader);
    page_ptr new_page = dst_cursor._db->alloc_slot(old_page->slot_id);
    new_page->used = old_page->used;
    trie_ptr cleaned = new_page + sizeof(PageHeader);
    cleaned->create(prefix, branches.offsets(), branches.bitmap(),
                    branches.upper());
    free_node(trie);
    trie = cleaned;
    return true;
  }

  /**
   * @brief Selectively deep copy a trie and its subtree, dropping rejected
   * leaves.
   *
   * Copies the source node shape first and fills its child links directly.
   * The node is rebuilt only when a child is actually filtered.
   * Returns false (and writes a zero offset) when no child survives.
   */
  bool selective_deep_copy_trie(const src_offset_e* src_offset,
                                offset_e* parent_link,
                                std::string& current_key) {
    auto src_trie = resolve_src<SrcTrieNode>(src_offset);

    size_t saved = current_key.size();

    // Append compressed prefix when may_add_leaf or may_add_trie needs
    // the full reconstructed key for filtering decisions.
    if constexpr (_has_may_add_trie || _has_may_add_leaf) {
      current_key.append((const char*)src_trie->prefix(), src_trie->prefix_len());
    }

    if constexpr (_has_may_add_trie) {
      // Early-out: let the policy reject the entire subtree by prefix
      if (!handler.may_add_trie(current_key)) {
        current_key.resize(saved);
        *parent_link = offset_e();
        return false;
      }
    }

    Slice prefix((const char*)src_trie->prefix(), src_trie->prefix_len());
    trie_ptr dst_trie = alloc_node<trie_ptr>(src_trie->size());
    if constexpr (std::is_same_v<SrcTrieNode, TrieNode>) {
      memcpy(static_cast<char*>(dst_trie), static_cast<const char*>(src_trie),
             src_trie->size());
    } else {
      dst_trie->create(*src_trie, prefix);
    }

    bool filtered = false;
    uint16_t branch_index = 0;
    src_trie->for_each_branch([&](int, auto* src_child) {
      prefetch_source_branch_window(src_trie, src_child, branch_index);
      offset_e* dst_child = &dst_trie->branch_offsets()[branch_index++];
      if (!selective_deep_copy_subtree(src_child, dst_child, current_key)) {
        filtered = true;
      }
    });

    current_key.resize(saved);

    if (filtered && !clean_filtered_trie(dst_trie)) {
      *parent_link = offset_e();
      return false;
    }

    *parent_link = resolve_offset(dst_trie);
    return true;
  }
};

}  // namespace leaves

#endif  // _LEAVES_MERGER_HPP
