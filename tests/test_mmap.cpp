#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MODULE DBMMapTest

#include <boost/test/included/unit_test.hpp>
#include <atomic>
#include <vector>
#include <cstring>
#include <string>

#ifndef TESTING
#error "TESTING must be defined"
#endif

#include "leaves/intern/storage/_mmap.hpp"
#include "leaves/intern/replication/_replication_db.hpp"
#include "leaves/mmap.hpp"

using namespace leaves;

typedef _MemoryMapFile<_MemoryMapTraits> DBMMap;
constexpr uint64_t TEST_MAP_SIZE = 100 * M;

struct DirPreparation {
  DirPreparation() {
    static std::atomic_uint64_t counter{0};
    tempDir = std::filesystem::temp_directory_path() /
              ("test_db_" +
               std::to_string(counter.fetch_add(1, std::memory_order_relaxed)));
    std::error_code ec;
    ::std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir);
    std::filesystem::path dbFilePath = tempDir / "test.lvs";
  }

  ~DirPreparation() {
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
  }

  std::filesystem::path tempDir;
};

static std::string narrow_path(const std::filesystem::path& path) {
  return path.string();
}

void wrong_signature(const std::filesystem::path& path) {
  auto path_str = narrow_path(path);
  DBMMap db(path_str.c_str());
}
BOOST_AUTO_TEST_CASE(test_init) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "test.lvs";
  uint32_t created_pivot = 0;

  {
    // Create a DBMMap instance and initialize it
    DBMMap db(narrow_path(dbFilePath).c_str());

    // Check if the database file is created
    BOOST_REQUIRE(std::filesystem::exists(dbFilePath));

    // Check if the active head is not null after initialization
    BOOST_REQUIRE(db._memory != nullptr);
    BOOST_REQUIRE_EQUAL(db._memory->file_size, DBMMap::AREA_SIZE);
    BOOST_REQUIRE_EQUAL(db._memory->db_version, 0);
    BOOST_REQUIRE_EQUAL(db._memory->signature, MMAP_SIGNATURE);
    BOOST_REQUIRE_NE(db._memory->copy_write_pivot_bytes, 0U);
    created_pivot = db._memory->copy_write_pivot_bytes;
  }

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    BOOST_REQUIRE_EQUAL(db._memory->copy_write_pivot_bytes, created_pivot);
  }

  // Change the first byte of the file to 0
  std::fstream file(dbFilePath,
                    std::ios::in | std::ios::out | std::ios::binary);
  if (file.is_open()) {
    file.seekp(0);
    file.put(0);
    file.close();
  }

  BOOST_CHECK_THROW(wrong_signature(dbFilePath), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(test_large_file_growth_uses_bounded_area_chunks) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "test.lvs";
  constexpr uint64_t MAP_SIZE = 32 * G;
  static_assert((uint64_t(1) << 32) % DBMMap::AREA_SIZE == 0);
  constexpr uint64_t MAX_AREA_SIZE =
      (uint64_t(1) << 32) - DBMMap::AREA_SIZE;
  DBMMap db(narrow_path(dbFilePath).c_str(), MAP_SIZE, 0, 1);

  BOOST_CHECK_THROW(db.resize_file(MAX_AREA_SIZE + DBMMap::AREA_SIZE),
                    LeavesException);

  constexpr uint64_t initial_file_size = 20 * G;
  db._memory->file_size = initial_file_size;
  auto allocated = db.resize_file(DBMMap::AREA_SIZE);

  BOOST_CHECK_EQUAL(allocated->size(), DBMMap::AREA_SIZE);
  BOOST_CHECK_EQUAL(db._memory->file_size,
                    initial_file_size + MAX_AREA_SIZE);
  BOOST_CHECK_EQUAL(std::filesystem::file_size(dbFilePath),
                    db._memory->file_size);

  offset_t remainder_offset = db._memory->area_pool.multi_areas.get_head();
  BOOST_REQUIRE(remainder_offset);
  auto* remainder =
      reinterpret_cast<Area*>(static_cast<char*>(db.resolve(&remainder_offset)));
  BOOST_CHECK_EQUAL(remainder->size(), MAX_AREA_SIZE - DBMMap::AREA_SIZE);
}

