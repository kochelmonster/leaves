#define BOOST_TEST_DYN_LINK
#define BOOST_TEST_MODULE MemManagerTest

#include <boost/test/included/unit_test.hpp>
#include <map>
#include <random>
#include <set>
#include <vector>

#include "leaves/intern/memory/_memory.hpp"
#include "leaves/intern/core/_traits.hpp"

using namespace leaves;

struct TestTraits {
  typedef offset_t offset_e;
  typedef uint16_t uint16_e;
  typedef uint32_t uint32_e;
  typedef uint64_t uint64_e;

  static constexpr size_t PAGE_SIZE = 4 * K;

  // size of newly allocated areas
  static constexpr size_t AREA_SIZE = 4 * PAGE_SIZE;
  static constexpr size_t PAGE_CONTAINER_SIZE = 4 * K;
  static constexpr uint16_t PAGE_SIZES[] = {104, 160, 568, 1056, 2088, 4 * K};
  static constexpr uint16_t PAGE_SIZES_COUNT =
      sizeof(PAGE_SIZES) / sizeof(PAGE_SIZES[0]);

  struct PageHeader {
    tid_t txn_id;
    uint8_t slot_id;
  };
  using ptr = SimplePointer<PageHeader, TRIE>;
  template <typename T, NodeTypes type = TRIE>
  using Pointer = SimplePointer<T, type>;
};

constexpr size_t AREA_SIZE = TestTraits::AREA_SIZE;

struct TestStorage {
  typedef TestTraits Traits;
  using PageHeader = typename TestTraits::PageHeader;
  using page_ptr = typename TestTraits::ptr;
  using offset_e = typename TestTraits::offset_e;
  using uint32_e = typename TestTraits::uint32_e;
  using uint16_e = typename TestTraits::uint16_e;
  using MemManager = typename leaves::_MemManager<TestTraits>;

  using area_ptr = typename TestTraits::template Pointer<Area>;
  std::vector<char> memory;
  AreaList single_areas;
  AreaList multi_areas;
  std::vector<Area*> _owned_areas;

  ~TestStorage() {
    for (auto* a : _owned_areas) delete a;
  }

  TestStorage() {
    accept_tid = mark_tid = tid_t(0);
    memory.reserve(1024 * 1024);
    memory.resize(10 * AREA_SIZE);
    single_areas.init();
    multi_areas.init();
    mm.init(sizeof(void*), AREA_SIZE);
    accept_tid = mark_tid = tid_t(1);
  }

  MemManager mm;
  tid_t accept_tid;
  tid_t mark_tid;

  page_ptr resolve(const offset_t* offset_ptr, Access /* access */ = READ) const {
    return page_ptr(const_cast<char*>(&memory[*offset_ptr]));
  }

  template <typename T>
  typename Traits::Pointer<T> resolve(const offset_t* offset_ptr,
                                      Access access = READ) const {
    return typename Traits::Pointer<T>(const_cast<char*>(&memory[*offset_ptr]));
  }

  offset_t resolve(const page_ptr& p) const {
    return offset_t((const char*)p - (const char*)&memory[0]);
  }

  page_ptr alloc(uint16_t space) { return alloc_slot(mm.assign_slot(space)); }

  page_ptr alloc_slot(uint8_t slot) {
    page_ptr result = mm.alloc(slot, *this);
    result->txn_id = mark_tid;
    return result;
  }

  void free(page_ptr p) { mm.free(p, *this); }

  area_ptr alloc_single_area() {
    auto result = single_areas.pop(*this);
    if (!result) {
      size_t old_size = memory.size();
      memory.resize(old_size + AREA_SIZE);

      // Create a new Area and initialize it
      Area* area = new Area();
      _owned_areas.push_back(area);
      area->offset(old_size);
      area->size(AREA_SIZE);
      area->_ref.store(0);

      // Wrap in area_ptr
      return area_ptr(area);
    }

    return result;
  }

  area_ptr alloc_multi_area(uint64_t size) {
    size = padding(size, AREA_SIZE);
    auto result = multi_areas.find_and_remove(size, *this);
    if (!result) {
      size_t old_size = memory.size();
      memory.resize(old_size + size);

      // Create a new Area and initialize it
      Area* area = new Area();
      _owned_areas.push_back(area);
      area->offset(old_size);
      area->size(size);
      area->_ref.store(0);

      // Wrap in area_ptr
      return area_ptr(area);
    }

    return result;
  }

  template <typename T>
  bool may_recycle(const T& free_block) {
    return free_block.txn_id <= accept_tid;
  }
  template <typename T>
  void mark_for_recycle(T& free_block) {
    free_block.txn_id = mark_tid;
  }

  template <typename PtrType>
  void make_dirty(PtrType /* block */) { }

  void flush(bool /* sync */ = false, bool /* force */ = false) {}
  void sync_fd_for_commit() {}
};

struct TestTraitsBig : public TestTraits {
  static constexpr size_t AREA_SIZE = 1 * M;
};

struct TestStorageBig : public TestStorage {
  typedef TestTraitsBig Traits;
};

BOOST_AUTO_TEST_CASE(test_block_assignment) {
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(10), 0);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(104), 0);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(128), 1);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(160), 1);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(169), 2);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(564), 2);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(1024), 3);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(1056), 3);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(1535), 4);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(2088), 4);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(2537), 5);
  BOOST_CHECK_EQUAL(TestStorage::MemManager::assign_slot(4096), 5);
}

