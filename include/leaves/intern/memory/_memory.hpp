/*
Memory management primitives for transactional storage.

This header defines the page-recycling and area-allocation machinery used by
the transactional storage backends. It includes:
- _PageContainer for freed-page metadata grouped by size class
- _GarbageSlot for transaction-aware recycling queues
- _MemManager for size-based page allocation
- Area, AreaList, and AreaPool for reusable AREA_SIZE regions
- _recover_areas for rebuilding free-area state during recovery

The implementation relies on resolver-mediated pointer updates, dirty marking,
and recycling checks so allocation state stays consistent across transactions
and crash recovery.
*/

#ifndef _LEAVES__MEMORY_HPP
#define _LEAVES__MEMORY_HPP

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <limits>
#include <unordered_set>

#include "../core/_bits.hpp"
#include "../core/_port.hpp"
#include "../core/_util.hpp"

namespace leaves {

constexpr size_t K = 1024;
constexpr size_t M = 1024 * K;
constexpr size_t G = 1024 * M;
constexpr size_t T = 1024 * G;

constexpr uint16_t binary_search(const uint16_t* first, const uint16_t* last,
                                 uint16_t value) {
  const uint16_t *mid = first, *start = first;
  while (first < last) {
    mid = first + (last - first) / 2;
    if (*mid == value) return static_cast<uint16_t>(mid - start);
    if (*mid < value)
      first = mid + 1;
    else
      last = mid;
  }
  return static_cast<uint16_t>(first - start);
}

// A configurable Structure to register memory pages.
// Size is determined by Traits::PAGE_CONTAINER_SIZE (default 4K)
template <typename Traits>
struct _PageContainer : public Traits::PageHeader {
  using offset_e = typename Traits::offset_e;
  static constexpr auto& PAGE_SIZES = Traits::PAGE_SIZES;
  static constexpr uint16_t SIZE = Traits::PAGE_CONTAINER_SIZE;
  static constexpr uint16_t SLOT_ID = binary_search(
  std::data(PAGE_SIZES), std::data(PAGE_SIZES) + Traits::PAGE_SIZES_COUNT,
  SIZE);
  typedef typename Traits::PageHeader Base;
  typedef typename Traits::template Pointer<_PageContainer> ptr;

  struct BlockItem {
    offset_e link;  // link to the page
    tid_t txn_id;   // the transaction that freed the page
  };

  static constexpr size_t COUNT =
      (SIZE - sizeof(offset_e) - sizeof(Base)) / sizeof(BlockItem);

  offset_e next;
  BlockItem blocks[COUNT];
};

/*
Saves Freed pages of a given Blocksize.
The pages are saved in a queue,
Newly freed page are added to the end of the queue
recycled pages are consumed from the start of the queue
Each queue is linked to a GarbageSlot.
Each Transaction has its own GarbageSlot pointing to
different ends and starts of the queue.
*/

template <typename Traits>
struct _MemManager;

template <typename Traits>
struct _GarbageSlot {
  using PageHeader = typename Traits::PageHeader;
  using offset_e = typename Traits::offset_e;
  using uint16_e = typename Traits::uint16_e;
  using uint64_e = typename Traits::uint64_e;
  using ptr = typename Traits::ptr;
  typedef _GarbageSlot<Traits> GarbageSlot;
  typedef _PageContainer<Traits> PageContainer;
  using cont_ptr = typename PageContainer::ptr;

  // Pop from the garbage slot queue
  template <typename Resolver>
  FORCE_INLINE ptr pop(Resolver& resolver, _MemManager<Traits>& mgr) {
    if (count == 0) return nullptr;

    assert(ostart);
    assert(oend);
    assert(!(ostart == oend && istart == iend));
    assert(istart + count > PageContainer::COUNT || ostart == oend);

    cont_ptr front(resolver.template resolve<PageContainer>(&ostart, WRITE));
    if (!resolver.may_recycle(front->blocks[istart])) return nullptr;

    assert(front->blocks[istart].link != 0);
    ptr result = resolver.template resolve<PageHeader>(
        &front->blocks[istart].link, WRITE);

    count--;
    istart++;
    if (istart >= PageContainer::COUNT) {
      ostart = front->next;
      if (!ostart) {
        assert(iend == PageContainer::COUNT);
        assert(count == 0);
        oend = 0;
        iend = 0;
      }
      istart = 0;
      mgr.recycle_container(front, resolver);
    }
    return result;
  }