BOOST_AUTO_TEST_CASE(test_copy_write_pivot_path) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "copy_pivot.lvs";

  DBMMap db(narrow_path(dbFilePath).c_str());
  db._memory->copy_write_pivot_bytes = 64;

  char* mmap_dest = (char*)db._memory + 512 * K;
  std::vector<char> large(1024, 'L');
  std::vector<char> small_bytes(32, 'S');

  uint64_t before = db._copy_write_path_hits.load(std::memory_order_relaxed);

  bool wrote = db.copy(mmap_dest, large.data(), large.size());
  BOOST_CHECK(wrote);
  BOOST_REQUIRE_EQUAL(std::memcmp(mmap_dest, large.data(), large.size()), 0);
  BOOST_CHECK_EQUAL(
      db._copy_write_path_hits.load(std::memory_order_relaxed), before + 1);

  wrote = db.copy(mmap_dest + 4096, small_bytes.data(), small_bytes.size());
  BOOST_CHECK(!wrote);
  BOOST_CHECK_EQUAL(
      db._copy_write_path_hits.load(std::memory_order_relaxed), before + 1);

  db._memory->copy_write_pivot_bytes = 0;
  std::vector<char> heap_dest(large.size(), 0);
  wrote = db.copy(heap_dest.data(), large.data(), large.size());
  BOOST_CHECK(!wrote);
  BOOST_REQUIRE_EQUAL(std::memcmp(heap_dest.data(), large.data(), large.size()),
                      0);
  BOOST_CHECK_EQUAL(
      db._copy_write_path_hits.load(std::memory_order_relaxed), before + 1);

  wrote = db.copy(mmap_dest, large.data(), 0);
  BOOST_CHECK(!wrote);
}

BOOST_AUTO_TEST_CASE(test_commit_sync_triggers_fd_sync_after_direct_copy_write) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "copy_sync_commit.lvs";

  DBMMap db(narrow_path(dbFilePath).c_str());
  db._memory->copy_write_pivot_bytes = 64;

  uint64_t before_copy = db._copy_write_path_hits.load(std::memory_order_relaxed);
  uint64_t before_sync = db._copy_write_sync_hits.load(std::memory_order_relaxed);

  auto* d = db.open("syncfd");
  auto cursor = d->create_cursor();
  cursor->find("k");
  cursor->value(std::string(512, 'z'));
  BOOST_CHECK(cursor->commit(true));

  BOOST_CHECK_GT(db._copy_write_path_hits.load(std::memory_order_relaxed),
                 before_copy);
  BOOST_CHECK_EQUAL(db._copy_write_sync_hits.load(std::memory_order_relaxed),
                    before_sync + 1);
}

BOOST_AUTO_TEST_CASE(test_constructor_copy_write_threshold) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "copy_write_threshold.lvs";

  DBMMap db(narrow_path(dbFilePath).c_str(), TEST_MAP_SIZE, SIZE_MAX, 12345);
  BOOST_CHECK_EQUAL(db._memory->copy_write_pivot_bytes, 12345U);

  DBMMap db_reopen(narrow_path(dbFilePath).c_str(), TEST_MAP_SIZE, SIZE_MAX, 23456);
  BOOST_CHECK_EQUAL(db_reopen._memory->copy_write_pivot_bytes, 23456U);
}

BOOST_AUTO_TEST_CASE(test_mmap_tool_calibration_function) {
  DirPreparation prep;
  std::filesystem::path calibration_file = prep.tempDir / "tool-calibration.tmp";

  auto pivot = MapStorage::calibrate_copy_write_pivot(narrow_path(calibration_file).c_str());
  BOOST_CHECK_GT(pivot, 0U);
  BOOST_CHECK(!std::filesystem::exists(calibration_file));
}

BOOST_AUTO_TEST_CASE(test_double_open) {
  DirPreparation prep;
  // Create a temporary file path
  std::filesystem::path dbFilePath = prep.tempDir / "test.lvs";
  DBMMap db1(narrow_path(dbFilePath).c_str());
  DBMMap db2(narrow_path(dbFilePath).c_str());

  BOOST_CHECK_EQUAL(db1._memory->db_version, 0);
  BOOST_CHECK_EQUAL(db2._memory->db_version, 0);

  db1._memory->db_version = 1;
  BOOST_CHECK_EQUAL(db2._memory->db_version, 1);
}

using PageHeader = DBMMap::Traits::PageHeader;
using page_ptr = DBMMap::page_ptr;