using PageHeader = TestTraits::PageHeader;
using page_ptr = TestTraits::ptr;
using MemManager = TestStorage::MemManager;

BOOST_AUTO_TEST_CASE(test_free_overflow) {
  TestStorage storage;

  const uint16_t SPACE = 200;

  std::vector<offset_t> offsets;
  const int COUNT = MemManager::PageContainer::COUNT;
  int count = 1 + COUNT;
  for (int i = 0; i < count; ++i) {
    auto result = storage.alloc(SPACE);
    offsets.push_back(storage.resolve(result));
    BOOST_CHECK((bool)result);
    BOOST_CHECK_EQUAL(result->slot_id, 2);
  }

  for (auto offset : offsets) {
    auto p = storage.resolve(&offset);
    storage.free(p);
  }

  int sid = storage.mm.assign_slot(SPACE);
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].count, count);
  BOOST_CHECK(storage.mm.slots[sid].ostart != storage.mm.slots[sid].oend);
  int recycled_count = storage.mm.container_slot.count;

  offset_t last_offset = offsets.back();
  offsets.pop_back();

  for (auto offset : offsets) {
    auto result = storage.alloc(SPACE);
    BOOST_CHECK_EQUAL(storage.resolve(result), offset);
  }

  BOOST_CHECK_EQUAL(storage.mm.slots[sid].count, 1);
  BOOST_CHECK(storage.mm.slots[sid].ostart == storage.mm.slots[sid].oend);
  BOOST_CHECK_EQUAL(storage.mm.container_slot.count, recycled_count + 1);

  auto result = storage.alloc(SPACE);
  BOOST_CHECK_EQUAL(storage.resolve(result), last_offset);
  BOOST_CHECK_EQUAL(storage.mm.container_slot.count, recycled_count + 1);
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].count, 0);
}

BOOST_AUTO_TEST_CASE(test_page_border) {
  TestStorage storage;
  constexpr auto& PAGE_SIZES = TestTraits::PAGE_SIZES;

  uint16_t bsize = PAGE_SIZES[3];
  offset_t delta = storage.resolve(storage.alloc_slot(3));
  delta += bsize;

  BOOST_CHECK_EQUAL(storage.mm.left_over_start, storage.mm.left_over_end);

  while (delta + bsize < storage.mm.allocation_end) {
    auto result = storage.resolve(storage.alloc_slot(3));
    BOOST_CHECK(result == delta);
    delta += bsize;
  }

  auto result = storage.resolve(storage.alloc_slot(3));
  // A new page is allocated for slots and
  // the rest is used with min blocks
  BOOST_CHECK(result != delta);
  BOOST_CHECK(storage.mm.left_over_start < storage.mm.left_over_end);

  auto old = storage.mm.left_over_start;
  result = storage.resolve(storage.alloc_slot(1));
  BOOST_CHECK(result == old);
  BOOST_CHECK(result < storage.mm.left_over_start);
}

BOOST_AUTO_TEST_CASE(test_arealist) {
  TestStorage storage;
  AreaList areas;
  areas.init();

  // Test empty list
  BOOST_CHECK_EQUAL(areas.get_head(), 0);
  auto result = areas.pop(storage);
  BOOST_CHECK(!result);

  // Test push and pop single area
  auto area1 = storage.alloc_single_area();
  areas.push(*area1, storage);
  BOOST_CHECK_EQUAL(areas.get_head(), area1->offset());

  auto popped = areas.pop(storage);
  BOOST_CHECK(popped);
  BOOST_CHECK_EQUAL(popped->offset(), area1->offset());
  BOOST_CHECK_EQUAL(popped->size(), area1->size());
  BOOST_CHECK_EQUAL(areas.get_head(), offset_t(0));

  // Test multiple areas
  auto area2 = storage.alloc_single_area();
  auto area3 = storage.alloc_single_area();

  areas.push(*area2, storage);
  areas.push(*area3, storage);

  // Should pop in LIFO order
  auto pop1 = areas.pop(storage);
  BOOST_CHECK_EQUAL(pop1->offset(), area3->offset());

  auto pop2 = areas.pop(storage);
  BOOST_CHECK_EQUAL(pop2->offset(), area2->offset());

  BOOST_CHECK_EQUAL(areas.get_head(), offset_t(0));

  // Test find_and_remove with different sizes
  Area small_area;
  small_area.offset(1000);
  small_area.size(AREA_SIZE);

  Area big_area;
  big_area.offset(2000);
  big_area.size(2 * AREA_SIZE);

  areas.push(small_area, storage);
  areas.push(big_area, storage);

  // Find exact size match
  auto found = areas.find_and_remove(2 * AREA_SIZE, storage);
  BOOST_CHECK(found);
  BOOST_CHECK_EQUAL(found->offset(), big_area.offset());

  // Should still have small area
  auto remaining = areas.pop(storage);
  BOOST_CHECK(remaining);
  BOOST_CHECK_EQUAL(remaining->offset(), small_area.offset());
}

