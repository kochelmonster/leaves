#include <emscripten.h>
#include <emscripten/bind.h>
#include <emscripten/val.h>

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_set>
#include <variant>

#include <leaves/intern/storage/_browserstore.hpp>
#include <leaves/intern/replication/_replication_db.hpp>

#ifdef LEAVES_ASYNCIFY
#define INSPECTOR_ASYNC
#else
#define INSPECTOR_ASYNC , emscripten::async()
#endif

EM_ASYNC_JS(int, inspector_read,
            (const char* name, double offset, void* out, unsigned size,
             double* area_start), {
  try {
    const result = await Module.leavesInspectorRead(UTF8ToString(name), offset, size);
    if (out && size) {
      if (result.bytes.length !== size) {
        throw new Error('Inspector returned an incomplete storage read');
      }
      HEAPU8.set(result.bytes, out);
    }
    HEAPF64[area_start >> 3] = result.start;
    return 0;
  } catch (error) {
    Module.inspectorError = String(error.message || error);
    return -1;
  }
});

namespace {

using emscripten::val;
using Traits = leaves::_BrowserStoreTraits<>;

struct _InspectorOperations : leaves::_BrowserOperations<Traits::AREA_SIZE> {
  uint64_t _read(uint64_t offset, void* data, size_t size) const {
    double start = 0;
    if (inspector_read(_store_name.c_str(), static_cast<double>(offset),
                       data, size, &start)) {
      throw leaves::LeavesException(
          val::module_property("inspectorError").as<std::string>());
    }
    return static_cast<uint64_t>(start);
  }

  void read(leaves::offset_t offset, void* data, size_t size) const {
    _read(static_cast<uint64_t>(offset), data, size);
  }

  uint64_t area_start(uint64_t offset) const { return _read(offset, nullptr, 0); }
  void close() {}

