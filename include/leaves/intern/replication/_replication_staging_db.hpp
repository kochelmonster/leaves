/*
Internal database for staging replication data without application aspects.
*/
#ifndef _LEAVES__REPLICATION_STAGING_DB_HPP
#define _LEAVES__REPLICATION_STAGING_DB_HPP

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "../db/_db.hpp"

namespace leaves {

template <typename Storage>
struct _ReplicationStagingDB
    : _DB<Storage, _Transaction<typename Storage::Traits>, _DBHeader<Storage>,
          _ReplicationStagingDB<Storage>, DefaultAspect> {
  using Base =
      _DB<Storage, _Transaction<typename Storage::Traits>, _DBHeader<Storage>,
          _ReplicationStagingDB<Storage>, DefaultAspect>;
  using Base::Base;

  static constexpr uint16_t DB_TYPE_ID = 4;
};

template <typename Storage>
struct _ReplicationStaging {
  using DB = _ReplicationStagingDB<Storage>;
  static constexpr std::string_view PREFIX = "~lrs_";
  inline static std::atomic<uint64_t> _next_id{0};

  Storage& _storage;
  DB* _db = nullptr;
  std::string _name;

  explicit _ReplicationStaging(Storage& storage) : _storage(storage) {}

  ~_ReplicationStaging() {
    try {
      close();
    } catch (const std::exception& e) {
      LEAVES_INTERNAL_LOG(LEAVES_LOG_ERROR,
                          "Failed to remove replication staging database: %s\n",
                          e.what());
    }
  }

  _ReplicationStaging(const _ReplicationStaging&) = delete;
  _ReplicationStaging& operator=(const _ReplicationStaging&) = delete;

  DB* open() {
    if (_db) throw std::logic_error("Replication staging database already open");
    std::scoped_lock lock(_storage.file_lock());
    const auto current_prefix =
        std::format("{}{:08x}_", PREFIX, _storage.sanitize_generation());
    std::vector<std::string> existing;
    std::vector<std::string> stale;
    _storage._for_each_db_entry([&](auto& entry) {
      if (!entry.offset) return true;
      std::string name(entry.name);
      existing.push_back(name);
      if (name.starts_with(PREFIX) && !name.starts_with(current_prefix)) {
        auto block = _storage.resolve(&entry.offset, READ);
        const auto* header = reinterpret_cast<const _DBHeader<Storage>*>(
            static_cast<char*>(block));
        if (header->db_type_id == DB::DB_TYPE_ID) stale.push_back(name);
      }
      return true;
    });

    for (const auto& name : stale) {
      _storage.template open<_ReplicationStagingDB>(name.c_str());
      _storage.template remove<_ReplicationStagingDB>(name);
    }

    do {
      _name = std::format("{}{:08x}_{:016x}", current_prefix, get_process_id(),
                          _next_id.fetch_add(1, std::memory_order_relaxed));
    } while (std::find(existing.begin(), existing.end(), _name) != existing.end());
    _db = _storage.template open<_ReplicationStagingDB>(_name.c_str());
    return _db;
  }

  void close() {
    if (!_db) return;
    _storage.template remove<_ReplicationStagingDB>(_name);
    _db = nullptr;
    _name.clear();
  }
};

}  // namespace leaves

#endif  // _LEAVES__REPLICATION_STAGING_DB_HPP