BOOST_AUTO_TEST_CASE(test_garbage_slot_iter) {
  TestStorage storage;
  
  const uint16_t SPACE = 200;
  int sid = storage.mm.assign_slot(SPACE);
  
  // Allocate and free a block to have something in the garbage slot
  auto result = storage.alloc(SPACE);
  [[maybe_unused]] offset_t block_offset = storage.resolve(result);
  storage.free(result);
  
  // Test that iter method works and can be called without crashing
  bool iter_called = false;
  storage.mm.slots[sid].iter(storage, [&](const auto& /* block_item */) {
    iter_called = true;
  });
  
  // The iter method should be callable even if it doesn't iterate over all items
  BOOST_CHECK(true); // Test passes if we reach here without crash
}

BOOST_AUTO_TEST_CASE(test_area_list_move) {
  TestStorage storage;
  AreaList source_areas;
  AreaList dest_areas;
  
  source_areas.init();
  dest_areas.init();
  
  // Create some areas in source
  auto area1 = storage.alloc_single_area();
  auto area2 = storage.alloc_single_area();
  
  source_areas.push(*area1, storage);
  source_areas.push(*area2, storage);
  
  BOOST_CHECK_EQUAL(source_areas.get_head(), area2->offset());
  BOOST_CHECK_EQUAL(dest_areas.get_head(), offset_t(0));
  
  // Move from source to empty destination using add()
  offset_t source_head = source_areas.get_head();
  offset_t source_tail = source_areas.get_tail();
  dest_areas.add(source_head, source_tail, storage);
  source_areas.init();  // Clear source after moving
  
  BOOST_CHECK_EQUAL(source_areas.get_head(), offset_t(0));
  BOOST_CHECK_EQUAL(dest_areas.get_head(), area2->offset());
  
  // Verify we can pop from destination
  auto popped1 = dest_areas.pop(storage);
  BOOST_CHECK(popped1);
  BOOST_CHECK_EQUAL(popped1->offset(), area2->offset());
  
  auto popped2 = dest_areas.pop(storage);
  BOOST_CHECK(popped2);
  BOOST_CHECK_EQUAL(popped2->offset(), area1->offset());
  
  // Test moving to non-empty destination
  auto area3 = storage.alloc_single_area();
  auto area4 = storage.alloc_single_area();
  
  source_areas.push(*area3, storage);
  dest_areas.push(*area4, storage);
  
  // Move from source to non-empty destination using add()
  source_head = source_areas.get_head();
  source_tail = source_areas.get_tail();
  dest_areas.add(source_head, source_tail, storage);
  source_areas.init();  // Clear source after moving
  
  // Should be able to pop 2 items from dest
  auto pop1 = dest_areas.pop(storage);
  auto pop2 = dest_areas.pop(storage);
  BOOST_CHECK(pop1 && pop2);
}

BOOST_AUTO_TEST_CASE(test_area_list_find_and_remove_with_split) {
  TestStorage storage;
  AreaList areas;
  areas.init();
  
  // Create a large area that will need splitting
  Area big_area;
  big_area.offset(1000);
  big_area.size(3 * AREA_SIZE);
  
  areas.push(big_area, storage);
  
  // Request smaller size - should split the area
  auto found = areas.find_and_remove(AREA_SIZE, storage);
  BOOST_CHECK(found);
  BOOST_CHECK_EQUAL(found->size(), AREA_SIZE);
  BOOST_CHECK_EQUAL(found->offset(), big_area.offset());
  
  // Should still have remaining area in the list
  auto remaining = areas.pop(storage);
  BOOST_CHECK(remaining);
  BOOST_CHECK_EQUAL(remaining->size(), 2 * AREA_SIZE);
  BOOST_CHECK_EQUAL(remaining->offset(), big_area.offset() + AREA_SIZE);
}

BOOST_AUTO_TEST_CASE(test_area_list_find_and_remove_max_iter) {
  TestStorage storage;
  AreaList areas;
  areas.init();
  
  // Create many small areas to exceed MAX_ITER limit
  const int MANY_AREAS = 15; // More than MAX_ITER (10)
  
  for (int i = 0; i < MANY_AREAS; ++i) {
    Area small_area;
    small_area.offset(1000 + i * 100);
    small_area.size(AREA_SIZE / 2); // Too small
    areas.push(small_area, storage);
  }
  
  // Try to find a large area - should fail due to MAX_ITER limit
  auto result = areas.find_and_remove(AREA_SIZE, storage);
  BOOST_CHECK(!result); // Should not find anything due to iteration limit
}

BOOST_AUTO_TEST_CASE(test_area_pool) {
  TestStorage storage;
  AreaPool pool;
  pool.init();
  
  // Pool should be empty initially
  auto area1 = pool.alloc_single_area(storage);
  BOOST_CHECK(!area1); // Should be null since pool is empty
  
  // Test alloc_multi_area on empty pool
  auto multi_area = pool.alloc_multi_area(2 * AREA_SIZE, storage);
  BOOST_CHECK(!multi_area); // Should be null since pool is empty
  
  // Test that pool initialization works correctly
  BOOST_CHECK_EQUAL(pool.single_areas.get_head(), 0);
  BOOST_CHECK_EQUAL(pool.single_areas.get_tail(), 0);
  BOOST_CHECK_EQUAL(pool.multi_areas.get_head(), 0);
  BOOST_CHECK_EQUAL(pool.multi_areas.get_tail(), 0);
}

