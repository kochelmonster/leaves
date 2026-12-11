/*
Chunked serialization of deferred replication values.
*/
#ifndef _LEAVES__BIG_VALUE_SENDER_HPP
#define _LEAVES__BIG_VALUE_SENDER_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "../core/_util.hpp"
#include "../memory/_bigmemory.hpp"
#include "_replication_protocol.hpp"

namespace leaves {

template <typename Sender>
struct _BigValueSender {
  using Traits = typename Sender::Traits;

  size_t _index = 0;
  uint64_t _offset = 0;  // Offset within the current header followed by its data.

  BigValueStartHeader begin(const Sender& sender) {
    _index = 0;
    _offset = 0;
    const auto& values = sender.pending_big_values();
    constexpr size_t page_size = Traits::PAGE_SIZES[Traits::PAGE_SIZES_COUNT - 1];
    uint64_t total = 0;
    for (const auto& value : values) {
      total += padding(sizeof(_FreeKey) + size_t(value.value_size), page_size);
    }

    BigValueStartHeader header;
    header.count = values.size();
    header.total_aligned_size = total;
    return header;
  }

  bool complete(const Sender& sender) const {
    return _index >= sender.pending_big_values().size();
  }

  // Appends one stream chunk and returns the number of value bytes appended.
  template <typename Builder>
  size_t append_chunk(Sender& sender, Builder& builder, size_t chunk_size) {
    const auto& values = sender.pending_big_values();
    size_t written = 0;
    size_t value_bytes = 0;
    while (_index < values.size() && written < chunk_size) {
      const auto& value = values[_index];
      if (_offset < sizeof(BigValueDataHeader)) {
        BigValueDataHeader header;
        header.wire_chunk_offset = value.wire_chunk_offset;
        header.value_size = value.value_size;
        size_t count = (std::min)(sizeof(header) - size_t(_offset),
                                  chunk_size - written);
        builder.append_payload(reinterpret_cast<const uint8_t*>(&header) +
                                   size_t(_offset),
                               count);
        _offset += count;
        written += count;
      }

      if (_offset >= sizeof(BigValueDataHeader)) {
        uint64_t data_offset = _offset - sizeof(BigValueDataHeader);
        size_t count = static_cast<size_t>((std::min)(
            uint64_t(value.value_size) - data_offset,
            uint64_t(chunk_size - written)));
        if (count) {
          const uint8_t* data = sender.resolve_big_value(value).first;
          builder.append_payload(data + size_t(data_offset), count);
          _offset += count;
          written += count;
          value_bytes += count;
        }
        if (_offset - sizeof(BigValueDataHeader) == value.value_size) {
          ++_index;
          _offset = 0;
        }
      }
    }
    return value_bytes;
  }
};

}  // namespace leaves

#endif  // _LEAVES__BIG_VALUE_SENDER_HPP