  template <typename Blocks>
  void write_batch(Blocks&, bool = false) {
    throw leaves::LeavesException("Inspector storage is read-only");
  }
};

struct _InspectorStore
    : leaves::_CacheStore<Traits, _InspectorOperations, _InspectorStore> {
  using Base = leaves::_CacheStore<Traits, _InspectorOperations, _InspectorStore>;

  _InspectorStore(const std::string& name, size_t capacity)
      : Base(capacity, 0, Traits::AREA_SIZE) {
    _store_name = name;
    auto buffer = std::make_unique<char[]>(4 * leaves::K);
    read(0, buffer.get(), 4 * leaves::K);
    if (std::memcmp(buffer.get(), leaves::BROWSERSTORE_SIGNATURE,
                    sizeof(leaves::BROWSERSTORE_SIGNATURE)) != 0) {
      throw leaves::TypeMismatch("Invalid BrowserStore signature");
    }
    _header = reinterpret_cast<FileHeader*>(buffer.release());
  }

  ~_InspectorStore() {
    _dbs.clear();
    reset_cache_state();
    delete[] reinterpret_cast<char*>(_header);
  }

  uint32_t sanitize_generation() { return _header->sanitize_generation; }

  uint16_t _type(const std::string& name) {
    uint16_t result = 0;
    bool found = false;
    _for_each_db_entry([&](auto& entry) {
      if (!entry.offset || name != entry.name) return true;
      leaves::_DBHeader<_InspectorStore> header{};
      read(entry.offset, &header, sizeof(header));
      result = header.db_type_id;
      found = true;
      return false;
    });
    if (!found) throw leaves::WrongValue("Database does not exist in read-only storage");
    return result;
  }

  template <typename Database, typename... Args>
  Database* _open(const std::string& name, Args&&... args) {
    auto cached = _dbs.find(name);
    if (cached != _dbs.end()) {
      if (cached->second.type_id != Database::DB_TYPE_ID) {
        throw leaves::TypeMismatch("Wrong database type in inspector cache");
      }
      return static_cast<Database*>(cached->second.db);
    }
    Database* result = nullptr;
    _for_each_db_entry([&](auto& entry) {
      if (!entry.offset || name != entry.name) return true;
      result = new Database(*this, entry.offset, name, std::forward<Args>(args)...);
      return false;
    });
    if (!result) throw leaves::WrongValue("Database does not exist in read-only storage");
    _dbs[name] = leaves::_DBSlot::make(result);
    return result;
  }

  val list_db_info() {
    val result = val::array();
    _for_each_db_entry([&](auto& entry) {
      if (!entry.offset) return true;
      leaves::_DBHeader<_InspectorStore> header{};
      read(entry.offset, &header, sizeof(header));
      val info = val::object();
      info.set("name", std::string(entry.name));
      info.set("typeId", header.db_type_id);
      result.call<void>("push", info);
      return true;
    });
    return result;
  }
};

using RegularDB = leaves::_DB<_InspectorStore>;
using ReplicationDB = leaves::_ReplicationDB<_InspectorStore>;

template <typename Database>
val statistics(Database& db) {
  typename Database::Statistics stat;
  if (db.txn()->root) {
    db.statistics(stat);
  } else {
    db._garbage_statistics(stat.garbage);
    db.iter_transactions([&](auto txn) {
      const auto size = Traits::PAGE_SIZES[txn->slot_id];
      stat.transaction.add(txn->slot_id, 1, size - sizeof(typename Database::Transaction));
      return false;
    });
  }
  auto count = [](const auto& memory) {
    size_t result = 0;
    for (const auto& slot : memory.slots) result += slot.count;
    return result;
  };
  auto page_bytes = [](const auto& memory) {
    size_t result = 0;
    for (const auto& slot : memory.slots) result += slot.count * slot.page_size;
    return result;
  };
  size_t area_bytes = 0;
  size_t areas = 0;
  auto txn = db.txn();
  auto collect_areas = [&](leaves::offset_t head, leaves::offset_t tail) {
    if (!head || !tail) return;
    std::unordered_set<uint64_t> visited;
    for (auto offset = head; offset;) {
      const uint64_t address = offset;
      if (!visited.insert(address).second) {
        throw leaves::WrongValue("Cyclic database area list");
      }
      leaves::Area header{};
      db._storage.read(address, &header, sizeof(header));
      area_bytes += header.size();
      ++areas;
      if (offset == tail) return;
      offset = header.next;
    }
    throw leaves::WrongValue("Incomplete database area list");
  };
  collect_areas(db._header->area_list_head_single, txn->area_list_tail_single);
  collect_areas(db._header->area_list_head_multi, txn->area_list_tail_multi);
  val result = val::object();
  result.set("items", count(stat.leaf));
  result.set("trieNodes", count(stat.branch));
  result.set("leafNodes", count(stat.leaf));
  result.set("transactions", count(stat.transaction));
  result.set("areaBytes", static_cast<double>(area_bytes));
  result.set("areas", areas);
  result.set("nodePageBytes", static_cast<double>(page_bytes(stat.branch) + page_bytes(stat.leaf)));
  result.set("reusablePageBytes", static_cast<double>(page_bytes(stat.garbage)));
  return result;
}

using DBPointer = std::variant<RegularDB*, ReplicationDB*>;
using CursorPointer = std::variant<RegularDB::cursor_ptr, ReplicationDB::cursor_ptr>;

struct _InspectorCursor {
  std::shared_ptr<_InspectorStore> _store;
  CursorPointer _cursor;
  std::string _find_buffer;