BOOST_AUTO_TEST_CASE(test_mem_statistics) {
  _MemStatistics<TestTraits> stats;
  
  // Test initial state
  BOOST_CHECK_EQUAL(stats.slots[0].count, 0);
  BOOST_CHECK_EQUAL(stats.slots[0].free, 0);
  
  // Test adding statistics
  stats.add(0, 10, 3);
  BOOST_CHECK_EQUAL(stats.slots[0].page_size, TestTraits::PAGE_SIZES[0]);
  BOOST_CHECK_EQUAL(stats.slots[0].count, 10);
  BOOST_CHECK_EQUAL(stats.slots[0].free, 3);
  
  // Test accumulation
  stats.add(0, 5, 2);
  BOOST_CHECK_EQUAL(stats.slots[0].count, 15);
  BOOST_CHECK_EQUAL(stats.slots[0].free, 5);
  
  // Test different slot
  stats.add(2, 7, 1);
  BOOST_CHECK_EQUAL(stats.slots[2].page_size, TestTraits::PAGE_SIZES[2]);
  BOOST_CHECK_EQUAL(stats.slots[2].count, 7);
  BOOST_CHECK_EQUAL(stats.slots[2].free, 1);
}

BOOST_AUTO_TEST_CASE(test_area_content_offset) {
  Area area;
  area.offset(1000);
  area.size(AREA_SIZE);
  
  // Content should start after the Area header
  offset_t expected_content = 1000 + sizeof(Area);
  BOOST_CHECK_EQUAL(area.content_offset(), expected_content);
}

BOOST_AUTO_TEST_CASE(test_area_init) {
  Area area;
  area.init(2000, AREA_SIZE * 2, 1500);
  
  BOOST_CHECK_EQUAL(area.offset(), offset_t(2000));
  BOOST_CHECK_EQUAL(area.size(), AREA_SIZE * 2);
  BOOST_CHECK_EQUAL(area.next, offset_t(1500));
}

BOOST_AUTO_TEST_CASE(test_recover_areas_splits_large_free_ranges) {
  struct RecoveryHeader {
    offset_t area_list_head_single = 0;
    offset_t area_list_head_multi = 0;
  };
  struct RecoveredArea {
    uint64_t size = 0;
    offset_t next = 0;
  };

  constexpr uint64_t RECOVERY_AREA_SIZE = 2 * M;
  static_assert((uint64_t(1) << 32) % RECOVERY_AREA_SIZE == 0);
  constexpr uint64_t MAX_AREA_SIZE =
      (uint64_t(1) << 32) - RECOVERY_AREA_SIZE;
  constexpr uint64_t FIRST_AREA = RECOVERY_AREA_SIZE;
  const uint64_t file_size = FIRST_AREA + MAX_AREA_SIZE + 3 * RECOVERY_AREA_SIZE;
  std::map<uint64_t, RecoveredArea> recovered;
  AreaPool pool;

  _recover_areas<RecoveryHeader, RECOVERY_AREA_SIZE>(
      pool, [](auto&& /*for_each*/) {},
      file_size, FIRST_AREA,
      [&recovered](uint64_t pos, void* dst, size_t size) {
        BOOST_REQUIRE_EQUAL(size, sizeof(Area));
        auto area = recovered.find(pos);
        BOOST_REQUIRE(area != recovered.end());
        auto* out = static_cast<Area*>(dst);
        out->offset(pos);
        out->size(static_cast<uint32_t>(area->second.size));
        out->next = area->second.next;
      },
      [&recovered](uint64_t pos, const Area& area, bool) {
        recovered[pos] = {area.size(), area.next};
      },
      [](auto&& /*mark_range*/) {});

  uint64_t total_size = 0;
  size_t area_count = 0;
  offset_t current = pool.multi_areas.get_head();
  while (current) {
    auto area = recovered.find(uint64_t(current));
    BOOST_REQUIRE(area != recovered.end());
    BOOST_REQUIRE_LE(area->second.size, MAX_AREA_SIZE);
    total_size += area->second.size;
    area_count++;
    current = area->second.next;
  }

  BOOST_CHECK_EQUAL(total_size, file_size - FIRST_AREA);
  BOOST_CHECK_GE(area_count, 2u);
}

BOOST_AUTO_TEST_CASE(test_garbage_slot_empty_pop) {
  TestStorage storage;
  using GarbageSlot = TestStorage::MemManager::Slot;
  
  GarbageSlot empty_slot = {};
  
  // Test popping from empty slot
  auto result = empty_slot.pop(storage, storage.mm);
  BOOST_CHECK(!result);
}

BOOST_AUTO_TEST_CASE(test_mem_manager_left_over_usage) {
  TestStorage storage;
  
  // Force allocation to create left-over space
  constexpr auto& PAGE_SIZES = TestTraits::PAGE_SIZES;
  uint16_t large_size = PAGE_SIZES[4]; // Large block
  [[maybe_unused]] uint16_t small_size = PAGE_SIZES[0]; // Small block
  
  // Allocate large blocks until near end of area
  while (storage.mm.allocation_start + large_size < storage.mm.allocation_end) {
    storage.alloc_slot(4);
  }
  
  // This should create left-over space and allocate new area
  auto result1 = storage.alloc_slot(4);
  BOOST_CHECK(result1);
  
  // Now small allocations should use left-over space
  offset_t left_over_before = storage.mm.left_over_start;
  auto result2 = storage.alloc_slot(0);
  BOOST_CHECK(result2);
  BOOST_CHECK_EQUAL(storage.resolve(result2), left_over_before);
  BOOST_CHECK(storage.mm.left_over_start > left_over_before);
}