  template <typename Resolver>
  FORCE_INLINE void push(ptr& block, Resolver& resolver,
                         _MemManager<Traits>& mgr) {
    if (!oend || iend >= PageContainer::COUNT) {
      cont_ptr new_back = mgr.alloc_container(resolver);
      assert(new_back->slot_id == PageContainer::SLOT_ID);

      if (!oend) {
        assert(ostart == 0);
        assert(istart == 0);
        assert(iend == 0);
        assert(count == 0);
        new_back->next = 0;
        oend = ostart = resolver.resolve(new_back);
      } else {
        cont_ptr old_back =
            resolver.template resolve<PageContainer>(&oend, WRITE);
        new_back->next = 0;
        oend = old_back->next = resolver.resolve(new_back);
        iend = 0;
        resolver.make_dirty(old_back);
      }
    }

    cont_ptr back = resolver.template resolve<PageContainer>(&oend, WRITE);
    back->blocks[iend].link = resolver.resolve(block);
    assert(back->blocks[iend].link != 0);
    resolver.mark_for_recycle(back->blocks[iend]);
    resolver.make_dirty(back);
    resolver.make_dirty(block);
    iend++;
    count++;

    assert(istart + count > PageContainer::COUNT || ostart == oend);
  }

  template <typename Caller, typename Resolver>
  void iter(Resolver& resolver, Caller call) {
    offset_t ocontainer = ostart;
    uint16_t index = istart;

    while (true) {
      cont_ptr container =
          resolver.template resolve<PageContainer>(&ocontainer);

      if (ocontainer == oend) {
        for (; index < iend; index++) {
          call(container->blocks[index]);
        }
        break;
      }

      for (; index < PageContainer::COUNT; index++)
        call(container->blocks[index]);

      index = 0;
      ocontainer = container->next;
    }
  }

  offset_e ostart;  // offset of the start
  offset_e oend;    // offset of the end
  uint64_e count;   // count of freed blocks
  uint16_e istart;  // index inside the start
  uint16_e iend;    // index inside the end
};

template <typename Traits>
struct _ContainerGarbageSlot {
  using PageContainer = _PageContainer<Traits>;
  using cont_ptr = typename PageContainer::ptr;
  using offset_e = typename Traits::offset_e;
  using uint64_e = typename Traits::uint64_e;

  void init() {
    ostart = 0;
    oend = 0;
    count = 0;
  }

  template <typename Resolver>
  cont_ptr pop(Resolver& resolver) {
    if (!ostart) {
      assert(!oend);
      assert(count == 0);
      return nullptr;
    }

    cont_ptr front =
        resolver.template resolve<PageContainer>(&ostart, WRITE);
    if (!resolver.may_recycle(*front)) return nullptr;

    ostart = front->next;
    count--;
    if (!ostart) {
      oend = 0;
      assert(count == 0);
    }
    front->next = 0;
    resolver.make_dirty(front);
    return front;
  }

  template <typename Resolver>
  void push(cont_ptr container, Resolver& resolver) {
    assert(container);
    assert(container->slot_id == PageContainer::SLOT_ID);
    container->next = 0;

    if (oend) {
      cont_ptr back =
          resolver.template resolve<PageContainer>(&oend, WRITE);
      back->next = resolver.resolve(container);
      resolver.make_dirty(back);
    } else {
      ostart = resolver.resolve(container);
      assert(count == 0);
    }

    oend = resolver.resolve(container);
    resolver.mark_for_recycle(*container);
    resolver.make_dirty(container);
    count++;
  }

  template <typename Resolver, typename Caller>
  void iter(Resolver& resolver, Caller call) {
    offset_t current = ostart;
    while (current) {
      cont_ptr container =
          resolver.template resolve<PageContainer>(&current, WRITE);
      call(container);
      current = container->next;
    }
  }

  offset_e ostart;
  offset_e oend;
  uint64_e count;
};

template <typename Traits>
struct _MemManager {
  using uint32_e = typename Traits::uint32_e;
  using offset_e = typename Traits::offset_e;
  static constexpr auto AREA_SIZE = Traits::AREA_SIZE;
  static constexpr auto COUNT = Traits::PAGE_SIZES_COUNT;
  static constexpr auto& PAGE_SIZES = Traits::PAGE_SIZES;
  typedef typename Traits::PageHeader PageHeader;
  typedef _MemManager<Traits> MemManager;
  using ptr = typename Traits::template Pointer<MemManager>;
  using page_ptr = typename Traits::ptr;