  void first() { std::visit([](auto& c) { c->first(); }, _cursor); }
  void next() { std::visit([](auto& c) { c->next(); }, _cursor); }
  bool is_valid() const {
    return std::visit([](const auto& c) { return c->is_valid(); }, _cursor);
  }
  std::string key() const {
    return std::visit([](const auto& c) {
      const auto key = c->key();
      return std::string(key.data(), key.size());
    }, _cursor);
  }
  val key_bytes() const {
    return std::visit([](const auto& c) {
      const auto key = c->key();
      return val(emscripten::typed_memory_view(key.size(),
          reinterpret_cast<const uint8_t*>(key.data()))).template call<val>("slice");
    }, _cursor);
  }
  void find(const std::string& key) {
    _find_buffer = key;
    std::visit([&](auto& c) {
      c->find(leaves::Slice(_find_buffer.data(), _find_buffer.size()));
    }, _cursor);
  }
  void seek_prefix(const std::string& key) {
    find(key);
    std::visit([](auto& c) {
      if (!c->is_valid() && c->stack.size && c->rest_key.empty()) {
        auto& current = c->stack.back();
        current.resize_key(current.keypos);
        current.first();
      }
    }, _cursor);
  }
  val value_preview(size_t limit) const {
    return std::visit([&](const auto& c) {
      const auto value = c->value();
      val result = val::object();
      result.set("size", value.size());
      result.set("bytes", val(emscripten::typed_memory_view(std::min(value.size(), limit),
          reinterpret_cast<const uint8_t*>(value.data()))).template call<val>("slice"));
      return result;
    }, _cursor);
  }
};

struct _InspectorDB {
  std::shared_ptr<_InspectorStore> _store;
  DBPointer _db;

  _InspectorCursor create_cursor() {
    return std::visit([&](auto* db) {
      return _InspectorCursor{_store, db->create_cursor(), {}};
    }, _db);
  }
  val get_statistics() {
    return std::visit([](auto* db) { return statistics(*db); }, _db);
  }
};

struct _InspectorHandle {
  std::shared_ptr<_InspectorStore> _store;

  static _InspectorHandle create(const std::string& name, size_t capacity) {
    return {std::make_shared<_InspectorStore>(name, capacity)};
  }
  _InspectorDB open(const std::string& name) {
    if (!_store) throw leaves::LeavesException("InspectorStore is closed");
    const auto type = _store->_type(name);
    if (type == RegularDB::DB_TYPE_ID) return {_store, _store->_open<RegularDB>(name)};
    if (type == ReplicationDB::DB_TYPE_ID) return {_store, _store->_open<ReplicationDB>(name, false)};
    throw leaves::TypeMismatch("Unsupported database type in inspector");
  }
  val list_db_info() {
    if (!_store) throw leaves::LeavesException("InspectorStore is closed");
    return _store->list_db_info();
  }
  void close() { _store.reset(); }
};

}

EMSCRIPTEN_BINDINGS(browserstore_inspector) {
  emscripten::class_<_InspectorHandle>("InspectorStore")
      .class_function("create", &_InspectorHandle::create INSPECTOR_ASYNC)
      .function("open", &_InspectorHandle::open INSPECTOR_ASYNC)
      .function("listDbInfo", &_InspectorHandle::list_db_info INSPECTOR_ASYNC)
      .function("close", &_InspectorHandle::close);
  emscripten::class_<_InspectorDB>("InspectorDB")
      .function("createCursor", &_InspectorDB::create_cursor)
      .function("statistics", &_InspectorDB::get_statistics INSPECTOR_ASYNC);
  emscripten::class_<_InspectorCursor>("InspectorCursor")
      .function("first", &_InspectorCursor::first INSPECTOR_ASYNC)
      .function("next", &_InspectorCursor::next INSPECTOR_ASYNC)
      .function("find", &_InspectorCursor::find INSPECTOR_ASYNC)
      .function("findPrefix", &_InspectorCursor::seek_prefix INSPECTOR_ASYNC)
      .function("isValid", &_InspectorCursor::is_valid)
      .function("key", &_InspectorCursor::key)
      .function("keyBytes", &_InspectorCursor::key_bytes)
      .function("getValuePreview", &_InspectorCursor::value_preview INSPECTOR_ASYNC);
}