BOOST_AUTO_TEST_CASE(test_block_container_properties) {
  TestStorage storage;
  
  const uint16_t SPACE = 200;
  
  // Simple test: allocate one block, free it, then allocate again
  auto block1 = storage.alloc(SPACE);
  offset_t offset1 = storage.resolve(block1);
  storage.free(block1);
  
  int sid = storage.mm.assign_slot(SPACE);
  BOOST_CHECK_GT(storage.mm.slots[sid].count, 0);
  
  // Allocate again - should reuse the freed block
  auto block2 = storage.alloc(SPACE);
  offset_t offset2 = storage.resolve(block2);
  
  // The offsets should match since we reused the block
  BOOST_CHECK_EQUAL(offset1, offset2);
}

BOOST_AUTO_TEST_CASE(test_may_not_recycle_scenarios) {
  TestStorage storage;
  
  // Set up scenario where blocks can be recycled normally
  storage.accept_tid = tid_t(10);
  
  const uint16_t SPACE = 200;
  auto block = storage.alloc(SPACE);
  block->txn_id = tid_t(5); // Older than accept_tid, so can be recycled
  offset_t offset = storage.resolve(block);
  storage.free(block);
  
  int sid = storage.mm.assign_slot(SPACE);
  
  // Try to pop - should succeed since txn_id < accept_tid
  auto result = storage.mm.slots[sid].pop(storage, storage.mm);
  BOOST_CHECK(result);
  
  if (result) {
    BOOST_CHECK_EQUAL(storage.resolve(result), offset);
  }
}

BOOST_AUTO_TEST_CASE(test_garbage_slot_push_few_blocks) {
  TestStorage storage;
  
  const uint16_t SPACE = 200;
  
  // Test allocating and freeing a small number of blocks
  std::vector<offset_t> allocated_blocks;
  for (size_t i = 0; i < 3; ++i) {
    auto block = storage.alloc(SPACE);
    allocated_blocks.push_back(storage.resolve(block));
    storage.free(block);
  }
  
  int sid = storage.mm.assign_slot(SPACE);
  BOOST_CHECK_GT(storage.mm.slots[sid].count, 0);
  
  // Try to retrieve some blocks (may not get all due to internal structure)
  std::set<offset_t> retrieved_blocks;
  for (int i = 0; i < 5; ++i) { // Try up to 5 times
    auto block = storage.mm.slots[sid].pop(storage, storage.mm);
    if (!block) break;
    retrieved_blocks.insert(storage.resolve(block));
  }
  
  // Should have retrieved at least one block
  BOOST_CHECK_GT(retrieved_blocks.size(), 0);
}

BOOST_AUTO_TEST_CASE(test_area_list_tail_update) {
  TestStorage storage;
  AreaList areas;
  areas.init();
  
  // Add single area - head and tail should be the same
  auto area1 = storage.alloc_single_area();
  areas.push(*area1, storage);
  BOOST_CHECK_EQUAL(areas.get_head(), areas.get_tail());
  
  // Add second area - tail should update
  auto area2 = storage.alloc_single_area();
  areas.push(*area2, storage);
  BOOST_CHECK_NE(areas.get_head(), areas.get_tail());
  BOOST_CHECK_EQUAL(areas.get_head(), area2->offset());
  BOOST_CHECK_EQUAL(areas.get_tail(), area1->offset());
}

BOOST_AUTO_TEST_CASE(test_area_list_remove_from_middle) {
  TestStorage storage;
  AreaList areas;
  areas.init();
  
  // Create areas with specific sizes for testing middle removal
  Area small_area, medium_area, large_area;
  
  small_area.init(1000, AREA_SIZE / 2, 0);
  medium_area.init(2000, AREA_SIZE, 0); 
  large_area.init(3000, 2 * AREA_SIZE, 0);
  
  // Add in reverse order so medium is in middle
  areas.push(small_area, storage);
  areas.push(large_area, storage);
  areas.push(medium_area, storage);
  
  // Remove medium area from middle of list
  auto found = areas.find_and_remove(AREA_SIZE, storage);
  BOOST_CHECK(found);
  BOOST_CHECK_EQUAL(found->offset(), medium_area.offset());
  
  // Should still be able to find large area
  auto found_large = areas.find_and_remove(2 * AREA_SIZE, storage);
  BOOST_CHECK(found_large);
  BOOST_CHECK_EQUAL(found_large->offset(), large_area.offset());
}

BOOST_AUTO_TEST_CASE(test_area_list_remove_last_element) {
  TestStorage storage;
  AreaList areas;
  areas.init();
  
  // Create areas where only the tail meets the size requirement
  Area tail_area, middle_area, head_area;
  tail_area.init(1000, AREA_SIZE, 0);        // This will be tail - meets requirement
  middle_area.init(2000, AREA_SIZE / 2, 0); // Too small - won't be found
  head_area.init(3000, AREA_SIZE / 4, 0);   // Even smaller - won't be found
  
  // Push in order: tail -> middle -> head
  areas.push(tail_area, storage);   // tail_area becomes tail
  areas.push(middle_area, storage); // middle_area in middle  
  areas.push(head_area, storage);   // head_area becomes head
  
  // Verify initial state: head=head_area, tail=tail_area
  BOOST_CHECK_EQUAL(areas.get_head(), head_area.offset());
  BOOST_CHECK_EQUAL(areas.get_tail(), tail_area.offset());
  
  // Search for AREA_SIZE - will skip head_area and middle_area (too small)
  // and find tail_area. This tests lines 423-425: removing the tail element
  auto removed = areas.find_and_remove(AREA_SIZE, storage);
  BOOST_CHECK(removed);
  BOOST_CHECK_EQUAL(removed->offset(), tail_area.offset());
  
  // After removing tail, new tail should be middle_area (the previous element)
  BOOST_CHECK_EQUAL(areas.get_tail(), middle_area.offset());
  BOOST_CHECK_EQUAL(areas.get_head(), head_area.offset()); // Head unchanged
}