  typedef _GarbageSlot<Traits> Slot;
  using PageContainer = typename Slot::PageContainer;

  static constexpr uint16_t PAGE_ID = COUNT - 1;
  static constexpr uint16_t MIN_PAGE_SIZE = PAGE_SIZES[0];
  static constexpr uint16_t MAX_PAGE_SIZE = PAGE_SIZES[COUNT - 1];

  offset_e allocation_end;
  offset_e allocation_start;
  offset_e left_over_start;
  offset_e left_over_end;
  Slot slots[COUNT];
  _ContainerGarbageSlot<Traits> container_slot;

  // init the memory, header is a reserve memory space
  void init(offset_t allocation_start_, offset_t alloction_end_) {
    memset((void*)slots, 0, sizeof(slots));
    container_slot.init();
    allocation_start = allocation_start_;
    allocation_end = alloction_end_;
    left_over_end = left_over_start = 0;
  }

  void reinit_locks() {}

  static constexpr int assign_slot(uint16_t size) {
    assert(size > 0);
    return binary_search(std::data(PAGE_SIZES), std::data(PAGE_SIZES) + COUNT,
                         size);
  }

  template <typename Resolver>
  page_ptr alloc(uint8_t sidx, Resolver& resolver) {
    assert(sidx < COUNT);

    Slot& slot = slots[sidx];
    page_ptr result = slot.pop(resolver, *this);
    if (result) {
      // Because of some rollback situations slot_id of result could be wrong
      // but the classification of the slot is right
      result->slot_id = sidx;
      return result;
    }

    return alloc_fresh(sidx, resolver);
  }

  template <typename Resolver>
  page_ptr alloc_fresh(uint8_t sidx, Resolver& resolver) {
    assert(sidx < COUNT);
    uint16_t bsize = PAGE_SIZES[sidx];
    page_ptr result;

    if (left_over_start + bsize <= left_over_end) {
      result = resolver.template resolve<PageHeader>(&left_over_start, WRITE);
      left_over_start += bsize;
      result->slot_id = sidx;
      return result;
    }

    if (allocation_start + bsize > allocation_end) {
      if (allocation_end - allocation_start > left_over_end - left_over_start) {
        // Save the larger remaining allocation space as left_over
        left_over_start = allocation_start;
        left_over_end = allocation_end;
      }
      // Always allocate new area since current allocation is exhausted
      auto area = resolver.alloc_single_area();
      if (!area) return page_ptr();
      allocation_start = area->content_offset();
      allocation_end = area->end();
    }

    result = resolver.template resolve<PageHeader>(&allocation_start, WRITE);
    allocation_start += bsize;
    result->slot_id = sidx;
    return result;
  }

  template <typename Resolver>
  typename PageContainer::ptr alloc_container(Resolver& resolver) {
    auto result = container_slot.pop(resolver);
    if (result) return result;

    page_ptr page = alloc_fresh(PageContainer::SLOT_ID, resolver);
    return typename PageContainer::ptr(page);
  }

  template <typename Resolver>
  void recycle_container(typename PageContainer::ptr container,
                         Resolver& resolver) {
    container_slot.push(container, resolver);
  }

  template <typename Resolver>
  void free(page_ptr block, Resolver& resolver) {
    slots[block->slot_id].push(block, resolver, *this);
  }
};

template <typename Traits>
struct _MemStatistics {
  static constexpr auto& PAGE_SIZES = Traits::PAGE_SIZES;
  static constexpr uint16_t COUNT = Traits::PAGE_SIZES_COUNT;
  static const uint16_t SIZE = 4096;

  struct Slot {
    size_t page_size;
    size_t count;
    size_t free;
  };

  Slot slots[COUNT];

  _MemStatistics() { memset(slots, 0, sizeof(slots)); }

  void add(uint16_t sidx, size_t count, size_t free = 0) {
    Slot& slot = slots[sidx];
    slot.page_size = PAGE_SIZES[sidx];
    slot.count += count;
    slot.free += free;
  }
};

/*
  New space from the resolver is allocated in memory chunks of AREA_SIZE.
  These chunks are called areas.
  Areas are managed through simple linked lists for atomic allocation.
*/

// Area structure that extends AreaSlice with linked list functionality
struct Area : public AreaSlice {
  offset_t next;  // pointer to next area in list (0 if last)