BOOST_AUTO_TEST_CASE(test_sanitize) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "test.lvs";
  uint64_t logical_size = 0;

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    logical_size = db._memory->file_size;
    if constexpr (DBMMap::MAX_PROCESSES > 1) {
      db._memory->processes[2] = 0xFFFFFFFF;
      auto first = db.sanitize_processes();
      BOOST_CHECK(!first);
    }
  }

  std::filesystem::resize_file(dbFilePath, logical_size + 20);

  DBMMap db(narrow_path(dbFilePath).c_str());
  db.sanitize();
  BOOST_CHECK_GE(std::filesystem::file_size(dbFilePath), db._memory->file_size);
}

BOOST_AUTO_TEST_CASE(test_sanitize_dead_process_recovers_areas) {
  if constexpr (DBMMap::MAX_PROCESSES <= 1) return;

  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "dead-process.lvs";
  offset_t lost_area;

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    auto area = db.alloc_single_area();
    BOOST_REQUIRE(area);
    lost_area = db.resolve(area);
    db._memory->processes[DBMMap::MAX_PROCESSES - 1] = 0x40000000;
    db._memory->clean_close = 1;
  }

  DBMMap db(narrow_path(dbFilePath).c_str());
  bool recovered = false;
  auto find_recovered = [&](offset_t current) {
    while (current) {
      auto* area =
          reinterpret_cast<Area*>((char*)db._memory + uint64_t(current));
      if (uint64_t(current) <= uint64_t(lost_area) &&
          uint64_t(lost_area) < uint64_t(current) + area->size()) {
        recovered = true;
        return;
      }
      current = area->next;
    }
  };
  find_recovered(db._memory->area_pool.single_areas.get_head());
  find_recovered(db._memory->area_pool.multi_areas.get_head());
  BOOST_CHECK(recovered);
}

BOOST_AUTO_TEST_CASE(test_exceptions) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "test.lvs";
  DBMMap db(narrow_path(dbFilePath).c_str());
  try {
    db.remove("test");
    BOOST_FAIL("Expected WrongValue exception not thrown");
  } catch (const WrongValue& e) {
    BOOST_CHECK_EQUAL(std::string(e.what()), "database does not exist.");
  }
  catch(...) {
    BOOST_FAIL("Expected NoProcess exception not thrown");
  }

  for(int i = 0; i < db.MAX_PROCESSES; i++) {
    if (!db._memory->processes[i])
      db._memory->processes[i] = db._pid;
  }
  
  try {
    db.sanitize();
    BOOST_FAIL("Expected NoProcess exception not thrown");
  } catch (const NoProcess&) {
    // this is right
  }
  catch(...) {
    BOOST_FAIL("Expected NoProcess exception not thrown");
  }

  // Test max_processes mismatch detection
  db._memory->max_processes = db.MAX_PROCESSES + 1;
  try {
    DBMMap db2(narrow_path(dbFilePath).c_str());
    BOOST_FAIL("Expected WrongValue exception not thrown");
  } catch (const WrongValue& e) {
    BOOST_CHECK_EQUAL(std::string(e.what()), "max_processes does not match.");
  }
  db._memory->max_processes = db.MAX_PROCESSES;  // restore
}

// ── Overflow page tests for _MemoryMapFile coverage ─────────────────────
// The first directory page holds ~109 DB entries; creating more forces
// _alloc_overflow_slot, _for_each_db_entry overflow iteration, and
// remove with overflow page traversal.

BOOST_AUTO_TEST_CASE(test_mmap_overflow_page_creation) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "overflow.lvs";

  const int NUM_DBS = 120;  // > 109 first-page capacity

  {
    DBMMap db(narrow_path(dbFilePath).c_str());

    for (int i = 0; i < NUM_DBS; i++) {
      char name[22];
      snprintf(name, sizeof(name), "db_%04d", i);
      auto* d = db.open(name);
      auto cursor = d->create_cursor();
      cursor->find("key");
      cursor->value(std::string("val_") + name);
      cursor->commit();
    }

    // Verify list_dbs returns all (exercises _for_each_db_entry overflow)
    std::vector<std::string> names;
    db.list_dbs(names);
    BOOST_CHECK_EQUAL(names.size(), NUM_DBS);
  }

  // Reopen from disk — exercises _alloc_overflow_slot scan of existing pages
  {
    DBMMap db(narrow_path(dbFilePath).c_str());

    // Open a DB from the first page
    auto* d0 = db.open("db_0000");
    auto c0 = d0->create_cursor();
    c0->find("key");
    BOOST_REQUIRE(c0->is_valid());
    BOOST_CHECK_EQUAL(c0->value(), Slice("val_db_0000"));

    // Open a DB from the overflow page
    auto* d_over = db.open("db_0115");
    auto c_over = d_over->create_cursor();
    c_over->find("key");
    BOOST_REQUIRE(c_over->is_valid());
    BOOST_CHECK_EQUAL(c_over->value(), Slice("val_db_0115"));

    std::vector<std::string> names;
    db.list_dbs(names);
    BOOST_CHECK_EQUAL(names.size(), NUM_DBS);
  }
}