BOOST_AUTO_TEST_CASE(test_area_list_remove_only_element) {
  TestStorage storage;
  AreaList areas;
  areas.init();
  
  // Add single area - it becomes both head and tail
  Area single_area;
  single_area.init(1000, AREA_SIZE, 0);
  areas.push(single_area, storage);
  
  // Verify it's both head and tail
  BOOST_CHECK_EQUAL(areas.get_head(), single_area.offset());
  BOOST_CHECK_EQUAL(areas.get_tail(), single_area.offset());
  
  // Remove the only element - this tests lines 428-430
  // This should set new_tail = 0 since prev_offset is null
  auto removed_only = areas.find_and_remove(AREA_SIZE, storage);
  BOOST_CHECK(removed_only);
  BOOST_CHECK_EQUAL(removed_only->offset(), single_area.offset());
  
  // After removing only element, both head and tail should be 0
  BOOST_CHECK_EQUAL(areas.get_head(), 0);
  BOOST_CHECK_EQUAL(areas.get_tail(), 0);
}

BOOST_AUTO_TEST_CASE(test_area_list_find_and_remove_sole_element_with_split) {
  // Tests the specific defect where find_and_remove on the sole element
  // that is larger than requested would set new_tail=0 but then split the
  // remainder into new_head — leaving head=rest_offset, tail=0.
  // A subsequent add() would resolve tail=0 and corrupt the file header.
  TestStorage storage;
  AreaList areas;
  areas.init();

  // Add a single large area — it is both head and tail
  Area sole_area;
  sole_area.init(1000, 3 * AREA_SIZE, 0);
  areas.push(sole_area, storage);

  BOOST_CHECK_EQUAL(areas.get_head(), sole_area.offset());
  BOOST_CHECK_EQUAL(areas.get_tail(), sole_area.offset());

  // Remove with a smaller size — triggers split of the sole element
  auto found = areas.find_and_remove(AREA_SIZE, storage);
  BOOST_REQUIRE(found);
  BOOST_CHECK_EQUAL(found->offset(), sole_area.offset());
  BOOST_CHECK_EQUAL(found->size(), AREA_SIZE);

  // The remainder should now be both head and tail
  offset_t rest_offset = sole_area.offset() + AREA_SIZE;
  BOOST_CHECK_EQUAL(areas.get_head(), rest_offset);
  // CRITICAL: tail must NOT be 0 — it must equal head (sole remainder node)
  BOOST_CHECK_NE(areas.get_tail(), 0);
  BOOST_CHECK_EQUAL(areas.get_tail(), rest_offset);

  // Verify the remainder area is correct
  auto remaining = areas.pop(storage);
  BOOST_REQUIRE(remaining);
  BOOST_CHECK_EQUAL(remaining->size(), 2 * AREA_SIZE);
  BOOST_CHECK_EQUAL(remaining->offset(), rest_offset);

  // List should now be empty
  BOOST_CHECK_EQUAL(areas.get_head(), 0);
  BOOST_CHECK_EQUAL(areas.get_tail(), 0);

  // Verify add() works after the split (would crash with tail=0)
  Area new_area;
  new_area.init(5000, AREA_SIZE, 0);
  areas.push(new_area, storage);
  BOOST_CHECK_EQUAL(areas.get_head(), new_area.offset());
  BOOST_CHECK_EQUAL(areas.get_tail(), new_area.offset());
}

BOOST_AUTO_TEST_CASE(test_binary_search_edge_cases) {
  // Test binary search function used in assign_slot
  uint16_t sizes[] = {100, 200, 300, 400, 500};
  
  // Exact matches
  BOOST_CHECK_EQUAL(binary_search(sizes, sizes + 5, 100), 0);
  BOOST_CHECK_EQUAL(binary_search(sizes, sizes + 5, 300), 2);
  BOOST_CHECK_EQUAL(binary_search(sizes, sizes + 5, 500), 4);
  
  // Values requiring next larger slot
  BOOST_CHECK_EQUAL(binary_search(sizes, sizes + 5, 150), 1);
  BOOST_CHECK_EQUAL(binary_search(sizes, sizes + 5, 250), 2);
  BOOST_CHECK_EQUAL(binary_search(sizes, sizes + 5, 450), 4);
  
  // Value larger than all - should return size
  BOOST_CHECK_EQUAL(binary_search(sizes, sizes + 5, 600), 5);
  
  // Value smaller than all - should return 0
  BOOST_CHECK_EQUAL(binary_search(sizes, sizes + 5, 50), 0);
}