  void init(offset_t area_offset, size_t area_size, offset_t next_area = 0) {
    offset(area_offset);
    assert(area_size <= static_cast<size_t>(std::numeric_limits<uint32_t>::max()));
    size(static_cast<uint32_t>(area_size));
    // Don't modify reference count - it's managed separately
    next = next_area;
  }

  // Returns the offset where content can start (after the Area header)
  offset_t content_offset() const { return offset() + sizeof(Area); }

  template <typename Resolver>
  static offset_t get_end(offset_t cur, const Resolver& resolver) {
    if (!cur) return 0;  // Handle empty list
    // Use resolver to get the area from offset
    auto area = resolver.template resolve<Area>(&cur, READ);
    while (area->next) {
      cur = area->next;
      area = resolver.template resolve<Area>(&cur, READ);
    }
    return cur;
  }
};

static_assert(alignof(Area) >= alignof(void*),
              "Area alignment must be pointer-aligned");

// Simple linked list of areas with atomic value switching
struct AreaList {
  // Area lookup is intentionally bounded; allocating fresh storage is faster
  // than scanning an arbitrarily long fragmentation list.
  static constexpr uint8_t MAX_ITER = 10;

  // Double buffered pointers
  offset_t head[2];  // two sets of head pointers
  offset_t tail[2];  // two sets of tail pointers
  uint8_t active;    // 0 or 1 - determines which set is active

  void init() {
    head[0] = head[1] = 0;
    tail[0] = tail[1] = 0;
    active = 0;
  }

  // Get current active pointers
  offset_t get_head() const { return head[active]; }
  offset_t get_tail() const { return tail[active]; }

  // Prepare inactive buffer and atomically switch
  void atomic_switch(offset_t new_head, offset_t new_tail) {
    uint8_t inactive = 1 - active;
    head[inactive] = new_head;
    tail[inactive] = new_tail;
    std::atomic_thread_fence(std::memory_order_release);
    active = inactive;
  }

  template <typename Resolver>
  typename Resolver::Traits::template Pointer<Area> pop(Resolver& resolver) {
    if (!get_head()) {
      return nullptr;  // empty list
    }

    typedef typename Resolver::Traits::template Pointer<Area> area_ptr;
    offset_t head = get_head();
    area_ptr area = resolver.resolve(&head, WRITE);

    offset_t new_head = area->next;
    offset_t new_tail = new_head ? get_tail() : offset_t(0);

    atomic_switch(new_head, new_tail);
    return area;
  }

  template <typename Resolver>
  void push(const AreaSlice& area_slice, Resolver& resolver) {
    typedef typename Resolver::Traits::template Pointer<Area> area_ptr;

    // Use the area itself to store the Area header
    offset_t area_offset = area_slice.offset();
    area_ptr area = resolver.resolve(&area_offset, WRITE);
    area->init(area_slice.offset(), area_slice.size(), get_head());
    resolver.make_dirty(area);

    offset_t new_head = area_slice.offset();
    offset_t new_tail = get_tail() ? get_tail() : new_head;

    atomic_switch(new_head, new_tail);
  }

  template <typename Resolver>
  typename Resolver::Traits::template Pointer<Area> find_and_remove(
      size_t size, Resolver& resolver) {
    if (!get_head()) {
      return nullptr;  // empty list
    }

    typedef typename Resolver::Traits::template Pointer<Area> area_ptr;
    offset_t prev_offset = 0;
    offset_t curr_offset = get_head();
    uint8_t iter_count = 0;

    while (curr_offset && iter_count < MAX_ITER) {
      area_ptr curr = resolver.resolve(&curr_offset, WRITE);

      if (curr->size() >= size) {
        // Found suitable area - remove from list
        offset_t new_head = get_head();
        offset_t new_tail = get_tail();

        if (prev_offset) {
          area_ptr prev = resolver.resolve(&prev_offset, WRITE);
          prev->next = curr->next;
          resolver.make_dirty(prev);
          // Update tail if we're removing the last element
          if (curr_offset == get_tail()) {
            new_tail = prev_offset;
          }
        } else {
          new_head = curr->next;
          // Update tail if we're removing the only element
          if (curr_offset == get_tail()) {
            new_tail = 0;
          }
        }

        // If area is larger than needed, split it
        if (curr->size() > size) {
          // Create rest area from the remaining space
          offset_t rest_offset = curr->offset() + size;
          size_t rest_size = curr->size() - size;
          assert(rest_size >= sizeof(Area));

          // Insert rest area at head
          area_ptr rest = resolver.resolve(&rest_offset, WRITE);
          rest->init(rest_offset, rest_size, new_head);
          new_head = rest_offset;
          resolver.make_dirty(rest);

          // Update current area to requested size
          curr->size(size);
          resolver.make_dirty(curr);
        }

        // If we removed the sole element and split it, the rest
        // becomes the only node — it must be both head and tail.
        if (!new_tail && new_head) new_tail = new_head;

        atomic_switch(new_head, new_tail);
        return curr;
      }

      prev_offset = curr_offset;
      curr_offset = curr->next;
      iter_count++;
    }

    return nullptr;  // No suitable area found
  }

