/*
Replication-side receiver for large value chunks and deferred payloads.
*/
#ifndef _LEAVES__BIG_VALUE_RECEIVER_HPP
#define _LEAVES__BIG_VALUE_RECEIVER_HPP

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <unordered_map>

#include "../core/_exception.hpp"
#include "../core/_util.hpp"
#include "../memory/_bigmemory.hpp"
#include "../memory/_memory.hpp"
#include "_replication_protocol.hpp"
#include "_replication_staging_db.hpp"

namespace leaves {

template <typename DB>
struct _ReceivedBigValue {
  using chunk_ptr =
      typename DB::Traits::template Pointer<_BigValueChunk>;

  chunk_ptr chunk;
  uint32_t size;
  bool complete = false;
};

// Big Value Receiver — receives and stores big values during replication
//
// Manages the receiver-side state for big value streaming:
// Copies the stream from BIG_VALUE_START and BIG_VALUE_DATA directly into the
// big-value allocations owned by the received-trie staging database.
//
// Error handling: methods return _Error (code + message). The FSM checks
// the return value and calls _transition_to_error if needed.

template <typename DB>
struct _BigValueReceiver {
  using Traits = typename DB::Traits;

  static constexpr size_t DEFAULT_MAX_SIZE = 256 * 1024 * 1024;  // 256MB
  using ReceivedValue = _ReceivedBigValue<DB>;
  using ReceivedValues = std::unordered_map<uint64_t, ReceivedValue>;

  // Error result from an operation
  struct _Error {
    ReplicationError code = ReplicationError::NONE;
    std::string message;
    explicit operator bool() const { return code != ReplicationError::NONE; }
  };

  // Storage state
  ReceivedValues* _values = nullptr;
  ReceivedValue* _current_value = nullptr;
  uint32_t _expected_count;
  uint32_t _received_count;

  // Stream parsing state
  uint8_t _header_buf[sizeof(BigValueDataHeader)];
  uint64_t _stream_offset;  // Offset within the current header and value.
  uint32_t _current_size;

  size_t _max_size;
  DB* _db;
  _BigValueReceiver(DB* db, size_t max_size = DEFAULT_MAX_SIZE)
      : _expected_count(0),
        _received_count(0),
        _stream_offset(0),
        _current_size(0),
        _max_size(max_size),
        _db(db) {
    assert(_db);
  }

  ~_BigValueReceiver() = default;

  void begin_session() { clear(); }
  void finish_session() { clear(); }
  void abort() { clear(); }

  // Clear storage state after merge or before a new session.
  void clear() {
    _values = nullptr;
    _current_value = nullptr;
    _expected_count = 0;
    _received_count = 0;
    _stream_offset = 0;
    _current_size = 0;
  }

  _Error begin(const Slice& payload, ReceivedValues& values) {
    if (_expected_count != 0) {
      return {ReplicationError::INVALID_STATE,
              "Big value transfer already staged"};
    }
    if (payload.size() < sizeof(BigValueStartHeader)) {
      return {ReplicationError::INVALID_MESSAGE,
              "BIG_VALUE_START payload too small"};
    }

    const auto* hdr = (const BigValueStartHeader*)payload.data();

    _expected_count = hdr->count;
    _received_count = 0;
    uint64_t total_aligned_size = hdr->total_aligned_size;

    if (total_aligned_size > _max_size) {
      return {ReplicationError::RESOURCE_LIMIT,
              "Big value total size exceeds limit"};
    }
    if (_expected_count == 0) {
      return {ReplicationError::INVALID_MESSAGE,
              "Big value count must be nonzero"};
    }
    if (values.size() != _expected_count) {
      return {ReplicationError::INVALID_MESSAGE,
              "Big value count does not match staged trie"};
    }
    _values = &values;

    // Reset stream parsing state
    _stream_offset = 0;
    _current_size = 0;

    return {};
  }

  // Process BIG_VALUE_DATA payload.
  // Returns bytes_delta (for progress tracking) and all_received flag.
  _Error append(const Slice& payload, size_t& bytes_delta,
                bool& all_received) {
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(payload.data());
    const uint8_t* end = ptr + payload.size();

    bytes_delta = 0;
    all_received = false;

    while (ptr < end) {
      if (_received_count >= _expected_count) {
        return {ReplicationError::INVALID_MESSAGE,
                "Too many big value records"};
      }
      if (_stream_offset < sizeof(BigValueDataHeader)) {
        size_t header_needed =
            sizeof(BigValueDataHeader) - size_t(_stream_offset);
        size_t header_available = end - ptr;
        size_t header_to_read = (std::min)(header_needed, header_available);

        std::memcpy(_header_buf + size_t(_stream_offset), ptr, header_to_read);
        _stream_offset += header_to_read;
        ptr += header_to_read;

        if (_stream_offset < sizeof(BigValueDataHeader)) break;

        const auto* hdr = (const BigValueDataHeader*)_header_buf;
        _current_size = hdr->value_size;
        auto value = _values->find(hdr->wire_chunk_offset);
        if (value == _values->end() ||
            value->second.size != _current_size) {
          return {ReplicationError::INVALID_MESSAGE,
                  "Received big value is not staged"};
        }
        if (value->second.complete) {
          return {ReplicationError::INVALID_MESSAGE,
                  "Duplicate big value offset"};
        }
        _current_value = &value->second;
      }

      size_t data_received = size_t(_stream_offset - sizeof(BigValueDataHeader));
      size_t data_needed = _current_size - data_received;
      size_t data_available = end - ptr;
      size_t data_to_read = (std::min)(data_needed, data_available);

      if (data_to_read > 0) {
        _db->_storage.copy(
          reinterpret_cast<char*>(&*_current_value->chunk) + data_received,
          ptr, data_to_read);
        _db->_storage.make_dirty(_current_value->chunk);
        _stream_offset += data_to_read;
        ptr += data_to_read;
        bytes_delta += data_to_read;
      }

      if (_stream_offset - sizeof(BigValueDataHeader) == _current_size) {
        _current_value->complete = true;
        _current_value = nullptr;
        ++_received_count;
        _stream_offset = 0;
      }
    }

    all_received = (_received_count >= _expected_count);
    return {};
  }

  bool has_area() const { return _values != nullptr; }
};

}  // namespace leaves

#endif  // _LEAVES__BIG_VALUE_RECEIVER_HPP