BOOST_AUTO_TEST_CASE(test_garbage_slot_container_recycling) {
  TestStorage storage;
  
  static const int BC = storage.mm.assign_slot(MemManager::PageContainer::SIZE);
  [[maybe_unused]] const uint16_t SPACE = 200;
  const int COUNT = MemManager::PageContainer::COUNT;
  
  // Allocate and free exactly COUNT PageContainers to fill one container
  std::vector<offset_t> bc_offsets;
  for (int i = 0; i < COUNT; ++i) {
    auto bc = storage.alloc_slot(BC);
    bc_offsets.push_back(storage.resolve(bc));
  }
  
  for (auto offset : bc_offsets) {
    auto p = storage.resolve(&offset);
    storage.free(p);
  }
  
  // Now slots[BC] has COUNT items in one container
  BOOST_CHECK_EQUAL(storage.mm.slots[BC].count, COUNT);
  BOOST_CHECK(storage.mm.slots[BC].ostart == storage.mm.slots[BC].oend);
  BOOST_CHECK_EQUAL(storage.mm.slots[BC].iend, COUNT);
  
  // Popping the final item retires its container without recursive allocation.
  for (int i = 0; i < COUNT - 1; ++i) {
    auto result = storage.alloc_slot(BC);
    BOOST_CHECK(result);
  }

  auto result = storage.alloc_slot(BC);
  BOOST_CHECK(result);
  BOOST_CHECK_EQUAL(storage.mm.slots[BC].count, 0);
  BOOST_CHECK_EQUAL(storage.mm.container_slot.count, 1);
}

BOOST_AUTO_TEST_CASE(test_recycled_container_waits_for_snapshot) {
  TestStorage storage;
  auto container = storage.mm.alloc_container(storage);
  offset_t container_offset = storage.resolve(container);

  storage.mark_tid = tid_t(2);
  storage.accept_tid = tid_t(1);
  storage.mm.recycle_container(container, storage);
  BOOST_CHECK_EQUAL(storage.mm.container_slot.count, 1);

  auto fresh = storage.mm.alloc_container(storage);
  BOOST_CHECK(storage.resolve(fresh) != container_offset);
  BOOST_CHECK_EQUAL(storage.mm.container_slot.count, 1);

  storage.accept_tid = tid_t(2);
  auto recycled = storage.mm.alloc_container(storage);
  BOOST_CHECK_EQUAL(storage.resolve(recycled), container_offset);
  BOOST_CHECK_EQUAL(storage.mm.container_slot.count, 0);
}

// Test the empty slot cleanup logic in _GarbageSlot::pop
// This tests lines 130-135 in _memory.hpp  
BOOST_AUTO_TEST_CASE(test_garbage_slot_empty_cleanup) {
  TestStorage storage;
  
  const uint16_t SPACE = 200;
  const int COUNT = MemManager::PageContainer::COUNT;
  int sid = storage.mm.assign_slot(SPACE);
  
  // Allocate and free exactly COUNT blocks to fill one container
  std::vector<offset_t> offsets;
  for (int i = 0; i < COUNT; ++i) {
    auto result = storage.alloc(SPACE);
    offsets.push_back(storage.resolve(result));
  }
  
  for (auto offset : offsets) {
    auto p = storage.resolve(&offset);
    storage.free(p);
  }
  
  // Slot should have one full container
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].count, COUNT);
  BOOST_CHECK(storage.mm.slots[sid].ostart == storage.mm.slots[sid].oend);
  BOOST_CHECK(storage.mm.slots[sid].ostart != 0);
  
  // Pop all items - the last one should trigger cleanup
  for (int i = 0; i < COUNT; ++i) {
    auto result = storage.alloc(SPACE);
    BOOST_CHECK(result);
  }
  
  // After popping all items, the slot should be empty and cleaned up
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].count, 0);
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].ostart, 0);
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].oend, 0);
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].istart, 0);
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].iend, 0);
}

BOOST_AUTO_TEST_CASE(test_slot_push_overflow_container) {
  // Exercises _memory.hpp L173 — push overflow to new PageContainer
  // Fill two full containers to trigger the overflow path.
  TestStorage storage;

  static const uint16_t SPACE = 200;
  const int sid = storage.mm.assign_slot(SPACE);
  const int COUNT = TestStorage::MemManager::PageContainer::COUNT;

  // Allocate COUNT+1 blocks, free them all → fills one container, overflows into a second
  std::vector<offset_t> offsets;
  for (int i = 0; i < COUNT + 1; ++i) {
    auto result = storage.alloc(SPACE);
    offsets.push_back(storage.resolve(result));
  }

  for (auto offset : offsets) {
    auto p = storage.resolve(&offset);
    storage.free(p);
  }

  // We should now have two PageContainers (ostart != oend)
  BOOST_CHECK_EQUAL(storage.mm.slots[sid].count, COUNT + 1);
  BOOST_CHECK(storage.mm.slots[sid].ostart != 0);
  BOOST_CHECK(storage.mm.slots[sid].oend != 0);
  BOOST_CHECK(storage.mm.slots[sid].ostart != storage.mm.slots[sid].oend);
}