  template <typename Resolver>
  void add(offset_t other_head, offset_t other_tail, Resolver& resolver) {
    if (!other_head) {
      return;  // Nothing to add
    }

    typedef typename Resolver::Traits::template Pointer<Area> area_ptr;

    if (!get_head()) {
      // Atomically take ownership
      atomic_switch(other_head, other_tail);
    } else {
      // Connect our tail to other's head
      offset_t tail_offset = get_tail();
      area_ptr tail_area = resolver.resolve(&tail_offset, WRITE);
      tail_area->next = other_head;
      resolver.make_dirty(tail_area);

      // Atomically update our pointers
      atomic_switch(get_head(), other_tail);
    }
  }
};

// Area pool that handles both single and multi areas
struct AreaPool {
  AreaList single_areas;  // single AREA_SIZE areas
  AreaList multi_areas;   // multi-AREA_SIZE areas

  void init() {
    single_areas.init();
    multi_areas.init();
  }

  template <typename Resolver>
  typename Resolver::Traits::template Pointer<Area> alloc_single_area(
      Resolver& resolver) {
    // First try to get from single_areas
    auto area = single_areas.pop(resolver);
    if (!area) {
      // If no single area available, try to get from multi_areas
      // Look for an area that's exactly AREA_SIZE or can be split
      constexpr auto AREA_SIZE = Resolver::Traits::AREA_SIZE;
      area = multi_areas.find_and_remove(AREA_SIZE, resolver);
    }
    // pop/find_and_remove leave ->next pointing at the former pool successor;
    // zero it so callers receive a clean, unlinked area.
    if (area) area->next = 0;
    return area;
  }

  template <typename Resolver>
  typename Resolver::Traits::template Pointer<Area> alloc_multi_area(
      size_t size, Resolver& resolver) {
    auto area = multi_areas.find_and_remove(size, resolver);
    if (area) area->next = 0;
    return area;
  }

  template <typename Resolver>
  void return_single_areas(offset_t head, offset_t tail, Resolver& resolver) {
    single_areas.add(head, tail, resolver);
  }