BOOST_AUTO_TEST_CASE(test_mmap_overflow_page_remove) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "overflow_rm.lvs";

  const int NUM_DBS = 115;

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    for (int i = 0; i < NUM_DBS; i++) {
      char name[22];
      snprintf(name, sizeof(name), "db_%04d", i);
      auto* d = db.open(name);
      auto cursor = d->create_cursor();
      cursor->find("k");
      cursor->value("v");
      cursor->commit();
    }
  }

  {
    DBMMap db(narrow_path(dbFilePath).c_str());

    // Remove a DB from the overflow page
    db.remove("db_0112");

    std::vector<std::string> names;
    db.list_dbs(names);
    BOOST_CHECK_EQUAL(names.size(), NUM_DBS - 1);

    // Remove a DB from the first page
    db.remove("db_0000");
    names.clear();
    db.list_dbs(names);
    BOOST_CHECK_EQUAL(names.size(), NUM_DBS - 2);
  }

  // Reopen and verify removals persisted
  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    BOOST_CHECK_THROW(db.remove("db_0000"), WrongValue);
    BOOST_CHECK_THROW(db.remove("db_0112"), WrongValue);

    // A surviving overflow DB should still be accessible
    auto* d = db.open("db_0113");
    auto cursor = d->create_cursor();
    cursor->find("k");
    BOOST_REQUIRE(cursor->is_valid());
    BOOST_CHECK_EQUAL(cursor->value(), Slice("v"));
  }
}

BOOST_AUTO_TEST_CASE(test_mmap_overflow_reuse_free_slot) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "overflow_reuse.lvs";

  const int NUM_DBS = 115;

  DBMMap db(narrow_path(dbFilePath).c_str());
  for (int i = 0; i < NUM_DBS; i++) {
    char name[22];
    snprintf(name, sizeof(name), "db_%04d", i);
    auto* d = db.open(name);
    auto cursor = d->create_cursor();
    cursor->find("k");
    cursor->value("v");
    cursor->commit();
  }

  // Remove a first-page DB (frees slot), then create a new DB reusing it
  db.remove("db_0050");
  {
    auto* d = db.open("db_reuse_slot");
    auto cursor = d->create_cursor();
    cursor->find("hello");
    cursor->value("world");
    cursor->commit();
  }

  // Remove an overflow-page DB and create a new one in that slot
  db.remove("db_0112");
  {
    auto* d = db.open("db_reuse_overflow");
    auto cursor = d->create_cursor();
    cursor->find("hello");
    cursor->value("world2");
    cursor->commit();
  }

  std::vector<std::string> names;
  db.list_dbs(names);
  BOOST_CHECK_EQUAL(names.size(), NUM_DBS);  // same count (removed 2, added 2)
}

BOOST_AUTO_TEST_CASE(test_mmap_remove_returns_areas) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "rm_areas.lvs";

  DBMMap db(narrow_path(dbFilePath).c_str());

  {
    auto* d = db.open("test");
    auto cursor = d->create_cursor();
    for (int i = 0; i < 100; i++) {
      char key[16];
      snprintf(key, sizeof(key), "key_%04d", i);
      cursor->find(key);
      cursor->value(std::string(500, 'x'));
    }
    cursor->commit();
  }

  // Remove the DB — exercises return_areas() + return_single_areas
  db.remove("test");
  BOOST_CHECK_THROW(db.remove("test"), WrongValue);

  // Create a new DB — should succeed, reusing freed areas
  auto* d2 = db.open("test2");
  auto cursor2 = d2->create_cursor();
  cursor2->find("k");
  cursor2->value("v");
  cursor2->commit();
}

