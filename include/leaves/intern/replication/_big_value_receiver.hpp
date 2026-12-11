/*
Replication-side receiver for large value chunks and deferred payloads.
*/
#ifndef _LEAVES__BIG_VALUE_RECEIVER_HPP
#define _LEAVES__BIG_VALUE_RECEIVER_HPP

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <unordered_map>

#include "../core/_exception.hpp"
#include "../core/_util.hpp"
#include "../memory/_bigmemory.hpp"
#include "../memory/_memory.hpp"
#include "_replication_protocol.hpp"
#include "_replication_staging_db.hpp"

namespace leaves {

struct _ReceivedBigValue {
  offset_t offset;
  uint32_t size;
};

// Big Value Receiver — receives and stores big values during replication
//
// Manages the receiver-side state for big value streaming:
//   1. Allocates persistent storage on BIG_VALUE_START
//   2. Writes incoming data chunks on BIG_VALUE_DATA
//   3. Supplies received bytes to the merge policy
//   4. Returns temporary storage after the merge
//
// Error handling: methods return _Error (code + message). The FSM checks
// the return value and calls _transition_to_error if needed.

template <typename DB>
struct _BigValueReceiver {
  using Traits = typename DB::Traits;

  // Dummy struct for raw data pointers (same as in the FSM)
  struct Chunk {};
  using chunk_ptr = typename Traits::template Pointer<Chunk>;
  using offset_t = leaves::offset_t;

  static constexpr size_t MAX_PAGE_SIZE =
      Traits::PAGE_SIZES[Traits::PAGE_SIZES_COUNT - 1];
  static constexpr size_t AREA_SIZE = Traits::AREA_SIZE;
  static constexpr size_t FREE_KEY_SIZE = sizeof(_FreeKey);
  static constexpr size_t DEFAULT_MAX_SIZE = 256 * 1024 * 1024;  // 256MB

  // Error result from an operation
  struct _Error {
    ReplicationError code = ReplicationError::NONE;
    std::string message;
    explicit operator bool() const { return code != ReplicationError::NONE; }
  };

  // Storage state
  std::unordered_map<uint64_t, _ReceivedBigValue> _offsets;
  std::unique_ptr<_ReplicationStaging<typename DB::Storage>> _staging;
  std::vector<uint8_t> _tmp_area;
  bool _using_tmp_area;
  chunk_ptr _area;
  offset_t _area_offset;
  size_t _area_size;
  size_t _write_pos;
  uint32_t _expected_count;
  uint32_t _received_count;

  // Stream parsing state
  uint8_t _header_buf[sizeof(BigValueDataHeader)];
  uint64_t _stream_offset;  // Offset within the current header and value.
  uint32_t _current_size;

  size_t _max_size;
  DB* _db;
  _BigValueReceiver(DB* db, size_t max_size = DEFAULT_MAX_SIZE)
      : _tmp_area(AREA_SIZE),
        _using_tmp_area(false),
        _area(nullptr),
        _area_offset(0),
        _area_size(0),
        _write_pos(0),
        _expected_count(0),
        _received_count(0),
        _stream_offset(0),
        _current_size(0),
        _max_size(max_size),
        _db(db) {}

  ~_BigValueReceiver() = default;

  void begin_session() { clear(); }
  void finish_session() { clear(); }
  void abort() { clear(); }

  // Clear storage state after merge or before a new session.
  void clear() {
    _area = nullptr;
    if (_staging) {
      _staging->close();
      _staging.reset();
    }
    _offsets.clear();
    _using_tmp_area = false;
    _area_offset = 0;
    _area_size = 0;
    _write_pos = 0;
    _expected_count = 0;
    _received_count = 0;
    _stream_offset = 0;
    _current_size = 0;
  }