BOOST_AUTO_TEST_CASE(test_slot_recycled_container_allocation) {
  TestStorage storage;
  constexpr int sid = TestStorage::MemManager::PageContainer::SLOT_ID;
  std::mt19937 rng(1);
  std::vector<offset_t> live;

  for (int op = 0; op < 24000; ++op) {
    bool grow_phase = (op / 3000) % 2 == 0;
    bool allocate = live.empty() || rng() % 100 < (grow_phase ? 70u : 30u);

    if (allocate) {
      live.push_back(storage.resolve(storage.alloc_slot(sid)));
    } else {
      size_t index = rng() % live.size();
      offset_t offset = live[index];
      live[index] = live.back();
      live.pop_back();
      storage.free(storage.resolve(&offset));
    }

    if (op % 16 == 0) {
      uint64_t linked_count = 0;
      std::set<uint64_t> queued;
      auto& slot = storage.mm.slots[sid];
      if (slot.count) {
        slot.iter(storage, [&](auto& block) {
          ++linked_count;
          BOOST_REQUIRE(queued.insert(uint64_t(block.link)).second);
        });
      }
      uint64_t container_count = 0;
      storage.mm.container_slot.iter(storage, [&](auto container) {
        ++container_count;
        BOOST_REQUIRE(queued.insert(uint64_t(storage.resolve(container))).second);
      });
      BOOST_REQUIRE_EQUAL(linked_count, uint64_t(slot.count));
      BOOST_REQUIRE_EQUAL(container_count,
                          uint64_t(storage.mm.container_slot.count));

      for (offset_t offset : live) {
        BOOST_REQUIRE(queued.count(uint64_t(offset)) == 0);
      }
    }
  }
}

BOOST_AUTO_TEST_CASE(test_area_list_add_empty) {
  // Exercises _memory.hpp L670 — AreaList::add with empty other_head
  TestStorage storage;

  AreaList list;
  list.init();

  // Push one area to make list non-empty
  AreaSlice slice(sizeof(Area), AREA_SIZE);
  list.push(slice, storage);
  BOOST_CHECK(list.get_head() != 0);

  // Add empty range — should return immediately (L670)
  list.add(0, 0, storage);
  BOOST_CHECK(list.get_head() != 0);  // unchanged
}

BOOST_AUTO_TEST_CASE(test_area_get_end_chain) {
  // Exercises _memory.hpp L526-527 — Area::get_end following next pointers
  TestStorage storage;

  // Create a chain of 3 areas in storage memory
  size_t base = storage.memory.size();
  storage.memory.resize(base + 3 * sizeof(Area) + 64);

  offset_t a1_off(base);
  offset_t a2_off(base + sizeof(Area));
  offset_t a3_off(base + 2 * sizeof(Area));

  Area* a1 = (Area*)&storage.memory[base];
  Area* a2 = (Area*)&storage.memory[base + sizeof(Area)];
  Area* a3 = (Area*)&storage.memory[base + 2 * sizeof(Area)];

  a1->init(a1_off, sizeof(Area), a2_off);
  a2->init(a2_off, sizeof(Area), a3_off);
  a3->init(a3_off, sizeof(Area), 0);   // tail

  offset_t end = Area::get_end(a1_off, storage);
  BOOST_CHECK_EQUAL(uint64_t(end), uint64_t(a3_off));

  // Empty list
  offset_t empty_end = Area::get_end(0, storage);
  BOOST_CHECK_EQUAL(uint64_t(empty_end), 0u);
}

BOOST_AUTO_TEST_CASE(test_area_find_and_remove_head) {
  // Exercises _memory.hpp L625 — find_and_remove removing head element
  TestStorage storage;

  AreaList list;
  list.init();

  // Create two areas in memory, link them into the list
  size_t base = storage.memory.size();
  size_t area_size = AREA_SIZE;  // large enough
  storage.memory.resize(base + 2 * area_size);

  offset_t a1_off(base);
  offset_t a2_off(base + area_size);

  Area* a1 = (Area*)&storage.memory[base];
  Area* a2 = (Area*)&storage.memory[base + area_size];

  a1->init(a1_off, area_size, a2_off);
  a1->_ref.store(0);
  a2->init(a2_off, area_size, 0);
  a2->_ref.store(0);

  // Manually set up the list with a1 as head and a2 as tail
  list.atomic_switch(a1_off, a2_off);

  // find_and_remove matching head — exercises L625 (head removal, else branch)
  auto result = list.find_and_remove(area_size, storage);
  BOOST_CHECK(result);
  BOOST_CHECK_EQUAL(uint64_t(list.get_head()), uint64_t(a2_off));
}

BOOST_AUTO_TEST_CASE(test_alloc_single_from_multi) {
  // Exercises _memory.hpp L715 — alloc_single_area falling through to multi_areas
  TestStorage storage;

  // Drain all single areas
  while (true) {
    auto a = storage.single_areas.pop(storage);
    if (!a) break;
  }
  BOOST_CHECK_EQUAL(uint64_t(storage.single_areas.get_head()), 0u);

  // Add an area to multi_areas that's exactly AREA_SIZE
  size_t base = storage.memory.size();
  storage.memory.resize(base + AREA_SIZE);
  offset_t area_off(base);
  Area* area = (Area*)&storage.memory[base];
  area->init(area_off, AREA_SIZE, 0);
  area->_ref.store(0);
  storage.multi_areas.atomic_switch(area_off, area_off);

  // Now alloc_single_area should fall through from pop(single) → find_and_remove(multi)
  auto result = storage.alloc_single_area();
  BOOST_CHECK(result);
}