  template <typename Resolver>
  void return_multi_areas(offset_t head, offset_t tail, Resolver& resolver) {
    multi_areas.add(head, tail, resolver);
  }
};

// Rebuild the free area pool by scanning the file. Used by mmap, fstore, and
// browserstore backends.
//
// Callback contracts:
// - for_each_db(fn) invokes fn(db_offset) for each active database, where
//   db_offset is that database's file offset.
// - read_bytes(pos, buf, size) reads size bytes at file offset pos into buf.
// - write_bytes(pos, header, initialize) writes an Area header at file offset
//   pos. initialize is true for a newly recovered free area (the backend may
//   need to create its backing storage) and false when updating an existing
//   area.
// - mark_extra_occupied(mark_range) reports occupied storage outside database
//   area chains by invoking mark_range(start, size), where start is a file
//   offset and size is the number of bytes to mark occupied.
//
// file_size is the end of the scan, and first_area_pos is the first area
// offset to scan; both are byte offsets.
template <typename DBHeader, size_t AREA_SIZE, typename ReadFn,
          typename WriteFn, typename ForEachDBFn, typename MarkExtraOccupiedFn>
void _recover_areas(AreaPool& pool, ForEachDBFn for_each_db, uint64_t file_size,
                    uint64_t first_area_pos, ReadFn read_bytes,
                    WriteFn write_bytes,
                    MarkExtraOccupiedFn mark_extra_occupied) {
  pool.init();

  // Phase 1: Walk owned DB chains, collect all AREA_SIZE sub-blocks as occupied
  std::unordered_set<uint64_t> occupied;
  auto mark_occupied_range = [&](uint64_t start, uint64_t size) {
    if (size == 0) return;
    uint64_t cur = start;
    uint64_t remaining = size;
    while (true) {
      occupied.insert(cur);
      if (remaining <= AREA_SIZE) break;
      cur += AREA_SIZE;
      remaining -= AREA_SIZE;
    }
  };

  for_each_db([&](offset_t db_off) {
    if (!db_off) return;

    DBHeader db_header;
    read_bytes((uint64_t)db_off, &db_header, sizeof(DBHeader));

    auto walk = [&](offset_t head) {
      while (head) {
        if (occupied.count((uint64_t)head)) {
          // Already known occupied: avoids cycles and overlapping chains.
          break;
        }
        occupied.insert((uint64_t)head);
        Area area_hdr;
        read_bytes((uint64_t)head, &area_hdr, sizeof(Area));

        // Restore _offset on owned areas — CAS avoids write if already correct
        {
          uint64_t expected = (uint64_t)head;
          if (!area_hdr._offset.compare_exchange_strong(
                  expected, expected, std::memory_order_relaxed)) {
            area_hdr._offset.store((uint64_t)head, std::memory_order_relaxed);
            write_bytes((uint64_t)head, area_hdr, false);
          }
        }

        // Mark all AREA_SIZE sub-blocks as occupied
        uint64_t area_size = area_hdr.size();
        mark_occupied_range((uint64_t)head, area_size);
        head = area_hdr.next;
      }
    };
    walk(db_header.area_list_head_single);
    walk(db_header.area_list_head_multi);
  });

  mark_extra_occupied(mark_occupied_range);

  // Phase 2: Scan in AREA_SIZE steps, collect contiguous free runs.
  // Single AREA_SIZE blocks go to single_areas, contiguous runs to multi_areas.
  offset_t single_head = 0, single_tail = 0;
  offset_t multi_head = 0, multi_tail = 0;

  auto link_area = [&](offset_t& head, offset_t& tail, uint64_t pos,
                       uint64_t size) {
    Area area_hdr;
    area_hdr.init(pos, size, 0);
    area_hdr._ref.store(0, std::memory_order_relaxed);
    write_bytes(pos, area_hdr, true);
    if (!head) {
      head = pos;
    } else {
      Area tail_hdr;
      read_bytes((uint64_t)tail, &tail_hdr, sizeof(Area));
      tail_hdr.next = pos;
      write_bytes((uint64_t)tail, tail_hdr, false);
    }
    tail = pos;
  };

  uint64_t run_start = 0;
  uint64_t run_blocks = 0;
  static_assert(AREA_SIZE > 0);
  static_assert((uint64_t(1) << 32) % AREA_SIZE == 0,
                "4 GiB must be a multiple of AREA_SIZE");
  constexpr uint64_t MAX_AREA_SIZE = (uint64_t(1) << 32) - AREA_SIZE;
  constexpr uint64_t MAX_RUN_BLOCKS = MAX_AREA_SIZE / AREA_SIZE;

  auto flush_run = [&]() {
    while (run_blocks > MAX_RUN_BLOCKS) {
      link_area(multi_head, multi_tail, run_start, MAX_AREA_SIZE);
      run_start += MAX_AREA_SIZE;
      run_blocks -= MAX_RUN_BLOCKS;
    }
    if (run_blocks == 1) {
      link_area(single_head, single_tail, run_start, AREA_SIZE);
    } else if (run_blocks > 1) {
      link_area(multi_head, multi_tail, run_start,
                run_blocks * AREA_SIZE);
    }
    run_blocks = 0;
  };

  for (uint64_t pos = first_area_pos;
       pos <= file_size && file_size - pos >= AREA_SIZE;
       pos += AREA_SIZE) {
    if (occupied.count(pos)) {
      flush_run();
      continue;
    }
    if (run_blocks == 0) run_start = pos;
    run_blocks++;
  }
  flush_run();

  if (single_head) {
    pool.single_areas.atomic_switch(single_head, single_tail);
  }
  if (multi_head) {
    pool.multi_areas.atomic_switch(multi_head, multi_tail);
  }
}

}  // namespace leaves

/*
transaction  memory     replication    endian
  x           mmap         x             x     replicable database
  x           mmap         -             -     non replicable database
  x           indexdb      x             x     replicable database browser
  x           indexdb      -             -     non replicable database browser


  -           heapblock   -         -           x     persistant and
transferable resolver
  -           heao        x         -           -     in memory resolver
*/

#endif  // _LEAVES__MEMORY_HPP