  // Process BIG_VALUE_START payload.
  // Allocates large temporary storage in a separate database.
  _Error begin(const Slice& payload) {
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

    constexpr uint64_t overhead = sizeof(Area) + AREA_SIZE - 1 +
                                  FREE_KEY_SIZE + MAX_PAGE_SIZE - 1;
    constexpr uint64_t limit =
        (std::min)(uint64_t(SIZE_MAX),
                   uint64_t((std::numeric_limits<uint32_t>::max)()));
    if (total_aligned_size > limit - overhead) {
      return {ReplicationError::RESOURCE_LIMIT,
              "Big value allocation overflow"};
    }
    if (total_aligned_size <= AREA_SIZE) {
      // Small transfer: store data in temporary in-memory area and defer
      // allocation to merge-time copy.
      _using_tmp_area = true;
      _area = nullptr;
      _area_offset = 0;
      _area_size = AREA_SIZE;
    } else {
      _using_tmp_area = false;
      try {
        _staging = std::make_unique<_ReplicationStaging<typename DB::Storage>>(
            _db->_storage);
        auto* staging_db = _staging->open();
        auto cursor = staging_db->create_cursor();
        cursor->find("payload");
        cursor->reserve(static_cast<size_t>(total_aligned_size));
        const auto* value = reinterpret_cast<const _BigValue*>(
            cursor->stack.back().leaf()->vdata());
        _area_offset = value->chunk_offset;
        // Publish the allocation before receiving chunks so recovery owns it.
        if (!cursor->commit())
          throw std::runtime_error("Replication staging commit rejected");
        cursor.reset();
        _area = staging_db->template resolve<Chunk>(&_area_offset, WRITE);
        _area_size = static_cast<size_t>(total_aligned_size);
      } catch (const std::exception& e) {
        return {ReplicationError::INTERNAL_ERROR, e.what()};
      }
    }
    _write_pos = 0;
    _offsets.clear();

    // Reset stream parsing state
    _stream_offset = 0;
    _current_size = 0;

    return {};
  }

  // Process BIG_VALUE_DATA payload.
  // Returns bytes_delta (for progress tracking) and all_received flag.
  _Error append(const Slice& payload, size_t& bytes_delta,
                bool& all_received) {
    char* base = _using_tmp_area ? (char*)_tmp_area.data() : (char*)_area;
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

        size_t chunk_size = FREE_KEY_SIZE + _current_size;
        size_t aligned_size = padding(chunk_size, MAX_PAGE_SIZE);

        if (_write_pos > _area_size || aligned_size > _area_size - _write_pos) {
          return {ReplicationError::INTERNAL_ERROR,
                  "Big value area overflow"};
        }

        offset_t data_offset = _area_offset + _write_pos + FREE_KEY_SIZE;
        if (!_offsets.emplace(hdr->wire_chunk_offset,
                              _ReceivedBigValue{data_offset, _current_size})
                 .second) {
          return {ReplicationError::INVALID_MESSAGE,
                  "Duplicate big value offset"};
        }
      }

      size_t data_received = size_t(_stream_offset - sizeof(BigValueDataHeader));
      size_t data_needed = _current_size - data_received;
      size_t data_available = end - ptr;
      size_t data_to_read = (std::min)(data_needed, data_available);

      if (data_to_read > 0) {
        char* chunk_ptr = base + _write_pos;
        std::memcpy(chunk_ptr + FREE_KEY_SIZE + data_received, ptr,
                    data_to_read);
        _stream_offset += data_to_read;
        ptr += data_to_read;
        bytes_delta += data_to_read;
      }

      if (_stream_offset - sizeof(BigValueDataHeader) == _current_size) {
        size_t chunk_size = FREE_KEY_SIZE + _current_size;
        _write_pos += padding(chunk_size, MAX_PAGE_SIZE);
        ++_received_count;
        _stream_offset = 0;
      }
    }

    all_received = (_received_count >= _expected_count);
    return {};
  }

  const char* data(const _ReceivedBigValue& value) const {
    uint64_t base_offset = _using_tmp_area ? 0 : uint64_t(_area_offset);
    uint64_t value_offset = uint64_t(value.offset);
    if (value_offset < base_offset ||
        value_offset - base_offset > _area_size ||
        value.size > _area_size - (value_offset - base_offset)) {
      throw std::runtime_error("Received big value is outside temporary storage");
    }
    if (!_using_tmp_area && !_area)
      throw std::runtime_error("Temporary big value storage is unavailable");
    const char* base = _using_tmp_area
                           ? reinterpret_cast<const char*>(_tmp_area.data())
                           : static_cast<const char*>(_area);
    return base + (value_offset - base_offset);
  }

  // Accessors
  auto& offsets() { return _offsets; }
  const auto& offsets() const { return _offsets; }
  bool using_tmp_area() const { return _using_tmp_area; }
  const uint8_t* tmp_area_data() const { return _tmp_area.data(); }
  size_t area_size() const { return _area_size; }
  bool has_area() const { return bool(_staging); }
};

}  // namespace leaves

#endif  // _LEAVES__BIG_VALUE_RECEIVER_HPP