BOOST_AUTO_TEST_CASE(test_mmap_type_mismatch) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "type_mm.lvs";

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    auto* d = db.open("test");
    auto cursor = d->create_cursor();
    cursor->find("k");
    cursor->value("v");
    cursor->commit();
  }

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    // Open as _ReplicationDB — should throw TypeMismatch
    BOOST_CHECK_THROW(db.open<_ReplicationDB>("test"), TypeMismatch);
  }
}

BOOST_AUTO_TEST_CASE(test_mmap_remove_type_mismatch) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "rm_type_mm.lvs";

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    auto* d = db.open("test");
    auto cursor = d->create_cursor();
    cursor->find("k");
    cursor->value("v");
    cursor->commit();
  }

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    // Remove with wrong type — should throw TypeMismatch
    BOOST_CHECK_THROW(db.remove<_ReplicationDB>("test"), TypeMismatch);
  }
}

BOOST_AUTO_TEST_CASE(test_mmap_recover_areas) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "recover.lvs";

  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    auto* d = db.open("test");
    auto cursor = d->create_cursor();
    for (int i = 0; i < 50; i++) {
      char key[16];
      snprintf(key, sizeof(key), "key_%04d", i);
      cursor->find(key);
      cursor->value(std::string(200, 'y'));
    }
    cursor->commit();
  }

  // Reopen — sanitize() calls recover_areas() when it detects no live processes
  // In single-process mode, sanitize_processes() always returns true,
  // so recover_areas() is always called on reopen.
  {
    DBMMap db(narrow_path(dbFilePath).c_str());
    auto* d = db.open("test");
    auto cursor = d->create_cursor();
    cursor->find("key_0000");
    BOOST_REQUIRE(cursor->is_valid());
    BOOST_CHECK_EQUAL(cursor->value(), Slice(std::string(200, 'y')));
  }
}

BOOST_AUTO_TEST_CASE(test_mmap_second_overflow_page) {
  DirPreparation prep;
  std::filesystem::path dbFilePath = prep.tempDir / "overflow2.lvs";

  // Need > first_page + first_overflow to trigger second overflow page.
  // first_page ≈ 109, overflow ≈ 146. Use 280 to be safe.
  const int NUM_DBS = 280;

  {
    DBMMap db(narrow_path(dbFilePath).c_str());

    for (int i = 0; i < NUM_DBS; i++) {
      char name[22];
      snprintf(name, sizeof(name), "db_%04d", i);
      auto* d = db.open(name);
      auto cursor = d->create_cursor();
      cursor->find("key");
      cursor->value(std::string("val_") + name);
      cursor->commit();
    }

    std::vector<std::string> names;
    db.list_dbs(names);
    BOOST_CHECK_EQUAL(names.size(), NUM_DBS);
  }

  // Reopen and verify DBs from all three pages
  {
    DBMMap db(narrow_path(dbFilePath).c_str());

    // First page
    auto* d0 = db.open("db_0000");
    auto c0 = d0->create_cursor();
    c0->find("key");
    BOOST_REQUIRE(c0->is_valid());
    BOOST_CHECK_EQUAL(c0->value(), Slice("val_db_0000"));

    // Second overflow page
    auto* d_ov2 = db.open("db_0275");
    auto c_ov2 = d_ov2->create_cursor();
    c_ov2->find("key");
    BOOST_REQUIRE(c_ov2->is_valid());
    BOOST_CHECK_EQUAL(c_ov2->value(), Slice("val_db_0275"));

    std::vector<std::string> names;
    db.list_dbs(names);
    BOOST_CHECK_EQUAL(names.size(), NUM_DBS);
  }
}

BOOST_AUTO_TEST_CASE(test_pool_threads_zero) {
  // Exercises _mmap.hpp L177 — pool_threads=0 auto-detection
  DirPreparation p;
  std::filesystem::path dbFilePath = p.tempDir / "test_pool.lvs";

  // Constructor with pool_threads=0: auto-detect thread count
  DBMMap storage(narrow_path(dbFilePath).c_str(), TEST_MAP_SIZE, 0);
  auto db = storage.open("test");

  // Basic operations should work
  BOOST_REQUIRE(db->start_transaction(0));
  db->alloc_page(80);
  BOOST_CHECK(db->commit(0));
}


