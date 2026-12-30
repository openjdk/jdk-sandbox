/*
 * Copyright (c) 2016, 2021, Red Hat, Inc. All rights reserved.
 * Copyright Amazon.com Inc. or its affiliates. All Rights Reserved.
 * Copyright (c) 2025, 2026, Oracle and/or its affiliates. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 *
 */

#include "gc/shenandoah/shenandoahAffiliation.hpp"
#include "gc/shenandoah/shenandoahAllocator.hpp"
#include "gc/shenandoah/shenandoahFreeSet.hpp"
#include "gc/shenandoah/shenandoahHeap.inline.hpp"
#include "gc/shenandoah/shenandoahForwardingTable.hpp"
#include "gc/shenandoah/shenandoahMarkingContext.inline.hpp"
#include "gc/shenandoah/shenandoahOldGeneration.hpp"
#include "gc/shenandoah/shenandoahScanRemembered.inline.hpp"
#include "gc/shenandoah/shenandoahSimpleBitMap.inline.hpp"
#include "gc/shenandoah/shenandoahYoungGeneration.hpp"
#include "logging/logStream.hpp"
#include "memory/resourceArea.hpp"
#include "utilities/quickSort.hpp"


static const char* partition_name(ShenandoahFreeSetPartitionId t) {
  switch (t) {
    case ShenandoahFreeSetPartitionId::NotFree: return "NotFree";
    case ShenandoahFreeSetPartitionId::Mutator: return "Mutator";
    case ShenandoahFreeSetPartitionId::Collector: return "Collector";
    case ShenandoahFreeSetPartitionId::OldCollector: return "OldCollector";
    default:
      ShouldNotReachHere();
      return "Unrecognized";
  }
}

class ShenandoahLeftRightIterator {
private:
  idx_t _idx;
  idx_t _end;
  ShenandoahRegionPartitions* _partitions;
  ShenandoahFreeSetPartitionId _partition;
public:
  explicit ShenandoahLeftRightIterator(ShenandoahRegionPartitions* partitions,
                                       ShenandoahFreeSetPartitionId partition, bool use_empty = false)
    : _idx(0), _end(0), _partitions(partitions), _partition(partition) {
    _idx = use_empty ? _partitions->leftmost_empty(_partition) : _partitions->leftmost(_partition);
    _end = use_empty ? _partitions->rightmost_empty(_partition) : _partitions->rightmost(_partition);
  }

  bool has_next() const {
    if (_idx <= _end) {
      assert(_partitions->in_free_set(_partition, _idx), "Boundaries or find_last_set_bit failed: %zd", _idx);
      return true;
    }
    return false;
  }

  idx_t current() const {
    return _idx;
  }

  idx_t next() {
    _idx = _partitions->find_index_of_next_available_region(_partition, _idx + 1);
    return current();
  }
};

class ShenandoahRightLeftIterator {
private:
  idx_t _idx;
  idx_t _end;
  ShenandoahRegionPartitions* _partitions;
  ShenandoahFreeSetPartitionId _partition;
public:
  explicit ShenandoahRightLeftIterator(ShenandoahRegionPartitions* partitions,
                                       ShenandoahFreeSetPartitionId partition, bool use_empty = false)
    : _idx(0), _end(0), _partitions(partitions), _partition(partition) {
    _idx = use_empty ? _partitions->rightmost_empty(_partition) : _partitions->rightmost(_partition);
    _end = use_empty ? _partitions->leftmost_empty(_partition) : _partitions->leftmost(_partition);
  }

  bool has_next() const {
    if (_idx >= _end) {
      assert(_partitions->in_free_set(_partition, _idx), "Boundaries or find_last_set_bit failed: %zd", _idx);
      return true;
    }
    return false;
  }

  idx_t current() const {
    return _idx;
  }

  idx_t next() {
    _idx = _partitions->find_index_of_previous_available_region(_partition, _idx - 1);
    return current();
  }
};

#ifndef PRODUCT
void ShenandoahRegionPartitions::dump_bitmap() const {
  log_debug(gc)("Mutator range [%zd, %zd], Collector range [%zd, %zd"
               "], Old Collector range [%zd, %zd]",
               _leftmosts[int(ShenandoahFreeSetPartitionId::Mutator)],
               _rightmosts[int(ShenandoahFreeSetPartitionId::Mutator)],
               _leftmosts[int(ShenandoahFreeSetPartitionId::Collector)],
               _rightmosts[int(ShenandoahFreeSetPartitionId::Collector)],
               _leftmosts[int(ShenandoahFreeSetPartitionId::OldCollector)],
               _rightmosts[int(ShenandoahFreeSetPartitionId::OldCollector)]);
  log_debug(gc)("Empty Mutator range [%zd, %zd"
               "], Empty Collector range [%zd, %zd"
               "], Empty Old Collecto range [%zd, %zd]",
               _leftmosts_empty[int(ShenandoahFreeSetPartitionId::Mutator)],
               _rightmosts_empty[int(ShenandoahFreeSetPartitionId::Mutator)],
               _leftmosts_empty[int(ShenandoahFreeSetPartitionId::Collector)],
               _rightmosts_empty[int(ShenandoahFreeSetPartitionId::Collector)],
               _leftmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)],
               _rightmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)]);

  log_debug(gc)("%6s: %18s %18s %18s %18s", "index", "Mutator Bits", "Collector Bits", "Old Collector Bits", "NotFree Bits");
  dump_bitmap_range(0, _max-1);
}

void ShenandoahRegionPartitions::dump_bitmap_range(idx_t start_region_idx, idx_t end_region_idx) const {
  assert((start_region_idx >= 0) && (start_region_idx < (idx_t) _max), "precondition");
  assert((end_region_idx >= 0) && (end_region_idx < (idx_t) _max), "precondition");
  idx_t aligned_start = _membership[int(ShenandoahFreeSetPartitionId::Mutator)].aligned_index(start_region_idx);
  idx_t aligned_end = _membership[int(ShenandoahFreeSetPartitionId::Mutator)].aligned_index(end_region_idx);
  idx_t alignment = _membership[int(ShenandoahFreeSetPartitionId::Mutator)].alignment();
  while (aligned_start <= aligned_end) {
    dump_bitmap_row(aligned_start);
    aligned_start += alignment;
  }
}

void ShenandoahRegionPartitions::dump_bitmap_row(idx_t region_idx) const {
  assert((region_idx >= 0) && (region_idx < (idx_t) _max), "precondition");
  idx_t aligned_idx = _membership[int(ShenandoahFreeSetPartitionId::Mutator)].aligned_index(region_idx);
  uintx mutator_bits = _membership[int(ShenandoahFreeSetPartitionId::Mutator)].bits_at(aligned_idx);
  uintx collector_bits = _membership[int(ShenandoahFreeSetPartitionId::Collector)].bits_at(aligned_idx);
  uintx old_collector_bits = _membership[int(ShenandoahFreeSetPartitionId::OldCollector)].bits_at(aligned_idx);
  uintx free_bits = mutator_bits | collector_bits | old_collector_bits;
  uintx notfree_bits =  ~free_bits;
  log_debug(gc)("%6zd : " SIZE_FORMAT_X_0 " 0x" SIZE_FORMAT_X_0 " 0x" SIZE_FORMAT_X_0 " 0x" SIZE_FORMAT_X_0,
               aligned_idx, mutator_bits, collector_bits, old_collector_bits, notfree_bits);
}
#endif

ShenandoahRegionPartitions::ShenandoahRegionPartitions(size_t max_regions, ShenandoahFreeSet* free_set) :
    _max(max_regions),
    _region_size_bytes(ShenandoahHeapRegion::region_size_bytes()),
    _free_set(free_set),
    _membership{ ShenandoahSimpleBitMap(max_regions), ShenandoahSimpleBitMap(max_regions) , ShenandoahSimpleBitMap(max_regions) }
{
  initialize_old_collector();
  make_all_regions_unavailable();
}

void ShenandoahFreeSet::account_for_pip_regions(size_t mutator_regions, size_t mutator_bytes,
                                                size_t collector_regions, size_t collector_bytes) {
  shenandoah_assert_heaplocked();

  // We have removed all of these regions from their respective partition. Each pip region is "in" the NotFree partition.
  // We want to account for all pip pad memory as if it had been consumed from within the Mutator partition.
  //
  // After we finish promote in place, the pad memory will be deallocated and made available within the OldCollector
  // region.  At that time, we will transfer the used memory from the Mutator partition to the OldCollector parttion,
  // and then we will unallocate the pad memory.


  _partitions.decrease_region_counts(ShenandoahFreeSetPartitionId::Mutator, mutator_regions);
  _partitions.decrease_region_counts(ShenandoahFreeSetPartitionId::Collector, collector_regions);

  // Increase used by remnant fill objects placed in both Mutator and Collector partitions
  _partitions.increase_used(ShenandoahFreeSetPartitionId::Mutator, mutator_bytes);
  _partitions.increase_used(ShenandoahFreeSetPartitionId::Collector, collector_bytes);

  // Now transfer all of the memory contained within Collector pip regions from the Collector to the Mutator.
  // Each of these regions is treated as fully used, even though some of the region's memory may be artifically used,
  // to be recycled and put into allocatable OldCollector partition after the region has been promoted in place.
  _partitions.transfer_used_capacity_from_to(ShenandoahFreeSetPartitionId::Collector, ShenandoahFreeSetPartitionId::Mutator,
                                             collector_regions);

  // Conservatively, act as if we've promoted from both Mutator and Collector partitions
  recompute_total_affiliated</* MutatorEmptiesChanged */ false, /* CollectorEmptiesChanged */ false,
                             /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ true,
                             /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ false,
                             /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                             /* UnaffiliatedChangesAreYoungNeutral */ false>();
  recompute_total_young_used</* UsedByMutatorChanged */ true, /*UsedByCollectorChanged */ true>();
  recompute_total_global_used</* UsedByMutatorChanged */ true, /* UsedByCollectorChanged */ true,
                              /* UsedByOldCollectorChanged */ false>();
}

ShenandoahFreeSetPartitionId ShenandoahFreeSet::prepare_to_promote_in_place(size_t idx, size_t bytes) {
  shenandoah_assert_heaplocked();
  size_t min_remnant_size = PLAB::min_size() * HeapWordSize;
  ShenandoahFreeSetPartitionId p =  _partitions.membership(idx);
  if (bytes >= min_remnant_size) {
    assert((p == ShenandoahFreeSetPartitionId::Mutator) || (p == ShenandoahFreeSetPartitionId::Collector),
           "PIP region must be associated with young");
    _partitions.raw_clear_membership(idx, p);
  } else {
    assert(p == ShenandoahFreeSetPartitionId::NotFree, "We did not fill this region and do not need to adjust used");
  }
  return p;
}

bool ShenandoahFreeSet::can_allocate_from(ShenandoahHeapRegion *r) const {
  const auto state = r->state();
  return ShenandoahHeapRegion::is_empty_state(state)
      || (ShenandoahHeapRegion::is_trash(state) && !_heap->is_concurrent_weak_root_in_progress());
}

bool ShenandoahFreeSet::can_allocate_from(size_t idx) const {
  ShenandoahHeapRegion* r = _heap->get_region(idx);
  return can_allocate_from(r);
}

// KELVIN TODO: should we template this?  Often, we know from context whether region was early recycled, and how.
size_t ShenandoahFreeSet::alloc_capacity(ShenandoahHeapRegion *r) const {
  if (r->is_trash()) {
    // This would be recycled on allocation path
    return ShenandoahHeapRegion::region_size_bytes();
  } else if (r->was_early_recycled_with_fwd_table()) {
    return r->early_recycled_alloc_free<true>();
  } else if (r->was_early_recycled_without_fwd_table()) {
    return r->early_recycled_alloc_free<false>();
  } else {
    return r->free();
  }
}

size_t ShenandoahFreeSet::alloc_capacity(size_t idx) const {
  ShenandoahHeapRegion* r = _heap->get_region(idx);
  return alloc_capacity(r);
}

// This is used for unit testing.  Do not use in production code.
void ShenandoahFreeSet::resize_old_collector_capacity(size_t regions) {
  shenandoah_assert_heaplocked();
  size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
  size_t original_old_regions = _partitions.get_capacity(ShenandoahFreeSetPartitionId::OldCollector) / region_size_bytes;
  size_t unaffiliated_mutator_regions = _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::Mutator);
  size_t unaffiliated_collector_regions = _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::Collector);
  size_t unaffiliated_old_collector_regions = _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector);
  if (regions > original_old_regions) {
    size_t regions_to_transfer = regions - original_old_regions;
    if (regions_to_transfer <= unaffiliated_mutator_regions + unaffiliated_collector_regions) {
      size_t regions_from_mutator =
        (regions_to_transfer > unaffiliated_mutator_regions)? unaffiliated_mutator_regions: regions_to_transfer;
      regions_to_transfer -= regions_from_mutator;
      size_t regions_from_collector = regions_to_transfer;
      if (regions_from_mutator > 0) {
        transfer_empty_regions_from_to(ShenandoahFreeSetPartitionId::Mutator, ShenandoahFreeSetPartitionId::OldCollector,
                                       regions_from_mutator);
      }
      if (regions_from_collector > 0) {
        transfer_empty_regions_from_to(ShenandoahFreeSetPartitionId::Collector, ShenandoahFreeSetPartitionId::OldCollector,
                                       regions_from_mutator);
      }
    } else {
      fatal("Could not resize old for unit test");
    }
  } else if (regions < original_old_regions) {
    size_t regions_to_transfer = original_old_regions - regions;
    if (regions_to_transfer <= unaffiliated_old_collector_regions) {
      transfer_empty_regions_from_to(ShenandoahFreeSetPartitionId::OldCollector, ShenandoahFreeSetPartitionId::Mutator,
                                     regions_to_transfer);
    } else {
      fatal("Could not resize old for unit test");
    }
  }
  // else, old generation is already appropriately sized
}

void ShenandoahFreeSet::notify_allocation(ShenandoahFreeSetPartitionId partition, bool in_new_region, bool boundary_changed) {
  switch (partition) {
  case ShenandoahFreeSetPartitionId::Mutator:
    recompute_total_used</* UsedByMutatorChanged */ true,
                         /* UsedByCollectorChanged */ false, /* UsedByOldCollectorChanged */ false>();
    if (in_new_region) {
      recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ false,
                                 /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ false,
                                 /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ false,
                                 /* AffiliatedChangesAreYoungNeutral */ false, /* AffiliatedChangesAreGlobalNeutral */ false,
                                 /* UnaffiliatedChangesAreYoungNeutral */ false>();
    }
    break;
  case ShenandoahFreeSetPartitionId::Collector:
    recompute_total_used</* UsedByMutatorChanged */ false,
                         /* UsedByCollectorChanged */ true, /* UsedByOldCollectorChanged */ false>();
    if (in_new_region) {
      recompute_total_affiliated</* MutatorEmptiesChanged */ false, /* CollectorEmptiesChanged */ true,
                                 /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ false,
                                 /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ false,
                                 /* AffiliatedChangesAreYoungNeutral */ false, /* AffiliatedChangesAreGlobalNeutral */ false,
                                 /* UnaffiliatedChangesAreYoungNeutral */ false>();
    }
    break;
  case ShenandoahFreeSetPartitionId::OldCollector:
    recompute_total_used</* UsedByMutatorChanged */ false,
                         /* UsedByCollectorChanged */ false, /* UsedByOldCollectorChanged */ true>();
    if (in_new_region) {
      recompute_total_affiliated</* MutatorEmptiesChanged */ false, /* CollectorEmptiesChanged */ false,
                                 /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ false,
                                 /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ false,
                                 /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ false,
                                 /* UnaffiliatedChangesAreYoungNeutral */ true>();
    }
    break;
  case ShenandoahFreeSetPartitionId::NotFree:
  default:
    assert(false, "won't happen");
  }
  if (boundary_changed) {
    _partitions.assert_bounds();
  } else {
    _partitions.assert_bounds_sanity();
  }
}

void ShenandoahFreeSet::increase_partition_used(ShenandoahFreeSetPartitionId partition, size_t bytes) {
  _partitions.increase_used(partition, bytes);
}

void ShenandoahFreeSet::mark_region_used(ShenandoahFreeSetPartitionId partition) {
  _partitions.one_region_is_no_longer_empty(partition);
}

size_t ShenandoahFreeSet::retire_region(ShenandoahFreeSetPartitionId partition, size_t idx, size_t used_bytes) {
  return _partitions.retire_from_partition(partition, idx, used_bytes);
}

template<ShenandoahFreeSetPartitionId PARTITION>
ShenandoahHeapRegion* ShenandoahFreeSet::find_region_for_alloc(size_t min_size_words, bool& in_new_region) {
  shenandoah_assert_heaplocked();
  // Allocation bias is a Mutator-only heuristic; updating it for collector allocations would
  // perturb mutator placement and burn down the shared bias weight.
  if constexpr (PARTITION == ShenandoahFreeSetPartitionId::Mutator) {
    update_allocation_bias();
  }

  if (_partitions.is_empty(PARTITION)) {
    return nullptr;
  }

  constexpr ShenandoahAffiliation affiliation =
    (PARTITION == ShenandoahFreeSetPartitionId::OldCollector) ? OLD_GENERATION : YOUNG_GENERATION;

  ShenandoahHeapRegion* result = nullptr;
  ShenandoahHeapRegion* free_region = nullptr;
  size_t min_size_bytes = min_size_words * HeapWordSize;

  auto search = [&](auto& iterator) {
    for (idx_t idx = iterator.current(); iterator.has_next(); idx = iterator.next()) {
      ShenandoahHeapRegion* r = _heap->get_region(idx);
      if (_heap->is_concurrent_weak_root_in_progress() && r->is_trash()) continue;
      r->try_recycle_under_lock();
      if (r->is_empty()) {
        if (free_region == nullptr) free_region = r;
        // Mutator takes the first region with capacity. Collectors prefer an affiliated region
        // and only fall back to an empty region (below) to preserve free regions.
        if (PARTITION == ShenandoahFreeSetPartitionId::Mutator && alloc_capacity(r) >= min_size_bytes) {
          result = r;
          return;
        }
      } else if (r->affiliation() == affiliation) {
        if (alloc_capacity(r) >= min_size_bytes) { result = r; return; }
      }
    }
  };

  if (_partitions.alloc_from_left_bias(PARTITION)) {
    ShenandoahLeftRightIterator iterator(&_partitions, PARTITION);
    search(iterator);
  } else {
    ShenandoahRightLeftIterator iterator(&_partitions, PARTITION);
    search(iterator);
  }

  // For collector partitions: fall back to any free (empty) region if no affiliated region found.
  if constexpr (PARTITION != ShenandoahFreeSetPartitionId::Mutator) {
    if (result == nullptr && free_region != nullptr) {
      result = free_region;
    }
  }

  if (result == nullptr) {
    return nullptr;
  }

  // Prepare the region for allocation.
  in_new_region = result->is_empty();
  if (in_new_region) {
    assert(!result->is_affiliated(), "New region should be unaffiliated");
    result->set_affiliation(affiliation);
    if constexpr (PARTITION == ShenandoahFreeSetPartitionId::OldCollector) {
      result->end_preemptible_coalesce_and_fill();
    }
    assert(_heap->marking_context()->top_at_mark_start(result) == result->bottom(),
           "Newly established allocation region (%zu) must start with TAMS equal to bottom", result->index());
    shenandoah_assert_clear_above_top(result);
  }
  return result;
}

// Explicit instantiations for find_region_for_alloc.
template ShenandoahHeapRegion* ShenandoahFreeSet::find_region_for_alloc<ShenandoahFreeSetPartitionId::Mutator>(size_t, bool&);
template ShenandoahHeapRegion* ShenandoahFreeSet::find_region_for_alloc<ShenandoahFreeSetPartitionId::Collector>(size_t, bool&);
template ShenandoahHeapRegion* ShenandoahFreeSet::find_region_for_alloc<ShenandoahFreeSetPartitionId::OldCollector>(size_t, bool&);

ShenandoahHeapRegion* ShenandoahFreeSet::steal_from_mutator(ShenandoahFreeSetPartitionId target_partition,
                                                            ShenandoahAllocRequest& req) {
  shenandoah_assert_heaplocked();
  assert(target_partition != ShenandoahFreeSetPartitionId::Mutator, "Cannot steal from self");

  if (_partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::Mutator) == 0) {
    return nullptr;
  }

  ShenandoahRightLeftIterator iterator(&_partitions, ShenandoahFreeSetPartitionId::Mutator, true);
  for (idx_t idx = iterator.current(); iterator.has_next(); idx = iterator.next()) {
    ShenandoahHeapRegion* r = _heap->get_region(idx);
    if (can_allocate_from(r)) {
      if (req.is_old()) {
        if (!flip_to_old_gc(r)) {
          continue;
        }
      } else {
        flip_to_gc(r);
      }
      log_debug(gc, free)("Flipped region %zu to gc for request: " PTR_FORMAT, idx, p2i(&req));

      r->try_recycle_under_lock();
      assert(r->is_empty(), "Must be empty");
      ShenandoahAffiliation aff = (target_partition == ShenandoahFreeSetPartitionId::OldCollector)
                            ? OLD_GENERATION : YOUNG_GENERATION;
      r->set_affiliation(aff);
      if (r->is_old()) {
        r->end_preemptible_coalesce_and_fill();
      }
      return r;
    }
  }
  return nullptr;
}

idx_t ShenandoahRegionPartitions::leftmost(ShenandoahFreeSetPartitionId which_partition) const {
  assert (which_partition < NumPartitions, "selected free partition must be valid");
  idx_t idx = _leftmosts[int(which_partition)];
  if (idx >= _max) {
    return _max;
  } else {
    // Cannot assert that membership[which_partition.is_set(idx) because this helper method may be used
    // to query the original value of leftmost when leftmost must be adjusted because the interval representing
    // which_partition is shrinking after the region that used to be leftmost is retired.
    return idx;
  }
}

idx_t ShenandoahRegionPartitions::rightmost(ShenandoahFreeSetPartitionId which_partition) const {
  assert (which_partition < NumPartitions, "selected free partition must be valid");
  idx_t idx = _rightmosts[int(which_partition)];
  // Cannot assert that membership[which_partition.is_set(idx) because this helper method may be used
  // to query the original value of leftmost when leftmost must be adjusted because the interval representing
  // which_partition is shrinking after the region that used to be leftmost is retired.
  return idx;
}

void ShenandoahRegionPartitions::initialize_old_collector() {
  _capacity[int(ShenandoahFreeSetPartitionId::OldCollector)] = 0;
  _region_counts[int(ShenandoahFreeSetPartitionId::OldCollector)] = 0;
  _empty_region_counts[int(ShenandoahFreeSetPartitionId::OldCollector)] = 0;
}

void ShenandoahRegionPartitions::make_all_regions_unavailable() {
  shenandoah_assert_heaplocked_or_safepoint();
  for (size_t partition_id = 0; partition_id < IntNumPartitions; partition_id++) {
    _membership[partition_id].clear_all();
    _leftmosts[partition_id] = _max;
    _rightmosts[partition_id] = -1;
    _leftmosts_empty[partition_id] = _max;
    _rightmosts_empty[partition_id] = -1;
    _capacity[partition_id] = 0;
    _region_counts[partition_id] = 0;
    _empty_region_counts[partition_id] = 0;
    _used[partition_id] = 0;
    _humongous_waste[partition_id] = 0;
    _available[partition_id] = 0;
  }
}

void ShenandoahRegionPartitions::establish_mutator_intervals(idx_t mutator_leftmost, idx_t mutator_rightmost,
                                                             idx_t mutator_leftmost_empty, idx_t mutator_rightmost_empty,
                                                             size_t total_mutator_regions, size_t empty_mutator_regions,
                                                             size_t mutator_region_count, size_t mutator_used,
                                                             size_t mutator_humongous_waste_bytes) {
  shenandoah_assert_heaplocked();

  _leftmosts[int(ShenandoahFreeSetPartitionId::Mutator)] = mutator_leftmost;
  _rightmosts[int(ShenandoahFreeSetPartitionId::Mutator)] = mutator_rightmost;
  _leftmosts_empty[int(ShenandoahFreeSetPartitionId::Mutator)] = mutator_leftmost_empty;
  _rightmosts_empty[int(ShenandoahFreeSetPartitionId::Mutator)] = mutator_rightmost_empty;
  _region_counts[int(ShenandoahFreeSetPartitionId::Mutator)] = mutator_region_count;
  _used[int(ShenandoahFreeSetPartitionId::Mutator)] = mutator_used;
  _capacity[int(ShenandoahFreeSetPartitionId::Mutator)] = total_mutator_regions * _region_size_bytes;
  _humongous_waste[int(ShenandoahFreeSetPartitionId::Mutator)] = mutator_humongous_waste_bytes;
  _available[int(ShenandoahFreeSetPartitionId::Mutator)] =
    _capacity[int(ShenandoahFreeSetPartitionId::Mutator)] - _used[int(ShenandoahFreeSetPartitionId::Mutator)];
  _empty_region_counts[int(ShenandoahFreeSetPartitionId::Mutator)] = empty_mutator_regions;

  _leftmosts[int(ShenandoahFreeSetPartitionId::Collector)] = _max;
  _rightmosts[int(ShenandoahFreeSetPartitionId::Collector)] = -1;
  _leftmosts_empty[int(ShenandoahFreeSetPartitionId::Collector)] = _max;
  _rightmosts_empty[int(ShenandoahFreeSetPartitionId::Collector)] = -1;
  _region_counts[int(ShenandoahFreeSetPartitionId::Collector)] = 0;
  _used[int(ShenandoahFreeSetPartitionId::Collector)] = 0;
  _capacity[int(ShenandoahFreeSetPartitionId::Collector)] = 0;
  _humongous_waste[int(ShenandoahFreeSetPartitionId::Collector)] = 0;
  _available[int(ShenandoahFreeSetPartitionId::Collector)] = 0;
  _empty_region_counts[int(ShenandoahFreeSetPartitionId::Collector)] = 0;
}

void ShenandoahRegionPartitions::establish_old_collector_intervals(idx_t old_collector_leftmost,
                                                                   idx_t old_collector_rightmost,
                                                                   idx_t old_collector_leftmost_empty,
                                                                   idx_t old_collector_rightmost_empty,
                                                                   size_t total_old_collector_region_count,
                                                                   size_t old_collector_empty, size_t old_collector_regions,
                                                                   size_t old_collector_used,
                                                                   size_t old_collector_humongous_waste_bytes) {
  shenandoah_assert_heaplocked();

  _leftmosts[int(ShenandoahFreeSetPartitionId::OldCollector)] = old_collector_leftmost;
  _rightmosts[int(ShenandoahFreeSetPartitionId::OldCollector)] = old_collector_rightmost;
  _leftmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)] = old_collector_leftmost_empty;
  _rightmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)] = old_collector_rightmost_empty;

  _region_counts[int(ShenandoahFreeSetPartitionId::OldCollector)] = old_collector_regions;
  _used[int(ShenandoahFreeSetPartitionId::OldCollector)] = old_collector_used;
  _capacity[int(ShenandoahFreeSetPartitionId::OldCollector)] = total_old_collector_region_count * _region_size_bytes;
  _humongous_waste[int(ShenandoahFreeSetPartitionId::OldCollector)] = old_collector_humongous_waste_bytes;
  _available[int(ShenandoahFreeSetPartitionId::OldCollector)] =
    _capacity[int(ShenandoahFreeSetPartitionId::OldCollector)] - _used[int(ShenandoahFreeSetPartitionId::OldCollector)];

  _empty_region_counts[int(ShenandoahFreeSetPartitionId::OldCollector)] = old_collector_empty;
}

void ShenandoahRegionPartitions::increase_used(ShenandoahFreeSetPartitionId which_partition, size_t bytes) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "Partition must be valid");
  _used[int(which_partition)] += bytes;
  _available[int(which_partition)] -= bytes;
  assert (_used[int(which_partition)] <= _capacity[int(which_partition)],
          "Must not use (%zu) more than capacity (%zu) after increase by %zu",
          _used[int(which_partition)], _capacity[int(which_partition)], bytes);
}

void ShenandoahRegionPartitions::decrease_used(ShenandoahFreeSetPartitionId which_partition, size_t bytes) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "Partition must be valid");
  assert (_used[int(which_partition)] >= bytes, "Must not use less than zero after decrease");
  _used[int(which_partition)] -= bytes;
  _available[int(which_partition)] += bytes;
}

void ShenandoahRegionPartitions::increase_humongous_waste(ShenandoahFreeSetPartitionId which_partition, size_t bytes) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "Partition must be valid");
  _humongous_waste[int(which_partition)] += bytes;
}

void ShenandoahRegionPartitions::decrease_humongous_waste(ShenandoahFreeSetPartitionId which_partition, size_t bytes) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "Partition must be valid");
  assert(_humongous_waste[int(which_partition)] >= bytes, "Cannot decrease waste beyond what is there");
  _humongous_waste[int(which_partition)] -= bytes;
}

size_t ShenandoahRegionPartitions::get_humongous_waste(ShenandoahFreeSetPartitionId which_partition) {
  assert (which_partition < NumPartitions, "Partition must be valid");
  return _humongous_waste[int(which_partition)];
}

void ShenandoahRegionPartitions::set_capacity_of(ShenandoahFreeSetPartitionId which_partition, size_t value) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "selected free set must be valid");
  _capacity[int(which_partition)] = value;
  _available[int(which_partition)] = value - _used[int(which_partition)];
}

void ShenandoahRegionPartitions::set_used_by(ShenandoahFreeSetPartitionId which_partition, size_t value) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "selected free set must be valid");
  _used[int(which_partition)] = value;
  _available[int(which_partition)] = _capacity[int(which_partition)] - value;
}


void ShenandoahRegionPartitions::increase_capacity(ShenandoahFreeSetPartitionId which_partition, size_t bytes) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "Partition must be valid");
  _capacity[int(which_partition)] += bytes;
  _available[int(which_partition)] += bytes;
}

void ShenandoahRegionPartitions::transfer_used_capacity_from_to(ShenandoahFreeSetPartitionId from_partition,
                                                                ShenandoahFreeSetPartitionId to_partition, size_t regions) {
  shenandoah_assert_heaplocked();
  size_t bytes = regions * ShenandoahHeapRegion::region_size_bytes();
  assert (from_partition < NumPartitions, "Partition must be valid");
  assert (to_partition < NumPartitions, "Partition must be valid");
  assert(_capacity[int(from_partition)] >= bytes, "Cannot remove more capacity bytes than are present");
  assert(_used[int(from_partition)] >= bytes, "Cannot transfer used bytes that are not used");

  // available is unaffected by transfer
  _capacity[int(from_partition)] -= bytes;
  _used[int(from_partition)] -= bytes;
  _capacity[int(to_partition)] += bytes;
  _used[int(to_partition)] += bytes;
}

void ShenandoahRegionPartitions::decrease_capacity(ShenandoahFreeSetPartitionId which_partition, size_t bytes) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "Partition must be valid");
  assert(_capacity[int(which_partition)] >= bytes, "Cannot remove more capacity bytes than are present");
  assert(_available[int(which_partition)] >= bytes, "Cannot shrink capacity unless capacity is unused");
  _capacity[int(which_partition)] -= bytes;
  _available[int(which_partition)] -= bytes;
}

void ShenandoahRegionPartitions::increase_available(ShenandoahFreeSetPartitionId which_partition, size_t bytes) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "Partition must be valid");
  _available[int(which_partition)] += bytes;
}

void ShenandoahRegionPartitions::decrease_available(ShenandoahFreeSetPartitionId which_partition, size_t bytes) {
  shenandoah_assert_heaplocked();
  assert (which_partition < NumPartitions, "Partition must be valid");
  assert(_available[int(which_partition)] >= bytes, "Cannot remove more available bytes than are present");
  _available[int(which_partition)] -= bytes;
}

size_t ShenandoahRegionPartitions::get_available(ShenandoahFreeSetPartitionId which_partition) {
  assert (which_partition < NumPartitions, "Partition must be valid");
  return _available[int(which_partition)];
}

void ShenandoahRegionPartitions::increase_region_counts(ShenandoahFreeSetPartitionId which_partition, size_t regions) {
  assert (which_partition < NumPartitions, "Partition must be valid");
  _region_counts[int(which_partition)] += regions;
}

void ShenandoahRegionPartitions::decrease_region_counts(ShenandoahFreeSetPartitionId which_partition, size_t regions) {
  assert (which_partition < NumPartitions, "Partition must be valid");
  assert(_region_counts[int(which_partition)] >= regions, "Cannot remove more regions than are present");
  _region_counts[int(which_partition)] -= regions;
}

void ShenandoahRegionPartitions::increase_empty_region_counts(ShenandoahFreeSetPartitionId which_partition, size_t regions) {
  assert (which_partition < NumPartitions, "Partition must be valid");
  _empty_region_counts[int(which_partition)] += regions;
}

void ShenandoahRegionPartitions::decrease_empty_region_counts(ShenandoahFreeSetPartitionId which_partition, size_t regions) {
  assert (which_partition < NumPartitions, "Partition must be valid");
  assert(_empty_region_counts[int(which_partition)] >= regions, "Cannot remove more regions than are present");
  _empty_region_counts[int(which_partition)] -= regions;
}

void ShenandoahRegionPartitions::one_region_is_no_longer_empty(ShenandoahFreeSetPartitionId partition) {
  assert (partition < NumPartitions, "Partition must be valid");
  decrease_empty_region_counts(partition, (size_t) 1);
}

// All members of partition between low_idx and high_idx inclusive have been removed.
void ShenandoahRegionPartitions::shrink_interval_if_range_modifies_either_boundary(
  ShenandoahFreeSetPartitionId partition, idx_t low_idx, idx_t high_idx, size_t num_regions) {

  assert((low_idx <= high_idx) && (low_idx >= 0) && (high_idx < _max),
         "Range must span legal index values: low_idx(%zd), high_idx(%zd), _max(%zd), num_regions(%zu)",
         low_idx, high_idx, _max, num_regions);
  size_t span = high_idx + 1 - low_idx;
  bool regions_are_contiguous = (span == num_regions);
  if (low_idx == leftmost(partition)) {
    assert (!_membership[int(partition)].is_set(low_idx), "Do not shrink interval if region not removed");
    if (high_idx + 1 == _max) {
      if (regions_are_contiguous) {
        _leftmosts[int(partition)] = _max;
      } else {
        _leftmosts[int(partition)] = find_index_of_next_available_region(partition, low_idx + 1);
      }
    } else {
      if (regions_are_contiguous) {
        _leftmosts[int(partition)] = find_index_of_next_available_region(partition, high_idx + 1);
      } else {
        _leftmosts[int(partition)] = find_index_of_next_available_region(partition, low_idx + 1);
      }
    }
    if (_leftmosts_empty[int(partition)] < _leftmosts[int(partition)]) {
      // This gets us closer to where we need to be; we'll scan further when leftmosts_empty is requested.
      _leftmosts_empty[int(partition)] = _leftmosts[int(partition)];
    }
  }
  if (high_idx == _rightmosts[int(partition)]) {
    assert (!_membership[int(partition)].is_set(high_idx), "Do not shrink interval if region not removed");
    if (low_idx == 0) {
      if (regions_are_contiguous) {
        _rightmosts[int(partition)] = -1;
      } else {
        _rightmosts[int(partition)] = find_index_of_previous_available_region(partition, high_idx - 1);
      }
    } else {
      if (regions_are_contiguous) {
        _rightmosts[int(partition)] = find_index_of_previous_available_region(partition, low_idx - 1);
      } else {
        _rightmosts[int(partition)] = find_index_of_previous_available_region(partition, high_idx - 1);
      }
    }
    if (_rightmosts_empty[int(partition)] > _rightmosts[int(partition)]) {
      // This gets us closer to where we need to be; we'll scan further when rightmosts_empty is requested.
      _rightmosts_empty[int(partition)] = _rightmosts[int(partition)];
    }
  }
  if (_leftmosts[int(partition)] > _rightmosts[int(partition)]) {
    _leftmosts[int(partition)] = _max;
    _rightmosts[int(partition)] = -1;
    _leftmosts_empty[int(partition)] = _max;
    _rightmosts_empty[int(partition)] = -1;
  }
}

void ShenandoahRegionPartitions::establish_interval(ShenandoahFreeSetPartitionId partition, idx_t low_idx,
                                                    idx_t high_idx, idx_t low_empty_idx, idx_t high_empty_idx) {
#ifdef ASSERT
  assert (partition < NumPartitions, "invalid partition");
  if (low_idx != max()) {
    assert((low_idx <= high_idx) && (low_idx >= 0) && (high_idx < _max), "Range must span legal index values");
    assert (in_free_set(partition, low_idx), "Must be in partition of established interval");
    assert (in_free_set(partition, high_idx), "Must be in partition of established interval");
  }
  if (low_empty_idx != max()) {
    ShenandoahHeapRegion* r = ShenandoahHeap::heap()->get_region(low_empty_idx);
    assert (in_free_set(partition, low_empty_idx) && (r->is_trash() || r->free() == _region_size_bytes),
            "Must be empty and in partition of established interval");
    r = ShenandoahHeap::heap()->get_region(high_empty_idx);
    assert (in_free_set(partition, high_empty_idx), "Must be in partition of established interval");
  }
#endif

  _leftmosts[int(partition)] = low_idx;
  _rightmosts[int(partition)] = high_idx;
  _leftmosts_empty[int(partition)] = low_empty_idx;
  _rightmosts_empty[int(partition)] = high_empty_idx;
}

inline void ShenandoahRegionPartitions::shrink_interval_if_boundary_modified(ShenandoahFreeSetPartitionId partition,
                                                                             idx_t idx) {
  shrink_interval_if_range_modifies_either_boundary(partition, idx, idx, 1);
}

// Some members of partition between low_idx and high_idx inclusive have been added.
void ShenandoahRegionPartitions::
expand_interval_if_range_modifies_either_boundary(ShenandoahFreeSetPartitionId partition, idx_t low_idx, idx_t high_idx,
                                                  idx_t low_empty_idx, idx_t high_empty_idx) {
  if (_leftmosts[int(partition)] > low_idx) {
    _leftmosts[int(partition)] = low_idx;
  }
  if (_rightmosts[int(partition)] < high_idx) {
    _rightmosts[int(partition)] = high_idx;
  }
  if (_leftmosts_empty[int(partition)] > low_empty_idx) {
    _leftmosts_empty[int(partition)] = low_empty_idx;
  }
  if (_rightmosts_empty[int(partition)] < high_empty_idx) {
    _rightmosts_empty[int(partition)] = high_empty_idx;
  }
}

void ShenandoahRegionPartitions::expand_interval_if_boundary_modified(ShenandoahFreeSetPartitionId partition,
                                                                      idx_t idx, size_t region_available) {
  if (_leftmosts[int(partition)] > idx) {
    _leftmosts[int(partition)] = idx;
  }
  if (_rightmosts[int(partition)] < idx) {
    _rightmosts[int(partition)] = idx;
  }
  if (region_available == _region_size_bytes) {
    if (_leftmosts_empty[int(partition)] > idx) {
      _leftmosts_empty[int(partition)] = idx;
    }
    if (_rightmosts_empty[int(partition)] < idx) {
      _rightmosts_empty[int(partition)] = idx;
    }
  }
}

void ShenandoahRegionPartitions::retire_range_from_partition(
  ShenandoahFreeSetPartitionId partition, idx_t low_idx, idx_t high_idx) {

  // Note: we may remove from free partition even if region is not entirely full, such as when available < PLAB::min_size()
  assert ((low_idx < _max) && (high_idx < _max), "Both indices are sane: %zu and %zu < %zu",
          low_idx, high_idx, _max);
  assert (partition < NumPartitions, "Cannot remove from free partitions if not already free");

  for (idx_t idx = low_idx; idx <= high_idx; idx++) {
#ifdef ASSERT
    ShenandoahHeapRegion* r = ShenandoahHeap::heap()->get_region(idx);
    assert (in_free_set(partition, idx), "Must be in partition to remove from partition");
    assert(r->is_empty_or_trash(), "Region must be empty or trash");
#endif
    _membership[int(partition)].clear_bit(idx);
  }
  size_t num_regions = high_idx + 1 - low_idx;
  decrease_region_counts(partition, num_regions);
  decrease_empty_region_counts(partition, num_regions);
  shrink_interval_if_range_modifies_either_boundary(partition, low_idx, high_idx, num_regions);
}

size_t ShenandoahRegionPartitions::retire_from_partition(ShenandoahFreeSetPartitionId partition,
                                                         idx_t idx, size_t used_bytes) {

  size_t waste_bytes = 0;
  // Note: we may remove from free partition even if region is not entirely full, such as when available < PLAB::min_size()
  assert (idx < _max, "index is sane: %zu < %zu", idx, _max);
  assert (partition < NumPartitions, "Cannot remove from free partitions if not already free");
  assert (in_free_set(partition, idx), "Must be in partition to remove from partition");

  if (used_bytes < _region_size_bytes) {
    // Count the alignment pad remnant of memory as used when we retire this region
    size_t fill_padding = _region_size_bytes - used_bytes;
    waste_bytes = fill_padding;
    increase_used(partition, fill_padding);
  }
  _membership[int(partition)].clear_bit(idx);
  decrease_region_counts(partition, 1);
  shrink_interval_if_boundary_modified(partition, idx);

  // This region is fully used, whether or not top() equals end().  It
  // is retired and no more memory will be allocated from within it.

  return waste_bytes;
}

void ShenandoahRegionPartitions::unretire_to_partition(ShenandoahHeapRegion* r, ShenandoahFreeSetPartitionId which_partition) {
  shenandoah_assert_heaplocked();
  make_free(r->index(), which_partition, r->free());
}

// The caller is responsible for increasing capacity and available and used in which_partition, and decreasing the
// same quantities for the original partition
void ShenandoahRegionPartitions::make_free(idx_t idx, ShenandoahFreeSetPartitionId which_partition, size_t available) {
  shenandoah_assert_heaplocked();
  assert (idx < _max, "index is sane: %zu < %zu", idx, _max);
  assert (membership(idx) == ShenandoahFreeSetPartitionId::NotFree, "Cannot make free if already free");
  assert (which_partition < NumPartitions, "selected free partition must be valid");
  assert (available <= _region_size_bytes, "Available cannot exceed region size");

  _membership[int(which_partition)].set_bit(idx);
  expand_interval_if_boundary_modified(which_partition, idx, available);
}

bool ShenandoahRegionPartitions::is_mutator_partition(ShenandoahFreeSetPartitionId p) {
  return (p == ShenandoahFreeSetPartitionId::Mutator);
}

bool ShenandoahRegionPartitions::is_young_collector_partition(ShenandoahFreeSetPartitionId p) {
  return (p == ShenandoahFreeSetPartitionId::Collector);
}

bool ShenandoahRegionPartitions::is_old_collector_partition(ShenandoahFreeSetPartitionId p) {
  return (p == ShenandoahFreeSetPartitionId::OldCollector);
}

bool ShenandoahRegionPartitions::available_implies_empty(size_t available_in_region) {
  return (available_in_region == _region_size_bytes);
}

// Do not adjust capacities, available, or used.  Return used delta.
size_t ShenandoahRegionPartitions::
move_from_partition_to_partition_with_deferred_accounting(idx_t idx, ShenandoahFreeSetPartitionId orig_partition,
                                                          ShenandoahFreeSetPartitionId new_partition, size_t available) {
  ShenandoahHeapRegion* r = ShenandoahHeap::heap()->get_region(idx);
  shenandoah_assert_heaplocked();
  assert (idx < _max, "index is sane: %zu < %zu", idx, _max);
  assert (orig_partition < NumPartitions, "Original partition must be valid");
  assert (new_partition < NumPartitions, "New partition must be valid");
  assert (available <= _region_size_bytes, "Available cannot exceed region size");
  assert (_membership[int(orig_partition)].is_set(idx), "Cannot move from partition unless in partition");
  assert ((r != nullptr) &&
          ((r->is_trash() && (available == _region_size_bytes)) ||
           (!r->was_early_recycled() && r->used() + available == _region_size_bytes) ||
           (r->was_early_recycled_with_fwd_table() && r->used_with_reserve<true>() + available == _region_size_bytes) ||
           (r->was_early_recycled_without_fwd_table() && r->used_with_reserve<false>() + available == _region_size_bytes)),
          "r: " PTR_FORMAT " (index: %zu), is_trash: %s, available: %zu, used: %zu, region_size: %zu\n"
          "   early_recycled_with_table: %s, used_with_reserve<true>: %zu\n"
          "   early_recycled_without_table: %s, used_with_reserve<false>: %zu",
          p2i(r), r->index(), r->is_trash()? "yes": "no", available, r->used(), _region_size_bytes,
          r->was_early_recycled_with_fwd_table()? "yes": "no", r->used_with_reserve<true>(),
          r->was_early_recycled_without_fwd_table()? "yes": "no", r->used_with_reserve<false>());

  // Expected transitions:
  //  During rebuild:         Mutator => Collector
  //                          Mutator empty => Collector
  //                          Mutator empty => OldCollector
  //  During flip_to_gc:      Mutator empty => Collector
  //                          Mutator empty => OldCollector
  // At start of update refs: Collector => Mutator
  //                          OldCollector Empty => Mutator
  assert ((is_mutator_partition(orig_partition) && is_young_collector_partition(new_partition)) ||
          (is_mutator_partition(orig_partition) &&
           available_implies_empty(available) && is_old_collector_partition(new_partition)) ||
          (is_young_collector_partition(orig_partition) && is_mutator_partition(new_partition)) ||
          (is_old_collector_partition(orig_partition)
           && available_implies_empty(available) && is_mutator_partition(new_partition)),
          "Unexpected movement between partitions, available: %zu, _region_size_bytes: %zu"
          ", orig_partition: %s, new_partition: %s",
          available, _region_size_bytes, partition_name(orig_partition), partition_name(new_partition));

  size_t used = _region_size_bytes - available;
  assert (_used[int(orig_partition)] >= used,
          "Orig partition used: %zu must exceed moved used: %zu within region %zd",
          _used[int(orig_partition)], used, idx);

  _membership[int(orig_partition)].clear_bit(idx);
  _membership[int(new_partition)].set_bit(idx);
  return used;
}

void ShenandoahRegionPartitions::move_from_partition_to_partition(idx_t idx, ShenandoahFreeSetPartitionId orig_partition,
                                                                  ShenandoahFreeSetPartitionId new_partition, size_t available) {
  size_t used = move_from_partition_to_partition_with_deferred_accounting(idx, orig_partition, new_partition, available);

  // We decreased used, which increases available, but then we decrease available by full region size below
  decrease_used(orig_partition, used);
  _region_counts[int(orig_partition)]--;
  _capacity[int(orig_partition)] -= _region_size_bytes;
  _available[int(orig_partition)] -= _region_size_bytes;
  shrink_interval_if_boundary_modified(orig_partition, idx);

  _capacity[int(new_partition)] += _region_size_bytes;
  _available[int(new_partition)] += _region_size_bytes;
  _region_counts[int(new_partition)]++;

  // We increased availableby full region size above, but decrease it by used within this region now.
  increase_used(new_partition, used);
  expand_interval_if_boundary_modified(new_partition, idx, available);

  if (available == _region_size_bytes) {
    _empty_region_counts[int(orig_partition)]--;
    _empty_region_counts[int(new_partition)]++;
  }
}

const char* ShenandoahRegionPartitions::partition_membership_name(idx_t idx) const {
  return partition_name(membership(idx));
}

#ifdef ASSERT
inline bool ShenandoahRegionPartitions::partition_id_matches(idx_t idx, ShenandoahFreeSetPartitionId test_partition) const {
  assert (idx < _max, "index is sane: %zu < %zu", idx, _max);
  assert (test_partition < ShenandoahFreeSetPartitionId::NotFree, "must be a valid partition");

  return membership(idx) == test_partition;
}
#endif

bool ShenandoahRegionPartitions::is_empty(ShenandoahFreeSetPartitionId which_partition) const {
  assert (which_partition < NumPartitions, "selected free partition must be valid");
  return (leftmost(which_partition) > rightmost(which_partition));
}

idx_t ShenandoahRegionPartitions::find_index_of_next_available_region(
  ShenandoahFreeSetPartitionId which_partition, idx_t start_index) const {
  idx_t rightmost_idx = rightmost(which_partition);
  idx_t leftmost_idx = leftmost(which_partition);
  if ((rightmost_idx < leftmost_idx) || (start_index > rightmost_idx)) return _max;
  if (start_index < leftmost_idx) {
    start_index = leftmost_idx;
  }
  idx_t result = _membership[int(which_partition)].find_first_set_bit(start_index, rightmost_idx + 1);
  if (result > rightmost_idx) {
    result = _max;
  }
  assert (result >= start_index, "Requires progress");
  return result;
}

idx_t ShenandoahRegionPartitions::find_index_of_previous_available_region(
  ShenandoahFreeSetPartitionId which_partition, idx_t last_index) const {
  idx_t rightmost_idx = rightmost(which_partition);
  idx_t leftmost_idx = leftmost(which_partition);
  // if (leftmost_idx == max) then (last_index < leftmost_idx)
  if (last_index < leftmost_idx) return -1;
  if (last_index > rightmost_idx) {
    last_index = rightmost_idx;
  }
  idx_t result = _membership[int(which_partition)].find_last_set_bit(-1, last_index);
  if (result < leftmost_idx) {
    result = -1;
  }
  assert (result <= last_index, "Requires progress");
  return result;
}

inline idx_t ShenandoahRegionPartitions::find_index_of_next_available_cluster_of_regions(
  ShenandoahFreeSetPartitionId which_partition, idx_t start_index, size_t cluster_size) const {
  idx_t rightmost_idx = rightmost(which_partition);
  idx_t leftmost_idx = leftmost(which_partition);
  if ((rightmost_idx < leftmost_idx) || (start_index > rightmost_idx)) return _max;
  idx_t result =
    _membership[int(which_partition)].find_first_consecutive_set_bits(start_index, rightmost_idx + 1, cluster_size);
  if (result > rightmost_idx) {
    result = _max;
  }
  assert (result >= start_index, "Requires progress");
  return result;
}

inline idx_t ShenandoahRegionPartitions::find_index_of_previous_available_cluster_of_regions(
  ShenandoahFreeSetPartitionId which_partition, idx_t last_index, size_t cluster_size) const {
  idx_t leftmost_idx = leftmost(which_partition);
  // if (leftmost_idx == max) then (last_index < leftmost_idx)
  if (last_index < leftmost_idx) return -1;
  idx_t result = _membership[int(which_partition)].find_last_consecutive_set_bits(leftmost_idx - 1, last_index, cluster_size);
  if (result <= leftmost_idx) {
    result = -1;
  }
  assert (result <= last_index, "Requires progress");
  return result;
}

idx_t ShenandoahRegionPartitions::leftmost_empty(ShenandoahFreeSetPartitionId which_partition) {
  assert (which_partition < NumPartitions, "selected free partition must be valid");
  idx_t max_regions = _max;
  if (_leftmosts_empty[int(which_partition)] == _max) {
    return _max;
  }
  for (idx_t idx = find_index_of_next_available_region(which_partition, _leftmosts_empty[int(which_partition)]);
       idx < max_regions; ) {
    assert(in_free_set(which_partition, idx), "Boundaries or find_last_set_bit failed: %zd", idx);
    if (_free_set->alloc_capacity(idx) == _region_size_bytes) {
      _leftmosts_empty[int(which_partition)] = idx;
      return idx;
    }
    idx = find_index_of_next_available_region(which_partition, idx + 1);
  }
  _leftmosts_empty[int(which_partition)] = _max;
  _rightmosts_empty[int(which_partition)] = -1;
  return _max;
}

idx_t ShenandoahRegionPartitions::rightmost_empty(ShenandoahFreeSetPartitionId which_partition) {
  assert (which_partition < NumPartitions, "selected free partition must be valid");
  if (_rightmosts_empty[int(which_partition)] < 0) {
    return -1;
  }
  for (idx_t idx = find_index_of_previous_available_region(which_partition, _rightmosts_empty[int(which_partition)]);
       idx >= 0; ) {
    assert(in_free_set(which_partition, idx), "Boundaries or find_last_set_bit failed: %zd", idx);
    if (_free_set->alloc_capacity(idx) == _region_size_bytes) {
      _rightmosts_empty[int(which_partition)] = idx;
      return idx;
    }
    idx = find_index_of_previous_available_region(which_partition, idx - 1);
  }
  _leftmosts_empty[int(which_partition)] = _max;
  _rightmosts_empty[int(which_partition)] = -1;
  return -1;
}


#ifdef ASSERT
void ShenandoahRegionPartitions::assert_bounds() {

  size_t capacities[UIntNumPartitions];
  size_t used[UIntNumPartitions];
  size_t regions[UIntNumPartitions];
  size_t humongous_waste[UIntNumPartitions];

  // We don't know whether young retired regions belonged to Mutator or Collector before they were retired.
  // We just tally the total, and divide it to make matches work if possible.
  size_t young_retired_regions = 0;
  size_t young_retired_used = 0;
  size_t young_retired_capacity = 0;
  size_t young_humongous_waste = 0;

  idx_t leftmosts[UIntNumPartitions];
  idx_t rightmosts[UIntNumPartitions];
  idx_t empty_leftmosts[UIntNumPartitions];
  idx_t empty_rightmosts[UIntNumPartitions];

  for (uint i = 0; i < UIntNumPartitions; i++) {
    leftmosts[i] = _max;
    empty_leftmosts[i] = _max;
    rightmosts[i] = -1;
    empty_rightmosts[i] = -1;
    capacities[i] = 0;
    used[i] = 0;
    regions[i] = 0;
    humongous_waste[i] = 0;
  }

  size_t early_recycled_region_capacity = 0;
  bool allocating_early;
  if (_free_set->allocating_from_early_recycled_regions()) {
    allocating_early = true;
    // Note that this total ignores the total early-recycled no-table regions that are "on the bench", the ones
    // that were prepared but have not yet been made active.  Once a region is made active, it is counted as part
    // of the early_recycled_no_table_capacity() until it is retired, at which time it becomes part of the
    // early_recycled_no_table_retired_capacity().
    early_recycled_region_capacity = (_free_set->early_recycled_retired_capacity() +_free_set->early_recycled_tlab_capacity() + 
                                      _free_set->early_recycled_shared_alloc_capacity() +
                                      _free_set->early_recycled_no_table_benched_capacity() +
                                      _free_set->early_recycled_no_table_capacity() +
                                      _free_set->early_recycled_no_table_retired_capacity());
#undef KELVIN_DEBUG_BOUNDS
#ifdef KELVIN_DEBUG_BOUNDS
    log_info(gc)("allocating from early recycled in assert_bounds, early_recycled_capacity: %zu", early_recycled_region_capacity);
    log_info(gc)(" retired_capacity: %zu, tlab_capacity: %zu, shared_capacity: %zu, "
                 "no_table_capacity: %zu, no_table_retired_capacity: %zu",
                 _free_set->early_recycled_retired_capacity(), _free_set->early_recycled_tlab_capacity(),
                 _free_set->early_recycled_shared_alloc_capacity(), _free_set->early_recycled_no_table_capacity(),
                 _free_set->early_recycled_no_table_retired_capacity());
#endif
  } else {
    allocating_early = false;
  }

  size_t early_recycled_tally_capacity = 0;
  size_t early_recycled_tally_used = 0;

  for (idx_t i = 0; i < _max; i++) {
    ShenandoahFreeSetPartitionId partition = membership(i);
    size_t alloc_capacity = _free_set->alloc_capacity(i);
#ifdef KELVIN_DEBUG_BOUNDS
    log_info(gc)("Region %zu in partition %s has alloc capacity %zu", (size_t) i, partition_name(partition), alloc_capacity);
#endif
    switch (partition) {
      case ShenandoahFreeSetPartitionId::NotFree:
      {
        ShenandoahHeapRegion* r = ShenandoahHeap::heap()->get_region(i);
        // An early recycled region with no forward table may appear to be empty, so allow cset region to fail the assert test.
        assert(r->is_cset() || (alloc_capacity != _region_size_bytes), "Should not be retired if empty");
        if (r->is_humongous()) {
          // A humongous NotFree region is never early recycled.  If the humongous region had become unreachable, it would
          // have been reclaimed as immediate garbage.
          if (r->is_old()) {
            regions[int(ShenandoahFreeSetPartitionId::OldCollector)]++;
            used[int(ShenandoahFreeSetPartitionId::OldCollector)] += _region_size_bytes;
            capacities[int(ShenandoahFreeSetPartitionId::OldCollector)] += _region_size_bytes;
            humongous_waste[int(ShenandoahFreeSetPartitionId::OldCollector)] += alloc_capacity;
          } else {
            assert(r->is_young(), "Must be young if not old");
            young_retired_regions++;
            // Count entire region as used even if there is some waste.
            young_retired_used += _region_size_bytes;
            young_retired_capacity += _region_size_bytes;
            young_humongous_waste += alloc_capacity;
          }
        } else {
          // Note that early recycled regions are in the cset.
          assert(r->is_cset() || (alloc_capacity < PLAB::min_size() * HeapWordSize),
                 "Expect retired remnant size to be smaller than min plab size");

          // The only difference between was_early_recycled() and not so, is that we use original_affiliation() rather
          // than affiliation.  Maybe we should refactor this code to simplify.

          if (r->was_early_recycled()) {
            alloc_capacity = 0;
            if (r->original_affiliation() == ShenandoahAffiliation::YOUNG_GENERATION) {
              young_retired_regions++;
              young_retired_used += _region_size_bytes;
              young_retired_capacity += _region_size_bytes;
            } else {
              assert(r->original_affiliation() == ShenandoahAffiliation::OLD_GENERATION,
                     "early-recycled regions should be young or old");
              regions[int(ShenandoahFreeSetPartitionId::OldCollector)]++;
              used[int(ShenandoahFreeSetPartitionId::OldCollector)] += _region_size_bytes;
              capacities[int(ShenandoahFreeSetPartitionId::OldCollector)] += _region_size_bytes;
            }
            break;
          }
          // This NotFree region was not early recycled, so it is retired by the partition allocator, or it was Abandoned
          // during early-recycle evacuation. None of its memory is allocatable now.
          alloc_capacity = 0;
          if (r->is_old()) {
            regions[int(ShenandoahFreeSetPartitionId::OldCollector)]++;
            used[int(ShenandoahFreeSetPartitionId::OldCollector)] += _region_size_bytes - alloc_capacity;
            capacities[int(ShenandoahFreeSetPartitionId::OldCollector)] += _region_size_bytes;
          } else {
#define KELVIN_DIAGNOSTICS
#ifdef KELVIN_DIAGNOSTICS
            assert(r->is_young(),
                   "Young if not old for region %zu, is_old: %s, is_young: %s, allocating_early: %s, was recycled early: %s",
                   r->index(), r->is_old()? "yes": "no", r->is_young()? "yes": "no", allocating_early? "yes": "no",
                   r->was_early_recycled()? "yes": "no");
#endif
            assert(r->is_young(), "Must be young if not old");
            young_retired_regions++;
            young_retired_used += _region_size_bytes - alloc_capacity;
            young_retired_capacity += _region_size_bytes;
          }
        }
      }
      break;

      case ShenandoahFreeSetPartitionId::Mutator:
      case ShenandoahFreeSetPartitionId::Collector:
      case ShenandoahFreeSetPartitionId::OldCollector:
      {
        ShenandoahHeapRegion* r = ShenandoahHeap::heap()->get_region(i);
        assert(alloc_capacity > 0, "free regions must have allocation capacity");
        assert(!r->was_early_recycled(), "Sanity");
        bool is_empty = (alloc_capacity == _region_size_bytes);
        regions[int(partition)]++;
        used[int(partition)] += _region_size_bytes - alloc_capacity;
        capacities[int(partition)] += _region_size_bytes;
        if (i < leftmosts[int(partition)]) {
          leftmosts[int(partition)] = i;
        }
        if (is_empty && (i < empty_leftmosts[int(partition)])) {
          empty_leftmosts[int(partition)] = i;
        }
        if (i > rightmosts[int(partition)]) {
          rightmosts[int(partition)] = i;
        }
        if (is_empty && (i > empty_rightmosts[int(partition)])) {
          empty_rightmosts[int(partition)] = i;
        }
        break;
      }

      default:
        ShouldNotReachHere();
    }
  }

#ifdef KELVIN_DEPRECATE
  if (allocating_early) {
    assert(early_recycled_tally_capacity == early_recycled_region_capacity,
           "Tally (%zu) should match early-recycled stats (%zu)", early_recycled_tally_capacity, early_recycled_region_capacity);

    assert(early_recycled_tally_used <= early_recycled_tally_capacity, "Cannot use more than capacity");
    assert(early_recycled_tally_used == _free_set->early_recycled_retired_used() +
           _free_set->early_recycled_tlab_used() + _free_set->early_recycled_shared_alloc_used() +
           _free_set->early_recycled_no_table_benched_used() +
           _free_set->early_recycled_no_table_used() + _free_set->early_recycled_no_table_retired_used(),
           "Tally (%zu) should match early-recycled stats (%zu + %zu + %zu + %zu + %zu + %zu)",
           early_recycled_tally_used, _free_set->early_recycled_retired_used(),
           _free_set->early_recycled_tlab_used(), _free_set->early_recycled_shared_alloc_used(),
           _free_set->early_recycled_no_table_benched_used(),
           _free_set->early_recycled_no_table_used(), _free_set->early_recycled_no_table_retired_used());
  }
#endif

  // Performance invariants. Failing these would not break the free partition, but performance would suffer.
  assert (leftmost(ShenandoahFreeSetPartitionId::Mutator) <= _max,
          "leftmost in bounds: %zd < %zd", leftmost(ShenandoahFreeSetPartitionId::Mutator),  _max);
  assert (rightmost(ShenandoahFreeSetPartitionId::Mutator) < _max,
          "rightmost in bounds: %zd < %zd", rightmost(ShenandoahFreeSetPartitionId::Mutator),  _max);

  assert (leftmost(ShenandoahFreeSetPartitionId::Mutator) == _max
          || partition_id_matches(leftmost(ShenandoahFreeSetPartitionId::Mutator), ShenandoahFreeSetPartitionId::Mutator),
          "leftmost region should be free: %zd",  leftmost(ShenandoahFreeSetPartitionId::Mutator));
  assert (leftmost(ShenandoahFreeSetPartitionId::Mutator) == _max
          || partition_id_matches(rightmost(ShenandoahFreeSetPartitionId::Mutator), ShenandoahFreeSetPartitionId::Mutator),
          "rightmost region should be free: %zd", rightmost(ShenandoahFreeSetPartitionId::Mutator));

  // If Mutator partition is empty, leftmosts will both equal max, rightmosts will both equal zero.
  // Likewise for empty region partitions.
  idx_t beg_off = leftmosts[int(ShenandoahFreeSetPartitionId::Mutator)];
  idx_t end_off = rightmosts[int(ShenandoahFreeSetPartitionId::Mutator)];
  assert (beg_off >= leftmost(ShenandoahFreeSetPartitionId::Mutator),
          "Mutator free region before the leftmost: %zd, bound %zd",
          beg_off, leftmost(ShenandoahFreeSetPartitionId::Mutator));
  assert (end_off <= rightmost(ShenandoahFreeSetPartitionId::Mutator),
          "Mutator free region past the rightmost: %zd, bound %zd",
          end_off, rightmost(ShenandoahFreeSetPartitionId::Mutator));

  beg_off = empty_leftmosts[int(ShenandoahFreeSetPartitionId::Mutator)];
  end_off = empty_rightmosts[int(ShenandoahFreeSetPartitionId::Mutator)];
  assert (beg_off >= _leftmosts_empty[int(ShenandoahFreeSetPartitionId::Mutator)],
          "free empty region (%zd) before the leftmost bound %zd",
          beg_off, _leftmosts_empty[int(ShenandoahFreeSetPartitionId::Mutator)]);
  assert (end_off <= _rightmosts_empty[int(ShenandoahFreeSetPartitionId::Mutator)],
          "free empty region (%zd) past the rightmost bound %zd",
          end_off, _rightmosts_empty[int(ShenandoahFreeSetPartitionId::Mutator)]);

  // Performance invariants. Failing these would not break the free partition, but performance would suffer.
  assert (leftmost(ShenandoahFreeSetPartitionId::Collector) <= _max, "leftmost in bounds: %zd < %zd",
          leftmost(ShenandoahFreeSetPartitionId::Collector),  _max);
  assert (rightmost(ShenandoahFreeSetPartitionId::Collector) < _max, "rightmost in bounds: %zd < %zd",
          rightmost(ShenandoahFreeSetPartitionId::Collector),  _max);

  assert (leftmost(ShenandoahFreeSetPartitionId::Collector) == _max
          || partition_id_matches(leftmost(ShenandoahFreeSetPartitionId::Collector), ShenandoahFreeSetPartitionId::Collector),
          "Collector leftmost region should be free: %zd",  leftmost(ShenandoahFreeSetPartitionId::Collector));
  assert (leftmost(ShenandoahFreeSetPartitionId::Collector) == _max
          || partition_id_matches(rightmost(ShenandoahFreeSetPartitionId::Collector), ShenandoahFreeSetPartitionId::Collector),
          "Collector rightmost region should be free: %zd", rightmost(ShenandoahFreeSetPartitionId::Collector));

  // If Collector partition is empty, leftmosts will both equal max, rightmosts will both equal zero.
  // Likewise for empty region partitions.
  beg_off = leftmosts[int(ShenandoahFreeSetPartitionId::Collector)];
  end_off = rightmosts[int(ShenandoahFreeSetPartitionId::Collector)];
  assert (beg_off >= leftmost(ShenandoahFreeSetPartitionId::Collector),
          "Collector free region before the leftmost: %zd, bound %zd",
          beg_off, leftmost(ShenandoahFreeSetPartitionId::Collector));
  assert (end_off <= rightmost(ShenandoahFreeSetPartitionId::Collector),
          "Collector free region past the rightmost: %zd, bound %zd",
          end_off, rightmost(ShenandoahFreeSetPartitionId::Collector));

  beg_off = empty_leftmosts[int(ShenandoahFreeSetPartitionId::Collector)];
  end_off = empty_rightmosts[int(ShenandoahFreeSetPartitionId::Collector)];
  assert (beg_off >= _leftmosts_empty[int(ShenandoahFreeSetPartitionId::Collector)],
          "Collector free empty region before the leftmost: %zd, bound %zd",
          beg_off, _leftmosts_empty[int(ShenandoahFreeSetPartitionId::Collector)]);
  assert (end_off <= _rightmosts_empty[int(ShenandoahFreeSetPartitionId::Collector)],
          "Collector free empty region past the rightmost: %zd, bound %zd",
          end_off, _rightmosts_empty[int(ShenandoahFreeSetPartitionId::Collector)]);

  // Performance invariants. Failing these would not break the free partition, but performance would suffer.
  assert (leftmost(ShenandoahFreeSetPartitionId::OldCollector) <= _max, "OldCollector leftmost in bounds: %zd < %zd",
          leftmost(ShenandoahFreeSetPartitionId::OldCollector),  _max);
  assert (rightmost(ShenandoahFreeSetPartitionId::OldCollector) < _max, "OldCollector rightmost in bounds: %zd < %zd",
          rightmost(ShenandoahFreeSetPartitionId::OldCollector),  _max);

  assert (leftmost(ShenandoahFreeSetPartitionId::OldCollector) == _max
          || partition_id_matches(leftmost(ShenandoahFreeSetPartitionId::OldCollector),
                                  ShenandoahFreeSetPartitionId::OldCollector),
          "OldCollector leftmost region should be free: %zd",  leftmost(ShenandoahFreeSetPartitionId::OldCollector));
  assert (leftmost(ShenandoahFreeSetPartitionId::OldCollector) == _max
          || partition_id_matches(rightmost(ShenandoahFreeSetPartitionId::OldCollector),
                                  ShenandoahFreeSetPartitionId::OldCollector),
          "OldCollector rightmost region should be free: %zd", rightmost(ShenandoahFreeSetPartitionId::OldCollector));

  // Concurrent recycling of trash recycles a region (changing its state from is_trash to is_empty without the heap lock),

  // If OldCollector partition is empty, leftmosts will both equal max, rightmosts will both equal zero.
  // Likewise for empty region partitions.
  beg_off = leftmosts[int(ShenandoahFreeSetPartitionId::OldCollector)];
  end_off = rightmosts[int(ShenandoahFreeSetPartitionId::OldCollector)];
  assert (beg_off >= leftmost(ShenandoahFreeSetPartitionId::OldCollector), "free regions before the leftmost: %zd, bound %zd",
          beg_off, leftmost(ShenandoahFreeSetPartitionId::OldCollector));
  assert (end_off <= rightmost(ShenandoahFreeSetPartitionId::OldCollector), "free regions past the rightmost: %zd, bound %zd",
          end_off, rightmost(ShenandoahFreeSetPartitionId::OldCollector));

  beg_off = empty_leftmosts[int(ShenandoahFreeSetPartitionId::OldCollector)];
  end_off = empty_rightmosts[int(ShenandoahFreeSetPartitionId::OldCollector)];
  assert (beg_off >= _leftmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)],
          "free empty region (%zd) before the leftmost bound %zd, region %s trash",
          beg_off, _leftmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)],
          ((beg_off >= _max)? "out of bounds is not":
           (ShenandoahHeap::heap()->get_region(_leftmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)])->is_trash()?
            "is": "is not")));
  assert (end_off <= _rightmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)],
          "free empty region (%zd) past the rightmost bound %zd, region %s trash",
          end_off, _rightmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)],
          ((end_off < 0)? "out of bounds is not" :
           (ShenandoahHeap::heap()->get_region(_rightmosts_empty[int(ShenandoahFreeSetPartitionId::OldCollector)])->is_trash()?
            "is": "is not")));

  // Early recycled regions are not seen as young_retired_regions so we do not assert relationships between them.
  assert(young_retired_capacity == young_retired_used, "All retired regions are full used");

  assert(capacities[int(ShenandoahFreeSetPartitionId::OldCollector)]
         == _capacity[int(ShenandoahFreeSetPartitionId::OldCollector)], "Old collector capacities must match (%zu != %zu)",
         capacities[int(ShenandoahFreeSetPartitionId::OldCollector)],
         _capacity[int(ShenandoahFreeSetPartitionId::OldCollector)]);
  assert(used[int(ShenandoahFreeSetPartitionId::OldCollector)]
         == _used[int(ShenandoahFreeSetPartitionId::OldCollector)], "Old collector used must match");
  assert(regions[int(ShenandoahFreeSetPartitionId::OldCollector)]
         == _capacity[int(ShenandoahFreeSetPartitionId::OldCollector)] / _region_size_bytes, "Old collector regions must match");
  assert(_capacity[int(ShenandoahFreeSetPartitionId::OldCollector)]
         >= _used[int(ShenandoahFreeSetPartitionId::OldCollector)], "Old Collector capacity must be >= used");
  assert(_available[int(ShenandoahFreeSetPartitionId::OldCollector)] ==
         (_capacity[int(ShenandoahFreeSetPartitionId::OldCollector)] - _used[int(ShenandoahFreeSetPartitionId::OldCollector)]),
         "Old Collector available must equal capacity minus used");
  assert(_humongous_waste[int(ShenandoahFreeSetPartitionId::OldCollector)] ==
         humongous_waste[int(ShenandoahFreeSetPartitionId::OldCollector)], "Old Collector humongous waste must match");

  assert(_capacity[int(ShenandoahFreeSetPartitionId::Mutator)] >= capacities[int(ShenandoahFreeSetPartitionId::Mutator)],
         "Capacity total must be >= counted tally");

  // young_retired_regions need to be added to either Mutator or Collector partitions, 100% used.
  // Give enough of young_retired_regions, young_retired_capacity, young_retired_used
  //  to the Mutator partition to top it off so that it matches the running totals.
  //
  // Give any remnants to the Collector partition.  After topping off the Collector partition, its values
  //  should also match running totals.
  size_t mutator_capacity_shortfall =
    _capacity[int(ShenandoahFreeSetPartitionId::Mutator)] - capacities[int(ShenandoahFreeSetPartitionId::Mutator)];

  assert(mutator_capacity_shortfall <= young_retired_capacity,
	 "sanity: _capacity[Mutator]: %zu, capacities[Mutator]: %zu, young_retired_capacity: %zu",
	 _capacity[int(ShenandoahFreeSetPartitionId::Mutator)], capacities[int(ShenandoahFreeSetPartitionId::Mutator)],
	 young_retired_capacity);

  capacities[int(ShenandoahFreeSetPartitionId::Mutator)] += mutator_capacity_shortfall;
  regions[int(ShenandoahFreeSetPartitionId::Mutator)] += mutator_capacity_shortfall / _region_size_bytes;
  young_retired_capacity -= mutator_capacity_shortfall;
  young_retired_regions -= mutator_capacity_shortfall / _region_size_bytes;
  capacities[int(ShenandoahFreeSetPartitionId::Collector)] += young_retired_capacity;

  assert(_used[int(ShenandoahFreeSetPartitionId::Mutator)] >= used[int(ShenandoahFreeSetPartitionId::Mutator)],
         "Used total must be >= counted tally");

  // This assert and adjustment to Mutator used pertain to traditional (not early recycled) young retired used.
  size_t mutator_used_shortfall =
    _used[int(ShenandoahFreeSetPartitionId::Mutator)] - used[int(ShenandoahFreeSetPartitionId::Mutator)];
  assert(mutator_used_shortfall <= young_retired_used, "sanity");
  used[int(ShenandoahFreeSetPartitionId::Mutator)] += mutator_used_shortfall;
  young_retired_used -= mutator_used_shortfall;

  assert(_used[int(ShenandoahFreeSetPartitionId::OldCollector)] >= used[int(ShenandoahFreeSetPartitionId::OldCollector)],
         "Shortfall in Old Collector tallies results from retirement of OldCollector regions");
  size_t old_collector_used_shortfall = 
    _used[int(ShenandoahFreeSetPartitionId::OldCollector)] - used[int(ShenandoahFreeSetPartitionId::OldCollector)];
  used[int(ShenandoahFreeSetPartitionId::OldCollector)] += old_collector_used_shortfall;
  young_retired_used -= old_collector_used_shortfall;
  
  // After adjusting young_retired_used for Mutator and OldCollector shortfalls, and for any early-recycled regions,
  // any remaining bytes are given to the Collector tally.
  used[int(ShenandoahFreeSetPartitionId::Collector)] += young_retired_used;

  assert(_capacity[int(ShenandoahFreeSetPartitionId::Mutator)] / _region_size_bytes
         >= regions[int(ShenandoahFreeSetPartitionId::Mutator)], "Region total must be >= counted tally");

  size_t mutator_regions_shortfall = (_capacity[int(ShenandoahFreeSetPartitionId::Mutator)] / _region_size_bytes
                                      - regions[int(ShenandoahFreeSetPartitionId::Mutator)]);
  assert(mutator_regions_shortfall <= young_retired_regions, "sanity");
  
  regions[int(ShenandoahFreeSetPartitionId::Collector)] += young_retired_regions;

  assert(capacities[int(ShenandoahFreeSetPartitionId::Collector)] == _capacity[int(ShenandoahFreeSetPartitionId::Collector)],
         "Collector capacities must match (%zu vs %zu)", 
	 capacities[int(ShenandoahFreeSetPartitionId::Collector)], _capacity[int(ShenandoahFreeSetPartitionId::Collector)]);
  assert(used[int(ShenandoahFreeSetPartitionId::Collector)] == _used[int(ShenandoahFreeSetPartitionId::Collector)],
         "Collector used must match: counted=%zu running=%zu "
         "(mutator: counted=%zu running=%zu)",
         used[int(ShenandoahFreeSetPartitionId::Collector)],
         _used[int(ShenandoahFreeSetPartitionId::Collector)],
         used[int(ShenandoahFreeSetPartitionId::Mutator)],
         _used[int(ShenandoahFreeSetPartitionId::Mutator)]);

  assert(regions[int(ShenandoahFreeSetPartitionId::Collector)]
         == _capacity[int(ShenandoahFreeSetPartitionId::Collector)] / _region_size_bytes, "Collector regions must match");
  assert(_capacity[int(ShenandoahFreeSetPartitionId::Collector)] >= _used[int(ShenandoahFreeSetPartitionId::Collector)],
         "Collector Capacity must be >= used");
  assert(_available[int(ShenandoahFreeSetPartitionId::Collector)] ==
         (_capacity[int(ShenandoahFreeSetPartitionId::Collector)] - _used[int(ShenandoahFreeSetPartitionId::Collector)]),
         "Collector Available must equal capacity minus used");

  assert(capacities[int(ShenandoahFreeSetPartitionId::Mutator)] == _capacity[int(ShenandoahFreeSetPartitionId::Mutator)],
         "Mutator capacities must match");
  assert(used[int(ShenandoahFreeSetPartitionId::Mutator)] == _used[int(ShenandoahFreeSetPartitionId::Mutator)],
         "Mutator used must match");
  assert(regions[int(ShenandoahFreeSetPartitionId::Mutator)]
         == _capacity[int(ShenandoahFreeSetPartitionId::Mutator)] / _region_size_bytes, "Mutator regions must match");
  assert(_capacity[int(ShenandoahFreeSetPartitionId::Mutator)] >= _used[int(ShenandoahFreeSetPartitionId::Mutator)],
         "Mutator capacity must be >= used");
  assert(_available[int(ShenandoahFreeSetPartitionId::Mutator)] ==
         (_capacity[int(ShenandoahFreeSetPartitionId::Mutator)] - _used[int(ShenandoahFreeSetPartitionId::Mutator)]),
         "Mutator available must equal capacity minus used");
  assert(_humongous_waste[int(ShenandoahFreeSetPartitionId::Mutator)] == young_humongous_waste,
         "Mutator humongous waste must match");
}

void ShenandoahRegionPartitions::assert_bounds_sanity() {
  for (uint8_t i = 0; i < UIntNumPartitions; i++) {
    ShenandoahFreeSetPartitionId partition = static_cast<ShenandoahFreeSetPartitionId>(i);
    assert(leftmost(partition) == _max || membership(leftmost(partition)) == partition, "Left most boundry must be sane");
    assert(rightmost(partition) == -1 || membership(rightmost(partition)) == partition, "Right most boundry must be sane");

    assert(leftmost_empty(partition) == _max || leftmost_empty(partition) >= leftmost(partition), "Left most empty must be sane");
    assert(rightmost_empty(partition) == -1 || rightmost_empty(partition) <= rightmost(partition), "Right most empty must be sane");
  }
}

#endif

ShenandoahFreeSet::ShenandoahFreeSet(ShenandoahHeap* heap, size_t max_regions) :
  _heap(heap),
  _partitions(max_regions, this),
  _total_humongous_waste(0),
  _alloc_bias_weight(0),
  _early_recycled_regions(NEW_C_HEAP_ARRAY(ShenandoahHeapRegion*, max_regions, mtGC)),
  _early_recycled_regions_data(NEW_C_HEAP_ARRAY(size_t, max_regions, mtGC)),
  _early_recycled_tlab_regions_count(0),
  _early_recycled_tlab_used(0),
  _early_recycled_shared_alloc_regions_count(0),
  _early_recycled_shared_alloc_used(0),
  _early_recycled_retired_regions_count(0),
  _early_recycled_retired_used(0),
  _early_recycled_no_table_regions_count(0),
  _early_recycled_no_table_retired_regions_count(0),
  _early_recycled_no_table_total_regions_count(0),
  _early_recycled_no_table_used(0),
  _early_recycled_no_table_retired_used(0),
  _early_recycled_no_table_benched_regions_count(0),
  _early_recycled_no_table_benched_used(0),
  _total_young_used(0),
  _total_old_used(0),
  _total_global_used(0),
  _young_affiliated_regions(0),
  _old_affiliated_regions(0),
  _global_affiliated_regions(0),
  _young_unaffiliated_regions(0),
  _global_unaffiliated_regions(0),
  _total_young_regions(0),
  _total_global_regions(0),
  _allocating_from_early_recycled_regions(false)
{
  clear_internal();
  preinitialize_recycled_regions_array(0);
}

void ShenandoahFreeSet::move_unaffiliated_regions_from_collector_to_old_collector(ssize_t count) {
  shenandoah_assert_heaplocked();
  size_t region_size_bytes =  ShenandoahHeapRegion::region_size_bytes();

  size_t old_capacity = _partitions.get_capacity(ShenandoahFreeSetPartitionId::OldCollector);
  size_t collector_capacity = _partitions.get_capacity(ShenandoahFreeSetPartitionId::Collector);
  if (count > 0) {
    size_t ucount = count;
    size_t bytes_moved = ucount * region_size_bytes;
    assert(collector_capacity >= bytes_moved, "Cannot transfer");
    assert(_partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::Collector) >= ucount,
           "Cannot transfer %zu of %zu", ucount, _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::Collector));
    _partitions.decrease_empty_region_counts(ShenandoahFreeSetPartitionId::Collector, ucount);
    _partitions.set_capacity_of(ShenandoahFreeSetPartitionId::Collector, collector_capacity - bytes_moved);
    _partitions.set_capacity_of(ShenandoahFreeSetPartitionId::OldCollector, old_capacity + bytes_moved);
    _partitions.increase_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector, ucount);
  } else if (count < 0) {
    size_t ucount = -count;
    size_t bytes_moved = ucount * region_size_bytes;
    assert(old_capacity >= bytes_moved, "Cannot transfer");
    assert(_partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector) >= ucount,
           "Cannot transfer %zu of %zu", ucount, _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector));
    _partitions.decrease_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector, ucount);
    _partitions.set_capacity_of(ShenandoahFreeSetPartitionId::OldCollector, old_capacity - bytes_moved);
    _partitions.set_capacity_of(ShenandoahFreeSetPartitionId::Collector, collector_capacity + bytes_moved);
    _partitions.increase_empty_region_counts(ShenandoahFreeSetPartitionId::Collector, ucount);
  }
  // else, do nothing
}

// was pip_pad_bytes
void ShenandoahFreeSet::add_promoted_in_place_region_to_old_collector(ShenandoahHeapRegion* region) {
  shenandoah_assert_heaplocked();
  size_t plab_min_size_in_bytes = ShenandoahGenerationalHeap::heap()->plab_min_size() * HeapWordSize;
  size_t region_size_bytes =  ShenandoahHeapRegion::region_size_bytes();
  size_t available_in_region = alloc_capacity(region);
  size_t region_index = region->index();
  ShenandoahFreeSetPartitionId p = _partitions.membership(region_index);
  assert(_partitions.membership(region_index) == ShenandoahFreeSetPartitionId::NotFree,
         "Regions promoted in place should have been excluded from Mutator partition");

  // If region had been retired, its end-of-region alignment pad had been counted as used within the Mutator partition
  size_t used_while_awaiting_pip = region_size_bytes;
  size_t used_after_pip = region_size_bytes;
  if (available_in_region >= plab_min_size_in_bytes) {
    used_after_pip -= available_in_region;
  } else {
    if (available_in_region >= ShenandoahHeap::min_fill_size() * HeapWordSize) {
      size_t fill_words = available_in_region / HeapWordSize;
      ShenandoahHeap::heap()->old_generation()->card_scan()->register_object(region->top());
      region->allocate_fill(fill_words);
    }
    available_in_region = 0;
  }

  assert(p == ShenandoahFreeSetPartitionId::NotFree, "pip region must be NotFree");
  assert(region->is_young(), "pip region must be young");

  // Though this region may have been promoted in place from the Collector region, its usage is now accounted within
  // the Mutator partition.
  _partitions.decrease_used(ShenandoahFreeSetPartitionId::Mutator, used_while_awaiting_pip);

  // decrease capacity adjusts available
  _partitions.decrease_capacity(ShenandoahFreeSetPartitionId::Mutator, region_size_bytes);
  _partitions.increase_capacity(ShenandoahFreeSetPartitionId::OldCollector, region_size_bytes);
  _partitions.increase_used(ShenandoahFreeSetPartitionId::OldCollector, used_after_pip);
  region->set_affiliation(ShenandoahAffiliation::OLD_GENERATION);
  if (available_in_region > 0) {
    assert(available_in_region >= plab_min_size_in_bytes, "enforced above");
    _partitions.increase_region_counts(ShenandoahFreeSetPartitionId::OldCollector, 1);
    // make_free() adjusts bounds for OldCollector partition
    _partitions.make_free(region_index, ShenandoahFreeSetPartitionId::OldCollector, available_in_region);
    _heap->old_generation()->augment_promoted_reserve(available_in_region);
    assert(available_in_region != region_size_bytes, "Nothing to promote in place");
  }
  // else, leave this region as NotFree

  recompute_total_used</* UsedByMutatorChanged */ true,
                       /* UsedByCollectorChanged */ false, /* UsedByOldCollectorChanged */ true>();
  // Conservatively, assume that pip regions came from both Mutator and Collector
  recompute_total_affiliated</* MutatorEmptiesChanged */ false, /* CollectorEmptiesChanged */ false,
                             /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ true,
                             /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ true,
                             /* AffiliatedChangesAreYoungNeutral */ false, /* AffiliatedChangesAreGlobalNeutral */ true,
                             /* UnaffiliatedChangesAreYoungNeutral */ true>();
  _partitions.assert_bounds();
}

void ShenandoahFreeSet::update_allocation_bias() {
  if (_alloc_bias_weight-- <= 0) {
    // We have observed that regions not collected in previous GC cycle tend to congregate at one end or the other
    // of the heap.  Typically, these are the more recently engaged regions and the objects in these regions have not
    // yet had a chance to die (and/or are treated as floating garbage).  If we use the same allocation bias on each
    // GC pass, these "most recently" engaged regions for GC pass N will also be the "most recently" engaged regions
    // for GC pass N+1, and the relatively large amount of live data and/or floating garbage introduced
    // during the most recent GC pass may once again prevent the region from being collected.  We have found that
    // alternating the allocation behavior between GC passes improves evacuation performance by 3-7% on certain
    // benchmarks.  In the best case, this has the effect of consuming these partially consumed regions before
    // the start of the next mark cycle so all of their garbage can be efficiently reclaimed.
    //
    // First, finish consuming regions that are already partially consumed so as to more tightly limit ranges of
    // available regions.  Other potential benefits:
    //  1. Eventual collection set has fewer regions because we have packed newly allocated objects into fewer regions
    //  2. We preserve the "empty" regions longer into the GC cycle, reducing likelihood of allocation failures
    //     late in the GC cycle.
    idx_t non_empty_on_left = (_partitions.leftmost_empty(ShenandoahFreeSetPartitionId::Mutator)
                               - _partitions.leftmost(ShenandoahFreeSetPartitionId::Mutator));
    idx_t non_empty_on_right = (_partitions.rightmost(ShenandoahFreeSetPartitionId::Mutator)
                                - _partitions.rightmost_empty(ShenandoahFreeSetPartitionId::Mutator));
    _partitions.set_bias_from_left_to_right(ShenandoahFreeSetPartitionId::Mutator, (non_empty_on_right < non_empty_on_left));
    _alloc_bias_weight = INITIAL_ALLOC_BIAS_WEIGHT;
  }
}

HeapWord* ShenandoahFreeSet::allocate_contiguous(ShenandoahAllocRequest& req, bool is_humongous) {
  assert(req.is_mutator_alloc(), "All contiguous allocations are performed by mutator");
  shenandoah_assert_heaplocked();

  size_t words_size = req.size();
  idx_t num = ShenandoahHeapRegion::required_regions(words_size * HeapWordSize);

  assert(req.is_young(), "Humongous regions always allocated in YOUNG");

  // Check if there are enough regions left to satisfy allocation.
  if (num > (idx_t) _partitions.count(ShenandoahFreeSetPartitionId::Mutator)) {
    return nullptr;
  }

  idx_t start_range = _partitions.leftmost_empty(ShenandoahFreeSetPartitionId::Mutator);
  idx_t end_range = _partitions.rightmost_empty(ShenandoahFreeSetPartitionId::Mutator) + 1;
  idx_t last_possible_start = end_range - num;

  // Find the continuous interval of $num regions, starting from $beg and ending in $end,
  // inclusive. Contiguous allocations are biased to the beginning.
  idx_t beg = _partitions.find_index_of_next_available_cluster_of_regions(ShenandoahFreeSetPartitionId::Mutator,
                                                                          start_range, num);
  if (beg > last_possible_start) {
    // Hit the end, goodbye
    return nullptr;
  }
  idx_t end = beg;

  while (true) {
    // We've confirmed num contiguous regions belonging to Mutator partition, so no need to confirm membership.
    // If region is not completely free, the current [beg; end] is useless, and we may fast-forward.  If we can extend
    // the existing range, we can exploit that certain regions are already known to be in the Mutator free set.
    while (!can_allocate_from(_heap->get_region(end))) {
      // region[end] is not empty, so we restart our search after region[end]
      idx_t slide_delta = end + 1 - beg;
      if (beg + slide_delta > last_possible_start) {
        // no room to slide
        return nullptr;
      }
      for (idx_t span_end = beg + num; slide_delta > 0; slide_delta--) {
        if (!_partitions.in_free_set(ShenandoahFreeSetPartitionId::Mutator, span_end)) {
          beg = _partitions.find_index_of_next_available_cluster_of_regions(ShenandoahFreeSetPartitionId::Mutator,
                                                                            span_end + 1, num);
          break;
        } else {
          beg++;
          span_end++;
        }
      }
      // Here, either beg identifies a range of num regions all of which are in the Mutator free set, or beg > last_possible_start
      if (beg > last_possible_start) {
        // Hit the end, goodbye
        return nullptr;
      }
      end = beg;
    }

    if ((end - beg + 1) == num) {
      // found the match
      break;
    }
    end++;
  }

  size_t total_used = 0;
  const size_t used_words_in_last_region = words_size & ShenandoahHeapRegion::region_size_words_mask();
  size_t waste_bytes;
  // Retire regions from free partition and initialize them.
  if (is_humongous) {
    // Humongous allocation retires all regions at once: no allocation is possible anymore.
    // retire_range_from_partition() will adjust bounds on Mutator free set if appropriate and will recompute affiliated.
    _partitions.retire_range_from_partition(ShenandoahFreeSetPartitionId::Mutator, beg, end);
    for (idx_t i = beg; i <= end; i++) {
      ShenandoahHeapRegion* r = _heap->get_region(i);
      assert(i == beg || _heap->get_region(i - 1)->index() + 1 == r->index(), "Should be contiguous");
      r->try_recycle_under_lock();
      assert(r->is_empty(), "Should be empty");
      r->set_affiliation(req.affiliation());
      if (i == beg) {
        r->make_humongous_start();
      } else {
        r->make_humongous_cont();
      }
      if ((i == end) && (used_words_in_last_region > 0)) {
        r->set_top(r->bottom() + used_words_in_last_region);
      } else {
        // if used_words_in_last_region is zero, then the end region is fully consumed.
        r->set_top(r->end());
      }
      r->set_update_watermark(r->bottom());
    }
    total_used = ShenandoahHeapRegion::region_size_bytes() * num;
    waste_bytes =
      (used_words_in_last_region == 0)? 0: ShenandoahHeapRegion::region_size_bytes() - used_words_in_last_region * HeapWordSize;
  } else {
    // Non-humongous allocation retires only the regions that cannot be used for allocation anymore.
    waste_bytes = 0;
    for (idx_t i = beg; i <= end; i++) {
      ShenandoahHeapRegion* r = _heap->get_region(i);
      assert(i == beg || _heap->get_region(i - 1)->index() + 1 == r->index(), "Should be contiguous");
      r->try_recycle_under_lock();
      assert(r->is_empty(), "Should be empty");
      r->set_affiliation(req.affiliation());
      r->make_regular_allocation(req.affiliation());
      if ((i == end) && (used_words_in_last_region > 0)) {
        r->set_top(r->bottom() + used_words_in_last_region);
      } else {
        // if used_words_in_last_region is zero, then the end region is fully consumed.
        r->set_top(r->end());
      }
      r->set_update_watermark(r->bottom());
      total_used += r->used();
      bool no_usable_space = (r->free() < PLAB::min_size() * HeapWordSize);
      if (no_usable_space) {
        // retire_from_partition() will adjust bounds on Mutator free set if appropriate and will recompute affiliated.
        // It also increases used for the waste bytes, which includes bytes filled at retirement and bytes too small
        // to be filled.  Only the last iteration may have non-zero waste_bytes.
        waste_bytes += _partitions.retire_from_partition(ShenandoahFreeSetPartitionId::Mutator, i, r->used());
      }
    }
    _partitions.decrease_empty_region_counts(ShenandoahFreeSetPartitionId::Mutator, num);
  }

  _partitions.increase_used(ShenandoahFreeSetPartitionId::Mutator, total_used);
  req.set_actual_size(words_size);
  // If !is_humongous, the "waste" is made availabe for new allocation
  if (waste_bytes > 0) {
    req.set_waste(waste_bytes / HeapWordSize);
    if (is_humongous) {
      _partitions.increase_humongous_waste(ShenandoahFreeSetPartitionId::Mutator, waste_bytes);
      _total_humongous_waste += waste_bytes;
    }
  }

  recompute_total_young_used</* UsedByMutatorChanged */ true, /*UsedByCollectorChanged */ false>();
  recompute_total_global_used</* UsedByMutatorChanged */ true, /*UsedByCollectorChanged */ false,
                              /* UsedByOldCollectorChanged */ true>();
  recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ false,
                             /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ false,
                             /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ false,
                             /* AffiliatedChangesAreYoungNeutral */ false, /* AffiliatedChangesAreGlobalNeutral */ false,
                             /* UnaffiliatedChangesAreYoungNeutral */ false>();
  _partitions.assert_bounds();
  return _heap->get_region(beg)->bottom();
}

class ShenandoahRecycleTrashedRegionClosure final : public ShenandoahHeapRegionClosure {
public:
  void heap_region_do(ShenandoahHeapRegion* r) {
    if (r->is_trash()) {
      r->try_recycle();
    }
  }

  bool is_thread_safe() {
    return true;
  }
};

void ShenandoahFreeSet::recycle_trash() {
  // lock is not non-reentrant, check we don't have it
  shenandoah_assert_not_heaplocked();

  ShenandoahHeap* heap = ShenandoahHeap::heap();
  heap->assert_gc_workers(heap->workers()->active_workers());

  ShenandoahRecycleTrashedRegionClosure closure;
  heap->parallel_heap_region_iterate(&closure);
}

bool ShenandoahFreeSet::transfer_one_region_from_mutator_to_old_collector(size_t idx, size_t alloc_capacity) {
  ShenandoahGenerationalHeap* gen_heap = ShenandoahGenerationalHeap::heap();
  size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
  assert(alloc_capacity == region_size_bytes, "Region must be empty");
  if (young_unaffiliated_regions() > 0) {
    _partitions.move_from_partition_to_partition(idx, ShenandoahFreeSetPartitionId::Mutator,
                                                 ShenandoahFreeSetPartitionId::OldCollector, alloc_capacity);
    gen_heap->old_generation()->augment_evacuation_reserve(alloc_capacity);
    recompute_total_used</* UsedByMutatorChanged */ true,
                         /* UsedByCollectorChanged */ false, /* UsedByOldCollectorChanged */ true>();
    // Transferred region is unaffilliated, empty
    recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ false,
                               /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                               /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ true,
                               /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                               /* UnaffiliatedChangesAreYoungNeutral */ false>();
    _partitions.assert_bounds();
    return true;
  } else {
    return false;
  }
}

bool ShenandoahFreeSet::flip_to_old_gc(ShenandoahHeapRegion* r) {
  const size_t idx = r->index();

  assert(_partitions.partition_id_matches(idx, ShenandoahFreeSetPartitionId::Mutator), "Should be in mutator view");
  assert(can_allocate_from(r), "Should not be allocated");

  const size_t region_alloc_capacity = alloc_capacity(r);

  if (transfer_one_region_from_mutator_to_old_collector(idx, region_alloc_capacity)) {
    return true;
  }

  if (_heap->young_generation()->free_unaffiliated_regions() == 0 && _heap->old_generation()->free_unaffiliated_regions() > 0) {
    // Old has free unaffiliated regions, but it couldn't use them for allocation (likely because they
    // are trash and weak roots are in process). In this scenario, we aren't really stealing from the
    // mutator (they have nothing to steal), but they do have a usable region in their partition. What
    // we want to do here is swap that region from the mutator partition with one from the old collector
    // partition.
    // 1. Find a temporarily unusable trash region in the old collector partition
    ShenandoahRightLeftIterator iterator(&_partitions, ShenandoahFreeSetPartitionId::OldCollector, true);
    idx_t unusable_trash = -1;
    for (unusable_trash = iterator.current(); iterator.has_next(); unusable_trash = iterator.next()) {
      const ShenandoahHeapRegion* region = _heap->get_region(unusable_trash);
      if (region->is_trash() && _heap->is_concurrent_weak_root_in_progress()) {
        break;
      }
    }

    if (unusable_trash != -1) {
      const size_t unusable_capacity = alloc_capacity(unusable_trash);
      // 2. Move the (temporarily) unusable trash region we found to the mutator partition
      _partitions.move_from_partition_to_partition(unusable_trash,
                                                   ShenandoahFreeSetPartitionId::OldCollector,
                                                   ShenandoahFreeSetPartitionId::Mutator, unusable_capacity);

      // 3. Move this usable region from the mutator partition to the old collector partition
      _partitions.move_from_partition_to_partition(idx,
                                                   ShenandoahFreeSetPartitionId::Mutator,
                                                   ShenandoahFreeSetPartitionId::OldCollector, region_alloc_capacity);
      // Should have no effect on used, since flipped regions are trashed: zero used */
      // Transferred regions are not affiliated, because they are empty (trash)
      recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ false,
                                 /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                                 /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ true,
                                 /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                                 /* UnaffiliatedChangesAreYoungNeutral */ false>();
      _partitions.assert_bounds();
      // 4. Do not adjust capacities for generations, we just swapped the regions that have already
      // been accounted for. However, we should adjust the evacuation reserves as those may have changed.
      shenandoah_assert_heaplocked();
      const size_t reserve = _heap->old_generation()->get_evacuation_reserve();
      _heap->old_generation()->set_evacuation_reserve(reserve - unusable_capacity + region_alloc_capacity);
      return true;
    }
  }

  // We can't take this region young because it has no free unaffiliated regions (transfer failed).
  return false;
}

void ShenandoahFreeSet::flip_to_gc(ShenandoahHeapRegion* r) {
  size_t idx = r->index();

  assert(_partitions.partition_id_matches(idx, ShenandoahFreeSetPartitionId::Mutator), "Should be in mutator view");
  assert(can_allocate_from(r), "Should not be allocated");

  size_t ac = alloc_capacity(r);
  _partitions.move_from_partition_to_partition(idx, ShenandoahFreeSetPartitionId::Mutator,
                                               ShenandoahFreeSetPartitionId::Collector, ac);
  recompute_total_used</* UsedByMutatorChanged */ true,
                       /* UsedByCollectorChanged */ false, /* UsedByOldCollectorChanged */ true>();
  // Transfer only affects unaffiliated regions, which stay in young
  recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ true,
                             /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ true,
                             /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ false,
                             /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                             /* UnaffiliatedChangesAreYoungNeutral */ true>();
  _partitions.assert_bounds();
  // We do not ensure that the region is no longer trash, relying on the caller, which always recycles
  // trash before attempting to allocate anything in the region.
}

void ShenandoahFreeSet::clear() {
  clear_internal();
}

void ShenandoahFreeSet::clear_internal() {
  shenandoah_assert_heaplocked();
  _partitions.make_all_regions_unavailable();
  recompute_total_used</* UsedByMutatorChanged */ true,
                       /* UsedByCollectorChanged */ true, /* UsedByOldCollectorChanged */ true>();
  recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ true,
                             /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                             /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ true,
                             /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                             /* UnaffiliatedChangesAreYoungNeutral */ true>();
  _alloc_bias_weight = 0;
  _partitions.set_bias_from_left_to_right(ShenandoahFreeSetPartitionId::Mutator, true);
  _partitions.set_bias_from_left_to_right(ShenandoahFreeSetPartitionId::Collector, false);
  _partitions.set_bias_from_left_to_right(ShenandoahFreeSetPartitionId::OldCollector, false);
}

// Returns total allocatable words in Mutator partition
size_t ShenandoahFreeSet::find_regions_with_alloc_capacity(size_t &young_trashed_regions, size_t &old_trashed_regions,
                                                           size_t &first_old_region, size_t &last_old_region,
                                                           size_t &old_region_count) {
  // This resets all state information, removing all regions from all sets.
  clear_internal();

  first_old_region = _heap->num_regions();
  last_old_region = 0;
  old_region_count = 0;
  old_trashed_regions = 0;
  young_trashed_regions = 0;

  size_t old_cset_regions = 0;
  size_t young_cset_regions = 0;

  size_t region_size_bytes = _partitions.region_size_bytes();
  size_t max_regions = _partitions.max();

  size_t mutator_alloc_capacity_in_words = 0;

  size_t mutator_leftmost = max_regions;
  size_t mutator_rightmost = 0;
  size_t mutator_leftmost_empty = max_regions;
  size_t mutator_rightmost_empty = 0;

  size_t old_collector_leftmost = max_regions;
  size_t old_collector_rightmost = 0;
  size_t old_collector_leftmost_empty = max_regions;
  size_t old_collector_rightmost_empty = 0;

  size_t mutator_empty = 0;
  size_t old_collector_empty = 0;

  // These two variables represent the total used within each partition, including humongous waste and retired regions
  size_t mutator_used = 0;
  size_t old_collector_used = 0;

  // These two variables represent memory that is wasted within humongous regions due to alignment padding
  size_t mutator_humongous_waste = 0;
  size_t old_collector_humongous_waste = 0;

  // These two variables track regions that have allocatable memory
  size_t mutator_regions = 0;
  size_t old_collector_regions = 0;

  // These two variables track regions that are not empty within each partition
  size_t affiliated_mutator_regions = 0;
  size_t affiliated_old_collector_regions = 0;

  // These two variables represent the total capacity of each partition, including retired regions
  size_t total_mutator_regions = 0;
  size_t total_old_collector_regions = 0;

  size_t num_regions = _heap->num_regions();
  for (size_t idx = 0; idx < num_regions; idx++) {
    ShenandoahHeapRegion* region = _heap->get_region(idx);
    if (region->is_trash()) {
      // Trashed regions represent regions that had been in the collection set (or may have been identified as immediate garbage)
      // but have not yet been "cleaned up".  The cset regions are not "trashed" until we have finished update refs.
      if (region->is_old()) {
        // We're going to place this region into the Mutator set.  We increment old_trashed_regions because this count represents
        // regions that the old generation is entitled to without any transfer from young.  We do not place this region into
        // the OldCollector partition at this time.  Instead, we let reserve_regions() decide whether to place this region
        // into the OldCollector partition.  Deferring the decision allows reserve_regions() to more effectively pack the
        // OldCollector regions into high-address memory.  We do not adjust capacities of old and young generations at this
        // time.  At the end of finish_rebuild(), the capacities are adjusted based on the results of reserve_regions().
        old_trashed_regions++;
      } else if (region->is_young()) {
        young_trashed_regions++;
      } else {
        assert(!region->is_affiliated(), "Not old and not young implies free");
        // This region was made free by early recycling. We no longer know whether this region originated in young or old.
        // It doesn't really matter. Count it as young.
        young_trashed_regions++;
      }
    } else if (region->is_old()) {
      // We count humongous and regular regions as "old regions".  We do not count trashed regions that are old.  Those
      // are counted (above) as old_trashed_regions.
      old_region_count++;
      if (first_old_region > idx) {
        first_old_region = idx;
      }
      last_old_region = idx;
    }
    if (region->is_alloc_allowed() || region->is_trash()) {
      assert(!region->is_cset(), "Shouldn't be adding cset regions to the free set");

      // Do not add regions that would almost surely fail allocation
      size_t ac = alloc_capacity(region);
      if (ac >= PLAB::min_size() * HeapWordSize) {
        if (region->is_trash() || !region->is_old()) {
          // Both young and old (possibly immediately) collected regions (trashed) are placed into the Mutator set
          _partitions.raw_assign_membership(idx, ShenandoahFreeSetPartitionId::Mutator);
          mutator_alloc_capacity_in_words += ac / HeapWordSize;
          if (idx < mutator_leftmost) {
            mutator_leftmost = idx;
          }
          if (idx > mutator_rightmost) {
            mutator_rightmost = idx;
          }
          if (ac == region_size_bytes) {
            mutator_empty++;
            if (idx < mutator_leftmost_empty) {
              mutator_leftmost_empty = idx;
            }
            if (idx > mutator_rightmost_empty) {
              mutator_rightmost_empty = idx;
            }
          } else {
            affiliated_mutator_regions++;
          }
          mutator_regions++;
          total_mutator_regions++;
          mutator_used += (region_size_bytes - ac);
        } else {
          // !region->is_trash() && region is_old()
          _partitions.raw_assign_membership(idx, ShenandoahFreeSetPartitionId::OldCollector);
          if (idx < old_collector_leftmost) {
            old_collector_leftmost = idx;
          }
          if (idx > old_collector_rightmost) {
            old_collector_rightmost = idx;
          }
          assert(ac != region_size_bytes, "Empty regions should be in mutator partition");
          affiliated_old_collector_regions++;
          old_collector_regions++;
          total_old_collector_regions++;
          old_collector_used += region_size_bytes - ac;
        }
      } else {
        // This region does not have enough free to be part of the free set.  Count all of its memory as used.
        assert(_partitions.membership(idx) == ShenandoahFreeSetPartitionId::NotFree, "Region should have been retired");
        if (region->is_old()) {
          old_collector_used += region_size_bytes;
          total_old_collector_regions++;
          affiliated_old_collector_regions++;
        } else {
          mutator_used += region_size_bytes;
          total_mutator_regions++;
          affiliated_mutator_regions++;
        }
      }
    } else {
      // This region does not allow allocation (it is retired or is humongous or is in cset).
      // Retired and humongous regions generally have no alloc capacity, but cset regions may have large alloc capacity.
      if (region->is_cset()) {
        if (region->is_old()) {
          old_cset_regions++;
        } else {
          young_cset_regions++;
        }
      } else {
        assert(_partitions.membership(idx) == ShenandoahFreeSetPartitionId::NotFree, "Region should have been retired");
        size_t humongous_waste_bytes = 0;
        if (region->is_humongous_start()) {
          // Since rebuild does not necessarily happen at a safepoint, a newly allocated humongous object may not have been
          // fully initialized.  Therefore, we cannot safely consult its header.
          ShenandoahHeapRegion* last_of_humongous_continuation = region;
          size_t next_idx;
          for (next_idx = idx + 1; next_idx < num_regions; next_idx++) {
            ShenandoahHeapRegion* humongous_cont_candidate = _heap->get_region(next_idx);
            if (!humongous_cont_candidate->is_humongous_continuation()) {
              break;
            }
            last_of_humongous_continuation = humongous_cont_candidate;
          }
          // For humongous regions, used() is established while holding the global heap lock so it is reliable here
          humongous_waste_bytes = ShenandoahHeapRegion::region_size_bytes() - last_of_humongous_continuation->used();
        }
        if (region->is_old()) {
          old_collector_used += region_size_bytes;
          total_old_collector_regions++;
          old_collector_humongous_waste += humongous_waste_bytes;
          affiliated_old_collector_regions++;
        } else {
          mutator_used += region_size_bytes;
          total_mutator_regions++;
          mutator_humongous_waste += humongous_waste_bytes;
          affiliated_mutator_regions++;
        }
      }
    }
  }
  // At the start of evacuation, the cset regions are not counted as part of Mutator or OldCollector partitions.

  // At the end of GC, when we rebuild rebuild freeset (which happens before we have recycled the collection set), we treat
  // all cset regions as part of capacity, as fully available, as unaffiliated.  We place trashed regions into the Mutator
  // partition.

  // No need to update generation sizes here.  These are the sizes already recognized by the generations.  These
  // adjustments allow the freeset tallies to match the generation tallies.

  log_debug(gc, free)("  At end of prep_to_rebuild, mutator_leftmost: %zu"
                      ", mutator_rightmost: %zu"
                      ", mutator_leftmost_empty: %zu"
                      ", mutator_rightmost_empty: %zu"
                      ", mutator_regions: %zu"
                      ", mutator_used: %zu",
                      mutator_leftmost, mutator_rightmost, mutator_leftmost_empty, mutator_rightmost_empty,
                      mutator_regions, mutator_used);
  log_debug(gc, free)("  old_collector_leftmost: %zu"
                      ", old_collector_rightmost: %zu"
                      ", old_collector_leftmost_empty: %zu"
                      ", old_collector_rightmost_empty: %zu"
                      ", old_collector_regions: %zu"
                      ", old_collector_used: %zu",
                      old_collector_leftmost, old_collector_rightmost, old_collector_leftmost_empty, old_collector_rightmost_empty,
                      old_collector_regions, old_collector_used);
  log_debug(gc, free)("  total_mutator_regions: %zu, total_old_collector_regions: %zu"
                      ", mutator_empty: %zu, old_collector_empty: %zu",
                      total_mutator_regions, total_old_collector_regions, mutator_empty, old_collector_empty);

  idx_t rightmost_idx = (mutator_leftmost == max_regions)? -1: (idx_t) mutator_rightmost;
  idx_t rightmost_empty_idx = (mutator_leftmost_empty == max_regions)? -1: (idx_t) mutator_rightmost_empty;
  _partitions.establish_mutator_intervals(mutator_leftmost, rightmost_idx, mutator_leftmost_empty, rightmost_empty_idx,
                                          total_mutator_regions + young_cset_regions, mutator_empty, mutator_regions,
                                          mutator_used + young_cset_regions * region_size_bytes, mutator_humongous_waste);
  rightmost_idx = (old_collector_leftmost == max_regions)? -1: (idx_t) old_collector_rightmost;
  rightmost_empty_idx = (old_collector_leftmost_empty == max_regions)? -1: (idx_t) old_collector_rightmost_empty;
  _partitions.establish_old_collector_intervals(old_collector_leftmost, rightmost_idx,
                                                old_collector_leftmost_empty, rightmost_empty_idx,
                                                total_old_collector_regions + old_cset_regions,
                                                old_collector_empty, old_collector_regions,
                                                old_collector_used + old_cset_regions * region_size_bytes,
                                                old_collector_humongous_waste);
  _total_humongous_waste = mutator_humongous_waste + old_collector_humongous_waste;
  _total_young_regions = total_mutator_regions + young_cset_regions;
  _total_global_regions = _total_young_regions + total_old_collector_regions + old_cset_regions;
  recompute_total_used</* UsedByMutatorChanged */ true,
                       /* UsedByCollectorChanged */ true, /* UsedByOldCollectorChanged */ true>();
  recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ true,
                             /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                             /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ true,
                             /* AffiliatedChangesAreYoungNeutral */ false, /* AffiliatedChangesAreGlobalNeutral */ false,
                             /* UnaffiliatedChangesAreYoungNeutral */ false>();
  _partitions.assert_bounds();
#ifdef ASSERT
  if (_heap->mode()->is_generational()) {
    assert(young_affiliated_regions() == _heap->young_generation()->get_affiliated_region_count(), "sanity");
  } else {
    assert(young_affiliated_regions() == _heap->global_generation()->get_affiliated_region_count(), "sanity");
  }
#endif
  log_debug(gc, free)("  After find_regions_with_alloc_capacity(), Mutator range [%zd, %zd],"
                      "  Old Collector range [%zd, %zd]",
                      _partitions.leftmost(ShenandoahFreeSetPartitionId::Mutator),
                      _partitions.rightmost(ShenandoahFreeSetPartitionId::Mutator),
                      _partitions.leftmost(ShenandoahFreeSetPartitionId::OldCollector),
                      _partitions.rightmost(ShenandoahFreeSetPartitionId::OldCollector));
  return mutator_alloc_capacity_in_words;
}

void ShenandoahFreeSet::transfer_humongous_regions_from_mutator_to_old_collector(size_t xfer_regions,
                                                                                 size_t humongous_waste_bytes) {
  shenandoah_assert_heaplocked();
  size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();

  _partitions.decrease_humongous_waste(ShenandoahFreeSetPartitionId::Mutator, humongous_waste_bytes);
  _partitions.decrease_used(ShenandoahFreeSetPartitionId::Mutator, xfer_regions * region_size_bytes);
  _partitions.decrease_capacity(ShenandoahFreeSetPartitionId::Mutator, xfer_regions * region_size_bytes);

  _partitions.increase_capacity(ShenandoahFreeSetPartitionId::OldCollector, xfer_regions * region_size_bytes);
  _partitions.increase_humongous_waste(ShenandoahFreeSetPartitionId::OldCollector, humongous_waste_bytes);
  _partitions.increase_used(ShenandoahFreeSetPartitionId::OldCollector, xfer_regions * region_size_bytes);

  // _total_humongous_waste, _total_global_regions are unaffected by transfer
  _total_young_regions -= xfer_regions;
  recompute_total_young_used</* UsedByMutatorChanged */ true, /* UsedByCollectorChanged */ false>();
  recompute_total_old_used</* UsedByOldCollectorChanged */ true>();
  recompute_total_affiliated</* MutatorEmptiesChanged */ false, /* CollectorEmptiesChanged */ false,
                             /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ true,
                             /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ true,
                             /* AffiliatedChangesAreYoungNeutral */ false, /* AffiliatedChangesAreGlobalNeutral */ true,
                             /* UnaffiliatedChangesAreYoungNeutral */ true>();
  _partitions.assert_bounds();
  // global_used is unaffected by this transfer

  // No need to adjust ranges because humongous regions are not allocatable
}

void ShenandoahFreeSet::transfer_empty_regions_from_to(ShenandoahFreeSetPartitionId source,
                                                       ShenandoahFreeSetPartitionId dest,
                                                       size_t num_regions) {
  assert(dest != source, "precondition");
  shenandoah_assert_heaplocked();
  const size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
  size_t transferred_regions = 0;
  size_t used_transfer = 0;
  idx_t source_low_idx = _partitions.max();
  idx_t source_high_idx = -1;
  idx_t dest_low_idx = _partitions.max();
  idx_t dest_high_idx = -1;
  ShenandoahLeftRightIterator iterator(&_partitions, source, true);
  for (idx_t idx = iterator.current(); transferred_regions < num_regions && iterator.has_next(); idx = iterator.next()) {
    // Note: can_allocate_from() denotes that region is entirely empty
    if (can_allocate_from(idx)) {
      source_low_idx  = MIN2(source_low_idx,  idx);
      source_high_idx = MAX2(source_high_idx, idx);
      dest_low_idx    = MIN2(dest_low_idx,    idx);
      dest_high_idx   = MAX2(dest_high_idx,   idx);
      used_transfer += _partitions.move_from_partition_to_partition_with_deferred_accounting(idx, source, dest, region_size_bytes);
      transferred_regions++;
    }
  }

  // All transferred regions are empty.
  assert(used_transfer == 0, "empty regions should have no used");
  _partitions.expand_interval_if_range_modifies_either_boundary(dest, dest_low_idx,
                                                                dest_high_idx, dest_low_idx, dest_high_idx);
  _partitions.shrink_interval_if_range_modifies_either_boundary(source, source_low_idx, source_high_idx,
                                                                transferred_regions);

  _partitions.decrease_region_counts(source, transferred_regions);
  _partitions.decrease_empty_region_counts(source, transferred_regions);
  _partitions.decrease_capacity(source, transferred_regions * region_size_bytes);

  _partitions.increase_capacity(dest, transferred_regions * region_size_bytes);
  _partitions.increase_region_counts(dest, transferred_regions);
  _partitions.increase_empty_region_counts(dest, transferred_regions);

  // Since only empty regions are transferred, no need to recompute_total_used()
  if (source == ShenandoahFreeSetPartitionId::OldCollector) {
    assert((dest == ShenandoahFreeSetPartitionId::Collector) || (dest == ShenandoahFreeSetPartitionId::Mutator), "sanity");
    _total_young_regions += transferred_regions;
    recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ true,
                               /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                               /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ true,
                               /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                               /* UnaffiliatedChangesAreYoungNeutral */ false>();
  } else {
    assert((source == ShenandoahFreeSetPartitionId::Collector) || (source == ShenandoahFreeSetPartitionId::Mutator), "sanity");
    if (dest == ShenandoahFreeSetPartitionId::OldCollector) {
      _total_young_regions -= transferred_regions;
      recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ true,
                                 /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                                 /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ true,
                                 /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                                 /* UnaffiliatedChangesAreYoungNeutral */ false>();
    } else {
      assert((dest == ShenandoahFreeSetPartitionId::Collector) || (dest == ShenandoahFreeSetPartitionId::Mutator), "sanity");
      // No adjustments to total_young_regions if transferring within young
      recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ true,
                                 /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ true,
                                 /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ false,
                                 /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                                 /* UnaffiliatedChangesAreYoungNeutral */ true>();
    }
  }
  _partitions.assert_bounds();
}

size_t ShenandoahFreeSet::endow_mutator_from_either_collector(ShenandoahFreeSetPartitionId which_collector, size_t max_bytes) {
  ShenandoahHeapLocker locker(_heap->lock());
  size_t max_regions = max_bytes / ShenandoahHeapRegion::region_size_bytes();
  if (max_regions > 0) {
    size_t transferred_bytes = 0;
    transfer_empty_regions_from_collector_set_to_mutator_set(which_collector, max_regions, transferred_bytes);
    return transferred_bytes;
  } else {
    return 0;
  }
}


size_t ShenandoahFreeSet::endow_mutator_from_old_collector(size_t max_bytes) {
  return endow_mutator_from_either_collector(ShenandoahFreeSetPartitionId::OldCollector, max_bytes);
}

size_t ShenandoahFreeSet::endow_mutator_from_collector(size_t max_bytes) {
  return endow_mutator_from_either_collector(ShenandoahFreeSetPartitionId::Collector, max_bytes);
}


// Returns number of regions transferred, adds transferred bytes to var argument bytes_transferred
size_t ShenandoahFreeSet::transfer_empty_regions_from_collector_set_to_mutator_set(ShenandoahFreeSetPartitionId which_collector,
                                                                                   size_t max_xfer_regions,
                                                                                   size_t& bytes_transferred) {
  shenandoah_assert_heaplocked();
  const size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
  size_t transferred_regions = 0;
  size_t used_transfer = 0;
  idx_t collector_low_idx = _partitions.max();
  idx_t collector_high_idx = -1;
  idx_t mutator_low_idx = _partitions.max();
  idx_t mutator_high_idx = -1;

#define KELVIN_DEBUG
#ifdef KELVIN_DEBUG
  log_info(gc)("transfer_empty_regions_from_collector_set_to_mutator_set(%s, max regions: %zu)",
               partition_name(which_collector), max_xfer_regions);
#endif

  ShenandoahLeftRightIterator iterator(&_partitions, which_collector, true);
  for (idx_t idx = iterator.current(); transferred_regions < max_xfer_regions && iterator.has_next(); idx = iterator.next()) {
    // Note: can_allocate_from() denotes that region is entirely empty
    if (can_allocate_from(idx)) {
      collector_low_idx  = MIN2(collector_low_idx,  idx);
      collector_high_idx = MAX2(collector_high_idx, idx);
      mutator_low_idx    = MIN2(mutator_low_idx,    idx);
      mutator_high_idx   = MAX2(mutator_high_idx,   idx);
      used_transfer += _partitions.move_from_partition_to_partition_with_deferred_accounting(idx, which_collector,
                                                                                             ShenandoahFreeSetPartitionId::Mutator,
                                                                                             region_size_bytes);
      transferred_regions++;
      bytes_transferred += region_size_bytes;
#ifdef KELVIN_DEBUG
      log_info(gc)("transferring region %zu, transferred_regions: %zu, bytes: %zu, collector [%zu, %zu], mutator [%zu, %zu]",
                   idx, transferred_regions, bytes_transferred,
                   collector_low_idx, collector_high_idx, mutator_low_idx, mutator_high_idx);
      log_info(gc)("  used transfer: %zu", used_transfer);
#endif
    }
  }
  // All transferred regions are empty.
  assert(used_transfer == 0, "empty regions should have no used");
  if (transferred_regions > 0) {
    _partitions.expand_interval_if_range_modifies_either_boundary(ShenandoahFreeSetPartitionId::Mutator, mutator_low_idx,
                                                                  mutator_high_idx, mutator_low_idx, mutator_high_idx);
    _partitions.shrink_interval_if_range_modifies_either_boundary(which_collector, collector_low_idx, collector_high_idx,
                                                                  transferred_regions);

    _partitions.decrease_region_counts(which_collector, transferred_regions);
    _partitions.decrease_empty_region_counts(which_collector, transferred_regions);
    _partitions.decrease_capacity(which_collector, transferred_regions * region_size_bytes);

    _partitions.increase_capacity(ShenandoahFreeSetPartitionId::Mutator, transferred_regions * region_size_bytes);
    _partitions.increase_region_counts(ShenandoahFreeSetPartitionId::Mutator, transferred_regions);
    _partitions.increase_empty_region_counts(ShenandoahFreeSetPartitionId::Mutator, transferred_regions);

    if (which_collector == ShenandoahFreeSetPartitionId::OldCollector) {
      _total_young_regions += transferred_regions;
      recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ false,
                                 /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                                 /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ true,
                                 /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                                 /* UnaffiliatedChangesAreYoungNeutral */ false>();
    } else {
      recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ true,
                                 /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ true,
                                 /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ false,
                                 /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                                 /* UnaffiliatedChangesAreYoungNeutral */ true>();
    }
    _partitions.assert_bounds();
  }
#ifdef KELVIN_DEBUG
  log_info(gc)("transferred %zu regions", transferred_regions);
#endif
  return transferred_regions;
}

// Returns number of regions transferred, adds transferred bytes to var argument bytes_transferred
size_t ShenandoahFreeSet::
transfer_non_empty_regions_from_collector_set_to_mutator_set(ShenandoahFreeSetPartitionId which_collector,
                                                             size_t max_xfer_regions, size_t& bytes_transferred) {
  shenandoah_assert_heaplocked();
  size_t region_size_bytes = _partitions.region_size_bytes();
  size_t transferred_regions = 0;
  size_t used_transfer = 0;
  idx_t collector_low_idx = _partitions.max();
  idx_t collector_high_idx = -1;
  idx_t mutator_low_idx = _partitions.max();
  idx_t mutator_high_idx = -1;

  ShenandoahLeftRightIterator iterator(&_partitions, which_collector, false);
  for (idx_t idx = iterator.current(); transferred_regions < max_xfer_regions && iterator.has_next(); idx = iterator.next()) {
    size_t ac = alloc_capacity(idx);
    if (ac > 0) {
      collector_low_idx  = MIN2(collector_low_idx,  idx);
      collector_high_idx = MAX2(collector_high_idx, idx);
      mutator_low_idx    = MIN2(mutator_low_idx,    idx);
      mutator_high_idx   = MAX2(mutator_high_idx,   idx);
      assert (ac < region_size_bytes, "Move empty regions with different function");
      used_transfer += _partitions.move_from_partition_to_partition_with_deferred_accounting(idx, which_collector,
                                                                                             ShenandoahFreeSetPartitionId::Mutator,
                                                                                             ac);
      transferred_regions++;
      bytes_transferred += ac;
    }
  }
  // _empty_region_counts is unaffected, because we transfer only non-empty regions here.
  if (transferred_regions > 0) {
    _partitions.decrease_used(which_collector, used_transfer);
    _partitions.expand_interval_if_range_modifies_either_boundary(ShenandoahFreeSetPartitionId::Mutator,
                                                                  mutator_low_idx, mutator_high_idx, _partitions.max(), -1);
    _partitions.shrink_interval_if_range_modifies_either_boundary(which_collector, collector_low_idx, collector_high_idx,
                                                                  transferred_regions);

    _partitions.decrease_region_counts(which_collector, transferred_regions);
    _partitions.decrease_capacity(which_collector, transferred_regions * region_size_bytes);
    _partitions.increase_capacity(ShenandoahFreeSetPartitionId::Mutator, transferred_regions * region_size_bytes);
    _partitions.increase_region_counts(ShenandoahFreeSetPartitionId::Mutator, transferred_regions);
    _partitions.increase_used(ShenandoahFreeSetPartitionId::Mutator, used_transfer);

    if (which_collector == ShenandoahFreeSetPartitionId::OldCollector) {
      _total_young_regions += transferred_regions;
    }
    // _total_global_regions unaffected by transfer
    recompute_total_used</* UsedByMutatorChanged */ true,
                         /* UsedByCollectorChanged */ true, /* UsedByOldCollectorChanged */ true>();
    // All transfers are affiliated
    if (which_collector == ShenandoahFreeSetPartitionId::OldCollector) {
      recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ false,
                                 /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                                 /* CollectorSizeChanged */ false, /* OldCollectorSizeChanged */ true,
                                 /* AffiliatedChangesAreYoungNeutral */ false, /* AffiliatedChangesAreGlobalNeutral */ true,
                                 /* UnaffiliatedChangesAreYoungNeutral */ true>();
    } else {
      recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */true,
                                 /* OldCollectorEmptiesChanged */ false, /* MutatorSizeChanged */ true,
                                 /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ false,
                                 /* AffiliatedChangesAreYoungNeutral */ true, /* AffiliatedChangesAreGlobalNeutral */ true,
                                 /* UnaffiliatedChangesAreYoungNeutral */ true>();
    }
    _partitions.assert_bounds();
  }
  return transferred_regions;
}

void ShenandoahFreeSet::move_regions_from_collector_to_mutator(size_t max_xfer_regions) {
  size_t collector_xfer = 0;
  size_t old_collector_xfer = 0;

  // Process empty regions within the Collector free partition
  if ((max_xfer_regions > 0) &&
      (_partitions.leftmost_empty(ShenandoahFreeSetPartitionId::Collector)
       <= _partitions.rightmost_empty(ShenandoahFreeSetPartitionId::Collector))) {
    ShenandoahHeapLocker locker(_heap->lock());
    max_xfer_regions -=
      transfer_empty_regions_from_collector_set_to_mutator_set(ShenandoahFreeSetPartitionId::Collector, max_xfer_regions,
                                                               collector_xfer);
  }

  // Process empty regions within the OldCollector free partition
  if ((max_xfer_regions > 0) &&
      (_partitions.leftmost_empty(ShenandoahFreeSetPartitionId::OldCollector)
       <= _partitions.rightmost_empty(ShenandoahFreeSetPartitionId::OldCollector))) {
    ShenandoahHeapLocker locker(_heap->lock());
    size_t old_collector_regions =
      transfer_empty_regions_from_collector_set_to_mutator_set(ShenandoahFreeSetPartitionId::OldCollector, max_xfer_regions,
                                                               old_collector_xfer);
    max_xfer_regions -= old_collector_regions;
  }

  // If there are any non-empty regions within Collector partition, we can also move them to the Mutator free partition
  if ((max_xfer_regions > 0) && (_partitions.leftmost(ShenandoahFreeSetPartitionId::Collector)
                                 <= _partitions.rightmost(ShenandoahFreeSetPartitionId::Collector))) {
    ShenandoahHeapLocker locker(_heap->lock());
    max_xfer_regions -=
      transfer_non_empty_regions_from_collector_set_to_mutator_set(ShenandoahFreeSetPartitionId::Collector, max_xfer_regions,
                                                                   collector_xfer);
  }

  size_t total_xfer = collector_xfer + old_collector_xfer;
  log_info(gc, ergo)("At start of update refs, moving %zu%s to Mutator free set from Collector Reserve ("
                     "%zu%s) and from Old Collector Reserve (%zu%s)",
                     byte_size_in_proper_unit(total_xfer), proper_unit_for_byte_size(total_xfer),
                     byte_size_in_proper_unit(collector_xfer), proper_unit_for_byte_size(collector_xfer),
                     byte_size_in_proper_unit(old_collector_xfer), proper_unit_for_byte_size(old_collector_xfer));
}

template <bool has_fwd_table>
static inline bool too_small_for_plab(ShenandoahHeapRegion* r) {
  return r->top() + PLAB::min_size() >= r->alloc_end<has_fwd_table>();
}

void ShenandoahFreeSet::recycle_collection_set() {
  // KELVIN TODO: As currently implemented, we hold the heap lock throughout this process. 
  // Next steps:
  //  [1] Do this without heap lock.  Do not set the _allocating_in_early_recycled flag until at least some of this is done.
  //  [2] Fix up early-recycling allocations to use CAS locks instead of global heap lock
  //
  //      Key ideas:
  //        3 locks for shared-alloc, tlab-alloc, no-table alloc
  //        Each lock is a 64-bit word comprising 32-bits to represents requests and 32-bits to represent completions
  //        Acquiring lock consists of atomically increasing the "requests" component by 1
  //        Acquiring lock with requests = N gives me exclusive access to region N within this segment
  //        I release my lock by incrementing the "completions" component of the lock word.
  //        If I acquire the lock for region X and X is greater than the number of regions in this segment:
  //         This segment is exhausted, it's time to refresh the segment.
  //         I spin waiting for the lock-word to equal requests == X or larger, completions == X-1
  //         Then I atomically set the lock word to 0xffff_ffff_ffff_ffff
  //         If my spin-wait observes a new lock-word value with requests smaller than X, that means some other thread
  //           thread has refreshed the segment. I can resume my search for an allocation region.
  //         When I acquire the "universal" 0xfff_fff_fff_ffff spin lock for the region, I will refresh the segment by
  //          iterating over the regions and reordering so the "preferred region" is at the front of the queue.  If we are
  //          using CAS lock with no-table regions, we might want to increase the target number of active no-table regions
  //          to 15 from 7 to reduce the frequency of refreshes.)
  //         If we exhaust either the tlab-allocatable or shared-allocatable segments, we acquire the universal locks for both
  //          segments, always acquiring the universal tlab lock first (to avoid deadlock). With both locks held:
  //          1. Iterate over all allocated tlab regions. Reclassify each region.
  //          2. If the region is no longer eligible to act as a tlab-allocatable, remove from tlab set and insert into
  //             shared-allocatable set.
  //          3. If the region is still eligible to act as a tlab-allocatable, remove from tlab set and re-insert into
  //             tlab set at the newly sorted position.
  //          4. Next, iterate over all allocated shared-allocatable regions.  Reclassify each region.
  //          5. If the region is now eligible to act as a tlab-allocatable region, remove from shared-allocatable segment
  //             and insert into tlab-allocatable at sorted position
  //          6. If the region is not eligible to act as a tlab-allocatable region, remove from shared-allocatable segment
  //             and re-insert into the shared-allocatable segment at newly sorted position.
  //          7. We need to introduce a new API for both segments:
  //              remove_regions(ShenandoahHeapRegion* buffer[N], size_t N)
  //             This removes all N regions from the sorted heap, copying them into the buffer array.  We don't need the
  //             "data" values associated with each entry because that is no longer valid. This is why we have to reclassify.
  //             We cannot remove these entries "1 by 1" because each removal may result in changing the order of the other
  //             regions in the heap.
  //          8. Refine the "algorithm" above.  First remove all the tlab regions from that segment. Then remove all the
  //             shared-allocatable regions from the other segment.  Then iterate and insert into appropriate segments.


  shenandoah_assert_heaplocked();
  size_t recycled_regions = 0;
  size_t recycled_bytes = 0;
  // Individual early-recycled regions must be forwarded before init-update-refs handhshake begins.  This code is invoked
  // following completion of init-update-refs handshake.  Here, we turn on allocations from early-recycled regions.

  // On entry, the early-recycled tlab regions now occupy the first <N> elements of _early_recycled_regions array:
  //  Published, Retired, Abandoned are intermingled.  There should be no Claimed.
  //  What we want to do for fwt-regions:
  //   Remember how many fwt-regions we have
  //   Reset the counters for retired, shared-allocatable, tlab-allocatable
  //   Iterate through these regions
  //    1. Move Abandoned regions to Retired
  //    2. Move Retired to Retired
  //    3. For Published, ask how much contiguous memory is available?
  //       a) If next slot is larger than PLAB:min_size(), put this region into the TLAB-allocatable segment
  //       b) Else, but this in the shared-allocatable segment
  // How do I avoid overwriting slots?
  //  From low to high, examine each entry:
  //   if the entry is Published_FWT and region is suitable for tlab allocation, "insert" into the tlab range
  //   else {
  //     copy "overwritten" value from end of array to this location and arrange to reprocess this location
  //     place this entry into the shared-allocatable segment (even if it is Retired), but don't sort.
  //   }
  //   Now, the tlab-allocatable segment is "ready"
  //  From low to high within the shared-allocatable range
  //   If the entry is Prepared_FWT, insert this into the shared-allocatable segment (sorted by available)
  //   else { // This is a retired region
  //     copy "overwritten" value from end of array to this location and arrange to reproess this location
  //     place this entry into the Retired region
  //   }
  //  From low to high within the no-table range
  //   If the entry is Planned_NO_FWT, finish_no_table_region() and insert into the no-table segment (as currently implemented)
  //   else { // Not expecting anything else

  ShenandoahFreeSet* free_set = _heap->free_set();
  ShenandoahCollectionSet* cset = _heap->collection_set();
  size_t cset_region_count = cset->count();

  size_t num_no_fwt_regions = 0;
  size_t num_fwt_regions = 0;

  // In first pass, move all Retiree_FWT and Abandoned and Prepared_NO_FWT to the no_table_region_slots.

  // In this loop, we do the following
  // 1. Remove Abandoned regions from the early-recycled regions array. They do not participate in early-recycle accounting.
  // 2. Only FWT regions are Retired regions. Keep them at the front of queue.
  // 3. Also keep Published_FWT regions to the front of queue
  // 4. Move all no-table regions (Prepared_NO_FWT) to the end of the early_recycled_regions array
  size_t cset_region_slots_to_examine = cset_region_count;
  _early_recycled_no_table_benched_used = 0;
  for (size_t i = 0; i < cset_region_slots_to_examine; i++) {
    ShenandoahHeapRegion* r = get_tlab_region(i);
    ShenandoahEarlyRecycleStatus status = r->get_early_recycle_status();
    if (r->has_self_forwards()) {
      // Self-forwarding is detected before any choice to early recycle with or without forweard table.
      assert(status == ShenandoahEarlyRecycleStatus::Abandoned, "Consistency");
    }
    switch (status) {
      case ShenandoahEarlyRecycleStatus::Retired_NO_FWT:
        // No NO_FWT allocations during evacuation, so no retirment
      case ShenandoahEarlyRecycleStatus::Planned_NO_FWT:
      case ShenandoahEarlyRecycleStatus::Claimed_NO_FWT:
      case ShenandoahEarlyRecycleStatus::Planned_FWT:
      case ShenandoahEarlyRecycleStatus::Prepared_FWT:
      case ShenandoahEarlyRecycleStatus::Publishing_FWT:
      case ShenandoahEarlyRecycleStatus::Claimed_FWT:
      default:
        assert(false, "Should not see state %s for region %zu at start of update refs",
               ShenandoahEarlyRecycleInfo<true>::status_name(r->get_early_recycle_status()), r->index());
        break;
            
      case ShenandoahEarlyRecycleStatus::Prepared_NO_FWT:
      {
        ShenandoahHeapRegion* overwrite_region = cset->cset_region(--cset_region_slots_to_examine);
        save_no_table_region(num_no_fwt_regions++, r);
        _early_recycled_no_table_benched_used += r->used_with_reserve<false>();
        // Decrement i so we will process overwrite_region on next iteration of this loop
        set_tlab_region_slot(i--, overwrite_region);
        break;
      }
      case ShenandoahEarlyRecycleStatus::Abandoned:
      {
        // The last shall become first. Mimic the pattern of Prepared_NO_FWT regions, but don't bother to save
        // the Abandoned region into the table.
        ShenandoahHeapRegion* last_region_to_examine = cset->cset_region(--cset_region_slots_to_examine);
        set_tlab_region_slot(i--, last_region_to_examine);
        break;
      }

      case ShenandoahEarlyRecycleStatus::Published_FWT:
      case ShenandoahEarlyRecycleStatus::Retired_FWT:
        set_tlab_region_slot(num_fwt_regions++, r);
        break;
    }
  }

  initialize_recycled_region_arrays(num_fwt_regions, num_no_fwt_regions);
  _early_recycled_no_table_benched_regions_count = num_no_fwt_regions;

  // Properly insert the no-table regions into no-table set, retiring any that have insufficient allocation gaps.
  size_t num_no_table_retired = 0;
  // Initially sort the no-table array according to mark-word conflicts so that we can prioritize no-table allocations
  // from regions with lowest mark-word density. The region with the lowest mark words should be the last region
  // in this array segment. This will be the first no-table region from which we will make allocations.
  sort_early_recycle_no_table_for_update_refs(num_no_fwt_regions);
#undef KELVIN_NO_TABLE
#ifdef KELVIN_NO_TABLE
  log_info(gc)("We have sorted %zu no-table regions by increasing mark words", num_no_fwt_regions);
  for (size_t i = 0; i < num_no_fwt_regions; i++) {
    ShenandoahHeapRegion* r = get_no_table_region(i);
    log_info(gc)("No-Table Region %zu has %u mark words", r->index(), r->get_mark_words<false>());
  }
#endif

  assert(num_no_fwt_regions == total_no_table_regions(), "sanity");
  size_t initial_active_no_table_regions =
    (num_no_fwt_regions >= TargetNumActiveNoTableRegions)? TargetNumActiveNoTableRegions: num_no_fwt_regions;

#ifdef KELVIN_DEBUG_NO_TABLE
  log_info(gc)("initialize_recycled_regions_array() makes active %zu no-table regions", initial_active_no_table_regions);
#endif

  size_t num_active_no_table_regions = 0;
  size_t num_retired_no_table_regions = 0;
  // Initially, all no-table regions sit on the "bench", waiting to be "activated". We keep only a small number of
  // no-table early-recycled region active at a time. This reduces the effort required to maintain the sorted heap
  // of allocatable regions. Note that there is waste typically associated with skipping over mark words whenever we
  // allocate within a no-table early recycle region. Restricting the number of "active" regions reduces the number
  // of regions that hold this waste, improving the likelihood that we will be able to reclaim all of this localized
  // waste as "garbage" during the next GC cycle. If the waste were scattered among hundreds of regions, many of those
  // regions would most likely fail to qualify for collection set selection in the next GC cycle.

  // Here, we "activate" up to initial_active_no_table_regions by inserting some of the "benched" regions.  Within the loop:
  //   _early_recycled_no_table_regions [0, num_active_no_table_regions) hold no-table regions that have been activated
  //   _early_recycled_no_table_regions [i, num_no_fwt_regions) hold no-table regions that are "on the bench".
  //   if all of the benched regions processed were successfully activated, then num_active_no_table_regions equals i.
  //   if N processed benched regions failed to be successfully activated, then:
  //     num_retired_no_table_regions == N
  //     _early_recycled_no_table_regions [initial_active_no_table_regions, initial_active_no_table_regions + N) hold retired
  //       regions
  //     Unprocessed benched regions are found at _early_recycled_no_table_regions [i, initial_active_no_table_regions) and
  //       at _early_recycled_no_table_regions [iniial_active_no_table_regions + N, _early_recycled_no_table_total_regions_count)
  //
  // At initialization:
  //  _early_recycled_no_table_retired_regions is an alias for &_early_recycled_no_table_regions[initial_active_no_table_regions]
  //  This same location holds the planned first benched region following initialization.
  //
  // In the ideal (and most common) scenario. the first initial_active_no_table_regions in the _early_recycled_no_table_regions
  // segment of the array are all made active by the following loop.
  //
  // If the first num_active_no_table_regions in the no-table regions originally held in the array are all activated, the
  // following loop ends with:
  //   num_active_no_table_regions == initial_active_no_table_regions
  //   _early_recycled_no_table_regions[0, num_active_no_table_regions) hold activated regions as a "heap", sorted by
  //     size of next available allocation gap (between mark words) within the region
  //   _early_recycled_no_table_regions_count == num_active_no_table_regions
  //   &_early_recycled_no_table_retired_regions[0] == &_early_recycled_no_table_regions[num_active_no_table_regions]
  //   _early_recycled_no_table_retired_regions_count = 0;
  //   benched regions are found between [early_recycled_no_table_retired_regions[0], _early_recycled_no_table_regions_end]
  //
  //   Each time we fail to activate a candidate benched region, we exchange that region with the first benched region
  //   following the retired-no-table segment, and then insert the failed candidate into the retired-no-table segment.
  //
  //   If we fail to activate a candidate benched region and there are no more candidate benched regions following the
  //   retired-no-table segment with which to exchange the candidate, we exchange with the last candidate that precedes
  //   the retired-no-table segment, adjust the retired-not-table-segment forward by one array slot, shrink the target
  //   initial_active_no_table_regions count, and insert the failed candidate into the retired-no-table segment.
  //
  //   If fail to activate the last candidate benched region that precedes the retired-no-table segment and there are no
  //   no more candidate benched regions following the retired-no-table-segment, we simply insert this failed candidate
  //   into the retired-no-table segment, shrinking the initial_active_no_table_regions count.  We are done.  There are
  //   no more candidate regions to be processed.
  size_t i = 0;
  // Loop terminates because we've successfully activated the intended number of no-table regions.  Note that
  // we sometimes choose to decrease the intended no-table region activations in order to terminate this loop.
  size_t original_initial_active_no_table_regions = initial_active_no_table_regions;
  while (i < initial_active_no_table_regions) {
    // No-table region i is not yet active.  It is on the bench.
    ShenandoahHeapRegion* r = get_no_table_region(i);
    assert(r->was_early_recycled_without_fwd_table(), "Precondition");
    assert(r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Prepared_NO_FWT,
           "No no-table retirement or allocations during evacuation");
    assert(r->top() == r->bottom(), "Expecting virgin no-table region here");
    _early_recycled_no_table_benched_regions_count--;
    _early_recycled_no_table_benched_used -= r->used_with_reserve<false>();
    size_t size = scan_reuse_gap(r, r->top(), PLAB::min_size());
    if (size >= PLAB::min_size()) {
      insert_no_table_region(r, size);
      num_active_no_table_regions++;
      recycled_regions++;
      i++;
    } else {
      // When we retire this region, we may overwrite an existing benched candidate.  Preserve the overwritten region.
      size_t overwrite_index = initial_active_no_table_regions + num_retired_no_table_regions;
      ShenandoahHeapRegion* overwritten_candidate;
      if (overwrite_index >= _early_recycled_no_table_total_regions_count) {
        assert(_early_recycled_no_table_retired_regions == &_early_recycled_no_table_regions[initial_active_no_table_regions],
               "Loop invariant");
        // There are no more candidates following the retired-no-table segment. We don't have enough regions to successfully
        // activate the originally planned number.  Decrease initial_active_no_table_regions so the loop can terminate.
        initial_active_no_table_regions--;
        // When we retire region r, we will overwrite the entry that is the new value of initial_active_no_table_regions.
        overwrite_index = initial_active_no_table_regions;
        if (i < overwrite_index) {
          overwritten_candidate = get_no_table_region(overwrite_index);
        } else {
          // When we insert region r into the retired-no-table segment, it will overwrite the same array slot that holds r.
          // There is no need to "preserve the overwritten region" specially as the overwritten region is being retired.
          overwritten_candidate = nullptr;
        }
      } else {
        overwritten_candidate = get_no_table_region(overwrite_index);
      }
      r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Retired_NO_FWT);
      insert_no_table_retired_region(r);
      num_retired_no_table_regions++;
      if (overwritten_candidate != nullptr) {
        // Process the overwritten region on next iteration of this loop; do not increment i.
        set_no_table_region_slot(i, overwritten_candidate);
      } else {
        // We are overwriting the same slot that was just processed.
        // Above, we decreased initial_active_no_table_regions so the loop will terminate and not iterate.
      }
    }
  }
  assert((num_no_table_regions() == original_initial_active_no_table_regions) ||
         (num_no_table_regions() + num_retired_no_table_regions == _early_recycled_no_table_total_regions_count), "Postcondition");
  assert(num_no_table_regions() <= initial_active_no_table_regions, "Sanity");
  assert((num_no_table_regions() == initial_active_no_table_regions) || (num_retired_no_table_regions > 0), "Consistency");

  // Now, sift fwt tables into TLAB-allocatable, shared-allocatable, and retired.
  size_t num_shared_alloc = 0;
  size_t num_tlab = 0;
  size_t num_fwt_retired = 0;
  for (size_t i = 0; i + num_fwt_retired + num_shared_alloc < num_fwt_regions; i++) {
    ShenandoahHeapRegion* r = free_set->get_tlab_region(i);
    ShenandoahEarlyRecycleStatus status = r->get_early_recycle_status();
    assert(status != ShenandoahEarlyRecycleStatus::Abandoned, "Drop Abandoned above");
    if (status == ShenandoahEarlyRecycleStatus::Retired_FWT) {
      // We may overwrite the "last" tlab region when we insert r into retired range
      ShenandoahHeapRegion* overwrite_region = get_tlab_region(num_fwt_regions - (num_fwt_retired + num_shared_alloc + 1));
      insert_retired_region(r);
      // Decrement i so we can process the overwrite_region on next iteration
      set_tlab_region_slot(i--, overwrite_region);
      num_fwt_retired++;
    } else {
      assert(status == ShenandoahEarlyRecycleStatus::Published_FWT, "Precondition");
      // Decide whether we need to retire this region
      if (too_small_for_plab<true>(r)) {
        // We may overwrite the "last" tlab region when we insert r into retired range
        ShenandoahHeapRegion* overwrite_region = get_tlab_region(num_fwt_regions - (num_fwt_retired + num_shared_alloc + 1));
        r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Retired_FWT);
        insert_retired_region(r);
        // Decrement i so we can process the overwrite_region on next iteration
        set_tlab_region_slot(i--, overwrite_region);
        num_fwt_retired++;
      } else {
        recycled_regions++;
        // Decide whether this is TLAB or shared alloecatable?
        size_t potential_tlab_size = fwt_tlab_available_size(r);
        if (potential_tlab_size >= PLAB::min_size()) {
          insert_tlab_region(r, potential_tlab_size);
          num_tlab++;
        } else {
          // We may overwrite the "last" tlab region when we insert r into shared-allocation range
          ShenandoahHeapRegion* overwrite_region = get_tlab_region(num_fwt_regions - (num_fwt_retired + num_shared_alloc + 1));
          insert_shared_alloc_region(r);
          // Decrement i so we can process the overwrite_region on next iteration
          set_tlab_region_slot(i--, overwrite_region);
          num_shared_alloc++;
        }
      }
    }
  }

  if (recycled_regions > 0) {
    _allocating_from_early_recycled_regions = true;
    size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
    log_info(gc)("Recycled %zu FWT regions with capacity %zu bytes, TLAB: (%zu, %zu) Shared: (%zu , %zu)",
                 num_tlab + num_shared_alloc, early_recycled_tlab_capacity() + early_recycled_shared_alloc_capacity(),
                 num_tlab, early_recycled_tlab_capacity() - early_recycled_tlab_used(),
                 num_shared_alloc, early_recycled_shared_alloc_capacity() - early_recycled_shared_alloc_used());
    log_info(gc)("Retired %zu FWT regions with capacity: %zu bytes, used: %zu bytes",
                 num_fwt_retired, num_fwt_retired * region_size_bytes, early_recycled_retired_used());
    log_info(gc)("Recycled %zu no-table regions with capacity %zu bytes, used: %zu",
                 num_no_fwt_regions, num_no_fwt_regions * region_size_bytes, early_recycled_no_table_retired_used());
  }
}

void ShenandoahFreeSet::remove_region_from_freeset_partitions(ShenandoahHeapRegion* r) {
  shenandoah_assert_heaplocked();
  assert(r->was_early_recycled(), "Precondition");
  r->capture_original_affiliation();
  // Treat region as FREE until we allocate, at which it becomes OLD_GENERATION or YOUNG_GENERATION
  r->set_affiliation(ShenandoahAffiliation::FREE);
  assert(membership(r->index()) == ShenandoahFreeSetPartitionId::NotFree, "cset regions should be in the NotFree partition");
}


template <bool has_fwd_table>
bool ShenandoahFreeSet::recycle_during_evacuation(ShenandoahHeapRegion *r) {
  shenandoah_assert_heaplocked();
  if (ShenandoahCSetAllocation) {
    size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
    size_t available = region_size_bytes - byte_size(r->alloc_end<has_fwd_table>(), r->end());
    bool reuse_body = available >= PLAB::min_size() * HeapWordSize;
    r->recycle_early<has_fwd_table>(reuse_body);
    if (!reuse_body) {
      log_info(gc)(" %s region %zu has only %zu available, so not going to make this free: capacity: %zu, tail_bytes: %zu",
                   r->is_or_was_young()? "young": "old", r->index(), available, r->capacity(), r->reserved_bytes<true>());
      return false;
    }
    remove_region_from_freeset_partitions(r);
    return true;
  } else {
    return false;
  }
}

// This is called at the end of update refs.  We no longer need the forwarding table and can allocate over its memory.
void ShenandoahFreeSet::finish_recycle_of_one_cset_region(ShenandoahHeapRegion* r, size_t& released_regions,
                                                          size_t& released_bytes, size_t& emptied_regions,
                                                          size_t& early_recycled_allocation_regions) {
  ShenandoahFreeSetPartitionId p = _partitions.membership(r->index());
  size_t tail = r->was_early_recycled_with_fwd_table()? r->reserved_bytes<true>(): r->reserved_bytes<false>();
  size_t region_free = r->free();
  assert(tail <= region_free, "Region free is how much memory can be allocated in this region after repurposing the fwt");
  assert(p == ShenandoahFreeSetPartitionId::NotFree, "Early recycled regions are not in free-set partitions");
  if (r->was_early_recycled()) {
    // Some regions that would otherwise qualify to be early recycled are not recycled due to pinning.

    // See shenandoahDegeneratedGC.cpp, around line 248
    // IIUC, the only way for a cset region to become pinned is if a reference to an object within the region is
    // leaked during OOM during evac protocol. This leaked object might get pinned, causing the cset region to be pinned.
    // This will not happen after integration of https://github.com/openjdk/jdk/pull/31797
    //
    // Before integration of PR31797, if this were to happen, the degen cycle would escalate to FULL GC, and there would
    // be no early recycling of regions.
    size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
    if (ShenandoahCSetAllocation) {
      size_t early_recycle_allocated = (r->top() - r->bottom()) * HeapWordSize;
      p = ShenandoahFreeSetPartitionId::Mutator;
      if (early_recycle_allocated > 0) {
        assert(r->is_regular() || r->is_regular_pinned(), "Should be made regular before we get here");
        early_recycled_allocation_regions++;
        bool no_usable_space = (r->free() < PLAB::min_size() * HeapWordSize);
        size_t used_by = no_usable_space ? region_size_bytes : early_recycle_allocated;
        assert(r->is_affiliated(), "Precondition");
        ShenandoahFreeSetPartitionId final_partition =
          r->is_young()? ShenandoahFreeSetPartitionId::Mutator: ShenandoahFreeSetPartitionId::OldCollector;
        ShenandoahFreeSetPartitionId original_partition = r->original_affiliation() == YOUNG_GENERATION?
          ShenandoahFreeSetPartitionId::Mutator: ShenandoahFreeSetPartitionId::OldCollector;
        _partitions.raw_assign_membership(r->index(), final_partition);
        if (final_partition != original_partition) {
          _partitions.transfer_used_capacity_from_to(original_partition, final_partition, 1);
        }
        if (used_by < region_size_bytes) {
          _partitions.decrease_used(final_partition, region_size_bytes - used_by);
        }
      } else {
        assert(r->affiliation() == ShenandoahAffiliation::FREE, "Early recycled region should be FREE at start of update refs");
        assert(r->is_trash(), "Should be made trash before we get here");
        assert(r->original_affiliation() == YOUNG_GENERATION, "Assume old regions are not early recycled");
        // If we decide to early recycle old regions, we need to check original affiliation and assign to OldCollector
        // partition if original_affiliation is old.
        _partitions.raw_assign_membership(r->index(), ShenandoahFreeSetPartitionId::Mutator);
      }
      released_regions++;
      released_bytes += tail;
    }
  }
  r->teardown_reuse_state();

  if ((p != ShenandoahFreeSetPartitionId::NotFree) && r->is_empty()) {
    // For proper accounting, trash regions must remain as affiliated until they are recycled.
    _partitions.increase_empty_region_counts(p, 1);
    emptied_regions++;
  }
  else if ((p != ShenandoahFreeSetPartitionId::NotFree) && r->is_trash()) {
    // In this case, increment emptied_regions so that we recompute total_affiliated but do not adjust empty_region_counts(p)
    emptied_regions++;
  }
}

void ShenandoahFreeSet::finish_cset_region_recycling() {
  shenandoah_assert_heaplocked();
  ShenandoahCollectionSet* cset = _heap->collection_set();
  size_t released_regions = 0;
  size_t released_bytes   = 0;
  size_t emptied_regions  = 0;
  size_t early_recycled_allocation_regions = 0;
  size_t num_regions = _heap->num_regions();

  // KELVIN TODO
  //  MAYBE WE CAN ITERATE OVER THE SMALLER NUMBER OF REGIONS IN THE EARLY_RECYCLED_REGIONS ARRAY.
  //  PROBABLY NOT, BECAUSE SOME CSET REGIONS MAY FAIL TO QUALIFY FOR EARLY RECYCLING.
  //  BUT WE SHOULD BE ABLE TO ITERATE OVER THE CSET.

  for (size_t idx = 0; idx < num_regions; idx++) {
    if (!cset->is_in(idx)) continue;

    ShenandoahHeapRegion* r = _heap->get_region(idx);
    if (!cset->is_reusable(r)) continue;

    finish_recycle_of_one_cset_region(r, released_regions, released_bytes, emptied_regions, early_recycled_allocation_regions);
  }

  // We're no longer allocating from early recycled regions.
  _allocating_from_early_recycled_regions = false;
  clear_early_recycling_totals();
  log_info(gc)("Released FWT tails for %zu regions, freeing %zu%s (emptied regions: %zu, early allocated regions: %zu)",
               released_regions,
               byte_size_in_proper_unit(released_bytes), proper_unit_for_byte_size(released_bytes),
               emptied_regions, early_recycled_allocation_regions);
  recompute_total_used</* UsedByMutatorChanged */ true,
                       /* UsedByCollectorChanged */ true,
                       /* UsedByOldCollectorChanged */ true>();
  if (emptied_regions + early_recycled_allocation_regions > 0) {
    // The early recycled cset regions may have originated in young or old.  Recompute everything.
    recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollectorEmptiesChanged */ true,
                               /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                               /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ true,
                               /* AffiliatedChangesAreYoungNeutral */ false,
                               /* AffiliatedChangesAreGlobalNeutral */ false,
                               /* UnaffiliatedChangesAreYoungNeutral */ false>();
  }
}

void ShenandoahFreeSet::stop_allocating_from_early_recycled_regions() {
  ShenandoahHeapLocker locker(_heap->lock());
  _allocating_from_early_recycled_regions = false;
}

// Overwrite arguments to represent the amount of memory in each generation that is about to be recycled
void ShenandoahFreeSet::prepare_to_rebuild(size_t &young_trashed_regions, size_t &old_trashed_regions,
                                           size_t &first_old_region, size_t &last_old_region, size_t &old_region_count) {
  shenandoah_assert_heaplocked();
  assert(rebuild_lock() != nullptr, "sanity");
  rebuild_lock()->lock(false);
  // Drop cached alloc regions before clearing partition state — partition membership
  // is about to change and would invalidate the cached regions.
  _heap->allocator()->release_alloc_regions();
  // This resets all state information, removing all regions from all sets.
  clear();
  log_debug(gc, free)("Rebuilding FreeSet");

  // Place regions that have alloc_capacity into the old_collector set if they identify as is_old() or the
  // mutator set otherwise.  All trashed (cset) regions are affiliated young and placed in mutator set.  Save the
  // allocatable words in mutator partition in state variable.
  _prepare_to_rebuild_mutator_free = find_regions_with_alloc_capacity(young_trashed_regions, old_trashed_regions,
                                                                      first_old_region, last_old_region, old_region_count);
}

// Return mutator free
void ShenandoahFreeSet::finish_rebuild(size_t young_trashed_regions, size_t old_trashed_regions, size_t old_region_count) {
  shenandoah_assert_heaplocked();
  size_t young_reserve(0), old_reserve(0);

  if (_heap->mode()->is_generational()) {
    compute_young_and_old_reserves(young_trashed_regions, old_trashed_regions, young_reserve, old_reserve);
  } else {
    young_reserve = (_heap->max_capacity() / 100) * ShenandoahEvacReserve;
    old_reserve = 0;
  }

  // Move some of the mutator regions into the Collector and OldCollector partitions in order to satisfy
  // young_reserve and old_reserve.
  reserve_regions(young_reserve, old_reserve, old_region_count);
  _total_young_regions = _heap->num_regions() - old_region_count;
  _total_global_regions = _heap->num_regions();
  establish_old_collector_alloc_bias();

  // Release the rebuild lock now.  What remains in this function is read-only
  rebuild_lock()->unlock();
  _partitions.assert_bounds();
  log_status();
  if (_heap->mode()->is_generational()) {
    // Clear the region balance until it is adjusted in preparation for a subsequent GC cycle.
    _heap->old_generation()->set_region_balance(0);
  }
}


// Reduce old reserve (when there are insufficient resources to satisfy the original request).
void ShenandoahFreeSet::reduce_old_reserve(size_t adjusted_old_reserve, size_t requested_old_reserve) {
  ShenandoahOldGeneration* const old_generation = _heap->old_generation();
  size_t requested_promoted_reserve = old_generation->get_promoted_reserve();
  size_t requested_old_evac_reserve = old_generation->get_evacuation_reserve();
  assert(adjusted_old_reserve < requested_old_reserve, "Only allow reduction");
  assert(requested_promoted_reserve + requested_old_evac_reserve >= adjusted_old_reserve, "Sanity");
  size_t delta = requested_old_reserve - adjusted_old_reserve;

  if (requested_promoted_reserve >= delta) {
    requested_promoted_reserve -= delta;
    old_generation->set_promoted_reserve(requested_promoted_reserve);
  } else {
    delta -= requested_promoted_reserve;
    requested_promoted_reserve = 0;
    requested_old_evac_reserve -= delta;
    old_generation->set_promoted_reserve(requested_promoted_reserve);
    old_generation->set_evacuation_reserve(requested_old_evac_reserve);
  }
}

// Reduce young reserve (when there are insufficient resources to satisfy the original request).
void ShenandoahFreeSet::reduce_young_reserve(size_t adjusted_young_reserve, size_t requested_young_reserve) {
  ShenandoahYoungGeneration* const young_generation = _heap->young_generation();
  assert(adjusted_young_reserve < requested_young_reserve, "Only allow reduction");
  young_generation->set_evacuation_reserve(adjusted_young_reserve);
}

/**
 * Set young_reserve_result and old_reserve_result to the number of bytes that we desire to set aside to hold the
 * results of evacuation to young and old collector spaces respectively during the next evacuation phase.  Overwrite
 * old_generation region balance in case the original value is incompatible with the current reality.
 *
 * These values are determined by how much memory is currently available within each generation, which is
 * represented by:
 *  1. Memory currently available within old and young
 *  2. Trashed regions currently residing in young and old, which will become available momentarily
 *  3. The value of old_generation->get_region_balance() which represents the number of regions that we plan
 *     to transfer from old generation to young generation. At the end of each GC cycle, we reset region_balance
 *     to zero. As we prepare to rebuild free set at the end of update-refs, we call
 *     ShenandoahGenerationalHeap::compute_old_generation_balance() to compute a new value of region_balance.
 *     This allows us to expand or shrink the size of the Old Collector reserves based on anticipated needs of
 *     the next GC cycle.
 */
void ShenandoahFreeSet::compute_young_and_old_reserves(size_t young_trashed_regions, size_t old_trashed_regions,
                                                       size_t& young_reserve_result, size_t& old_reserve_result) const {
  shenandoah_assert_generational();
  shenandoah_assert_heaplocked();
  const size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
  ShenandoahOldGeneration* const old_generation = _heap->old_generation();
  size_t old_available = old_generation->available();
  size_t old_unaffiliated_regions = old_generation->free_unaffiliated_regions();
  ShenandoahYoungGeneration* const young_generation = _heap->young_generation();
  size_t young_capacity = young_generation->max_capacity();
  size_t young_unaffiliated_regions = young_generation->free_unaffiliated_regions();

  // Add in the regions we anticipate to be freed by evacuation of the collection set
  old_unaffiliated_regions += old_trashed_regions;
  old_available += old_trashed_regions * region_size_bytes;
  young_unaffiliated_regions += young_trashed_regions;

  assert(young_capacity >= young_generation->used(),
         "Young capacity (%zu) must exceed used (%zu)", young_capacity, young_generation->used());

  size_t young_available = young_capacity - young_generation->used();
  young_available += young_trashed_regions * region_size_bytes;

  assert(young_available >= young_unaffiliated_regions * region_size_bytes, "sanity");
  assert(old_available >= old_unaffiliated_regions * region_size_bytes, "sanity");

  // Consult old-region balance to make adjustments to current generation capacities and availability.
  // The generation region transfers take place after we rebuild.  old_region_balance represents number of regions
  // to transfer from old to young.
  ssize_t old_region_balance = old_generation->get_region_balance();
  if (old_region_balance != 0) {
#ifdef ASSERT
    if (old_region_balance > 0) {
      assert(old_region_balance <= checked_cast<ssize_t>(old_unaffiliated_regions),
             "Cannot transfer %zd regions that are affiliated (old_trashed: %zu, old_unaffiliated: %zu)",
             old_region_balance, old_trashed_regions, old_unaffiliated_regions);
    } else {
      assert(0 - old_region_balance <= checked_cast<ssize_t>(young_unaffiliated_regions),
             "Cannot transfer regions that are affiliated");
    }
#endif

    ssize_t xfer_bytes = old_region_balance * checked_cast<ssize_t>(region_size_bytes);
    old_available -= xfer_bytes;
    old_unaffiliated_regions -= old_region_balance;
    young_available += xfer_bytes;
    young_capacity += xfer_bytes;
    young_unaffiliated_regions += old_region_balance;
  }

  // All allocations taken from the old collector set are performed by GC, generally using PLABs for both
  // promotions and evacuations.  The partition between which old memory is reserved for evacuation and
  // which is reserved for promotion is enforced using thread-local variables that prescribe intentions for
  // each PLAB's available memory.
  const size_t promoted_reserve = old_generation->get_promoted_reserve();
  const size_t old_evac_reserve = old_generation->get_evacuation_reserve();
  young_reserve_result = young_generation->get_evacuation_reserve();
  old_reserve_result = promoted_reserve + old_evac_reserve;
  assert(old_reserve_result + young_reserve_result <= old_available + young_available,
         "Cannot reserve (%zu + %zu + %zu) more than is available: %zu + %zu",
         promoted_reserve, old_evac_reserve, young_reserve_result, old_available, young_available);

  // Old available regions that have less than PLAB::min_size() of available memory are not placed into the OldCollector
  // free set.  Because of this, old_available may not have enough memory to represent the intended reserve.  Adjust
  // the reserve downward to account for this possibility. This loss is part of the reason why the original budget
  // was adjusted with ShenandoahOldEvacWaste and ShenandoahOldPromoWaste multipliers.
  if (old_reserve_result >
      _partitions.available_in(ShenandoahFreeSetPartitionId::OldCollector) + old_unaffiliated_regions * region_size_bytes) {
    old_reserve_result =
      _partitions.available_in(ShenandoahFreeSetPartitionId::OldCollector) + old_unaffiliated_regions * region_size_bytes;
  }

  if (young_reserve_result > young_unaffiliated_regions * region_size_bytes) {
    young_reserve_result = young_unaffiliated_regions * region_size_bytes;
  }
}

// Having placed all regions that have allocation capacity into the mutator set if they identify as is_young()
// or into the old collector set if they identify as is_old(), move some of these regions from the mutator set
// into the collector set or old collector set in order to assure that the memory available for allocations within
// the collector set is at least to_reserve and the memory available for allocations within the old collector set
// is at least to_reserve_old.
//
// Returns total mutator alloc capacity, in words.
size_t ShenandoahFreeSet::reserve_regions(size_t to_reserve, size_t to_reserve_old, size_t &old_region_count) {
  const size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
  size_t mutator_allocatable_words = _prepare_to_rebuild_mutator_free;

  idx_t mutator_low_idx = _partitions.max();
  idx_t mutator_high_idx = -1;
  idx_t mutator_empty_low_idx = _partitions.max();
  idx_t mutator_empty_high_idx = -1;

  idx_t collector_low_idx = _partitions.max();
  idx_t collector_high_idx = -1;
  idx_t collector_empty_low_idx = _partitions.max();
  idx_t collector_empty_high_idx = -1;

  idx_t old_collector_low_idx = _partitions.max();
  idx_t old_collector_high_idx = -1;
  idx_t old_collector_empty_low_idx = _partitions.max();
  idx_t old_collector_empty_high_idx = -1;

  size_t used_to_collector = 0;
  size_t used_to_old_collector = 0;
  size_t regions_to_collector = 0;
  size_t regions_to_old_collector = 0;
  size_t empty_regions_to_collector = 0;
  size_t empty_regions_to_old_collector = 0;

  size_t old_collector_available = _partitions.available_in(ShenandoahFreeSetPartitionId::OldCollector);
  size_t collector_available = _partitions.available_in(ShenandoahFreeSetPartitionId::Collector);

  for (size_t i = _heap->num_regions(); i > 0; i--) {
    idx_t idx = i - 1;
    ShenandoahHeapRegion* r = _heap->get_region(idx);
    if (_partitions.in_free_set(ShenandoahFreeSetPartitionId::Mutator, idx)) {
      // Note: trashed regions have region_size_bytes alloc capacity.
      size_t ac = alloc_capacity(r);
      assert (ac > 0, "Membership in free set implies has capacity");
      assert (!r->is_old() || r->is_trash(), "Except for trash, mutator_is_free regions should not be affiliated OLD");

      bool move_to_old_collector = old_collector_available < to_reserve_old;
      bool move_to_collector = collector_available < to_reserve;

      if (move_to_old_collector) {
        // We give priority to OldCollector partition because we desire to pack OldCollector regions into higher
        // addresses than Collector regions.  Presumably, OldCollector regions are more "stable" and less likely to
        // be collected in the near future.
        if (r->is_trash() || !r->is_affiliated()) {
          // OLD regions that have available memory are already in the old_collector free set.
          assert(r->is_empty_or_trash(), "Not affiliated implies region %zu is empty", r->index());
          old_collector_low_idx        = MIN2(old_collector_low_idx,        idx);
          old_collector_high_idx       = MAX2(old_collector_high_idx,       idx);
          old_collector_empty_low_idx  = MIN2(old_collector_empty_low_idx,  idx);
          old_collector_empty_high_idx = MAX2(old_collector_empty_high_idx, idx);
          used_to_old_collector +=
            _partitions.move_from_partition_to_partition_with_deferred_accounting(idx, ShenandoahFreeSetPartitionId::Mutator,
                                                                                  ShenandoahFreeSetPartitionId::OldCollector, ac);
          old_collector_available += ac;
          regions_to_old_collector++;
          empty_regions_to_old_collector++;

          log_trace(gc, free)("  Shifting region %zu from mutator_free to old_collector_free", idx);
          log_trace(gc, free)("  Shifted Mutator range [%zd, %zd],"
                              "  Old Collector range [%zd, %zd]",
                              _partitions.leftmost(ShenandoahFreeSetPartitionId::Mutator),
                              _partitions.rightmost(ShenandoahFreeSetPartitionId::Mutator),
                              _partitions.leftmost(ShenandoahFreeSetPartitionId::OldCollector),
                              _partitions.rightmost(ShenandoahFreeSetPartitionId::OldCollector));
          old_region_count++;
          assert(ac == ShenandoahHeapRegion::region_size_bytes(), "Cannot move to old unless entire region is in alloc capacity");
          mutator_allocatable_words -= ShenandoahHeapRegion::region_size_words();
          continue;
        }
      }

      if (move_to_collector) {
        // Note: In a previous implementation, regions were only placed into the survivor space (collector_is_free) if
        // they were entirely empty.  This has the effect of causing new Mutator allocation to reside next to objects
        // that have already survived at least one GC, mixing ephemeral with longer-lived objects in the same region.
        // Any objects that have survived a GC are less likely to immediately become garbage, so a region that contains
        // survivor objects is less likely to be selected for the collection set.  This alternative implementation allows
        // survivor regions to continue accumulating other survivor objects, and makes it more likely that ephemeral objects
        // occupy regions comprised entirely of ephemeral objects.  These regions are highly likely to be included in the next
        // collection set, and they are easily evacuated because they have low density of live objects.
        collector_low_idx  = MIN2(collector_low_idx,  idx);
        collector_high_idx = MAX2(collector_high_idx, idx);
        if (ac == region_size_bytes) {
          collector_empty_low_idx  = MIN2(collector_empty_low_idx,  idx);
          collector_empty_high_idx = MAX2(collector_empty_high_idx, idx);
          empty_regions_to_collector++;
        }
        used_to_collector +=
          _partitions.move_from_partition_to_partition_with_deferred_accounting(idx, ShenandoahFreeSetPartitionId::Mutator,
                                                                                ShenandoahFreeSetPartitionId::Collector, ac);
        collector_available += ac;
        regions_to_collector++;

        log_trace(gc, free)("  Shifting region %zu from mutator_free to collector_free", idx);
        log_trace(gc, free)("  Shifted Mutator range [%zd, %zd],"
                            "  Collector range [%zd, %zd]",
                            _partitions.leftmost(ShenandoahFreeSetPartitionId::Mutator),
                            _partitions.rightmost(ShenandoahFreeSetPartitionId::Mutator),
                            _partitions.leftmost(ShenandoahFreeSetPartitionId::OldCollector),
                            _partitions.rightmost(ShenandoahFreeSetPartitionId::OldCollector));

        mutator_allocatable_words -= ac / HeapWordSize;
        continue;
      }

      // Mutator region is not moved to Collector or OldCollector. Still, do the accounting.
      mutator_low_idx  = MIN2(mutator_low_idx,  idx);
      mutator_high_idx = MAX2(mutator_high_idx, idx);
      if (ac == region_size_bytes) {
        mutator_empty_low_idx  = MIN2(mutator_empty_low_idx,  idx);
        mutator_empty_high_idx = MAX2(mutator_empty_high_idx, idx);
      }
    } else {
      // Region is not in Mutator partition. Do the accounting.
      ShenandoahFreeSetPartitionId p = _partitions.membership(idx);
      size_t ac = alloc_capacity(r);
      assert(ac != region_size_bytes, "Empty regions should be in Mutator partion at entry to reserve_regions");
      assert(p != ShenandoahFreeSetPartitionId::Collector, "Collector regions must be converted from Mutator regions");
      if (p == ShenandoahFreeSetPartitionId::OldCollector) {
        assert(!r->is_empty(), "Empty regions should be in Mutator partition at entry to reserve_regions");
        // This region is within the range for OldCollector partition, as established by find_regions_with_alloc_capacity()
        assert((_partitions.leftmost(ShenandoahFreeSetPartitionId::OldCollector) <= idx) &&
               (_partitions.rightmost(ShenandoahFreeSetPartitionId::OldCollector) >= idx),
               "find_regions_with_alloc_capacity() should have established this is in range");
      } else {
        assert(p == ShenandoahFreeSetPartitionId::NotFree, "sanity");
      }
    }
  }

  _partitions.decrease_used(ShenandoahFreeSetPartitionId::Mutator, used_to_old_collector + used_to_collector);
  _partitions.decrease_region_counts(ShenandoahFreeSetPartitionId::Mutator, regions_to_old_collector + regions_to_collector);
  _partitions.decrease_empty_region_counts(ShenandoahFreeSetPartitionId::Mutator,
                                           empty_regions_to_old_collector + empty_regions_to_collector);
  // decrease_capacity() also decreases available
  _partitions.decrease_capacity(ShenandoahFreeSetPartitionId::Mutator,
                                (regions_to_old_collector + regions_to_collector) * region_size_bytes);
  // increase_capacity() also increases available
  _partitions.increase_capacity(ShenandoahFreeSetPartitionId::Collector, regions_to_collector * region_size_bytes);
  _partitions.increase_region_counts(ShenandoahFreeSetPartitionId::Collector, regions_to_collector);
  _partitions.increase_empty_region_counts(ShenandoahFreeSetPartitionId::Collector, empty_regions_to_collector);
  // increase_capacity() also increases available
  _partitions.increase_capacity(ShenandoahFreeSetPartitionId::OldCollector, regions_to_old_collector * region_size_bytes);
  _partitions.increase_region_counts(ShenandoahFreeSetPartitionId::OldCollector, regions_to_old_collector);
  _partitions.increase_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector, empty_regions_to_old_collector);

  if (used_to_collector > 0) {
    _partitions.increase_used(ShenandoahFreeSetPartitionId::Collector, used_to_collector);
  }

  if (used_to_old_collector > 0) {
    _partitions.increase_used(ShenandoahFreeSetPartitionId::OldCollector, used_to_old_collector);
  }

  _partitions.establish_interval(ShenandoahFreeSetPartitionId::Mutator,
                                 mutator_low_idx, mutator_high_idx, mutator_empty_low_idx, mutator_empty_high_idx);
  _partitions.establish_interval(ShenandoahFreeSetPartitionId::Collector,
                                 collector_low_idx, collector_high_idx, collector_empty_low_idx, collector_empty_high_idx);

  _partitions.expand_interval_if_range_modifies_either_boundary(ShenandoahFreeSetPartitionId::OldCollector,
                                                                old_collector_low_idx, old_collector_high_idx,
                                                                old_collector_empty_low_idx, old_collector_empty_high_idx);

  recompute_total_used</* UsedByMutatorChanged */ true,
                       /* UsedByCollectorChanged */ true, /* UsedByOldCollectorChanged */ true>();
  recompute_total_affiliated</* MutatorEmptiesChanged */ true, /* CollecteorEmptiesChanged */true,
                             /* OldCollectorEmptiesChanged */ true, /* MutatorSizeChanged */ true,
                             /* CollectorSizeChanged */ true, /* OldCollectorSizeChanged */ true,
                             /* AffiliatedChangesAreYoungNeutral */ false, /* AffiliatedChangesAreGlobalNeutral */ false,
                             /* UnaffiliatedChangesAreYoungNeutral */ false>();
  _partitions.assert_bounds();
  if (LogTarget(Info, gc, free)::is_enabled()) {
    size_t old_reserve = _partitions.available_in(ShenandoahFreeSetPartitionId::OldCollector);
    if (old_reserve < to_reserve_old) {
      log_info(gc, free)("Wanted " PROPERFMT " for old reserve, but only reserved: " PROPERFMT,
                         PROPERFMTARGS(to_reserve_old), PROPERFMTARGS(old_reserve));
      assert(_heap->mode()->is_generational(), "to_old_reserve > 0 implies generational mode");
      reduce_old_reserve(old_reserve, to_reserve_old);
    }
    size_t reserve = _partitions.available_in(ShenandoahFreeSetPartitionId::Collector);
    if (reserve < to_reserve) {
      if (_heap->mode()->is_generational()) {
        reduce_young_reserve(reserve, to_reserve);
      }
      log_info(gc, free)("Wanted " PROPERFMT " for young reserve, but only reserved: " PROPERFMT,
                         PROPERFMTARGS(to_reserve), PROPERFMTARGS(reserve));
    }
  }
  return mutator_allocatable_words;
}

void ShenandoahFreeSet::establish_old_collector_alloc_bias() {
  ShenandoahHeap* heap = ShenandoahHeap::heap();
  shenandoah_assert_heaplocked();

  idx_t left_idx = _partitions.leftmost(ShenandoahFreeSetPartitionId::OldCollector);
  idx_t right_idx = _partitions.rightmost(ShenandoahFreeSetPartitionId::OldCollector);
  idx_t middle = (left_idx + right_idx) / 2;
  size_t available_in_first_half = 0;
  size_t available_in_second_half = 0;

  for (idx_t index = left_idx; index < middle; index++) {
    if (_partitions.in_free_set(ShenandoahFreeSetPartitionId::OldCollector, index)) {
      ShenandoahHeapRegion* r = heap->get_region((size_t) index);
      available_in_first_half += r->free();
    }
  }
  for (idx_t index = middle; index <= right_idx; index++) {
    if (_partitions.in_free_set(ShenandoahFreeSetPartitionId::OldCollector, index)) {
      ShenandoahHeapRegion* r = heap->get_region(index);
      available_in_second_half += r->free();
    }
  }

  // We desire to first consume the sparsely distributed regions in order that the remaining regions are densely packed.
  // Densely packing regions reduces the effort to search for a region that has sufficient memory to satisfy a new allocation
  // request.  Regions become sparsely distributed following a Full GC, which tends to slide all regions to the front of the
  // heap rather than allowing survivor regions to remain at the high end of the heap where we intend for them to congregate.
  _partitions.set_bias_from_left_to_right(ShenandoahFreeSetPartitionId::OldCollector,
                                          (available_in_second_half > available_in_first_half));
}

void ShenandoahFreeSet::log_status_under_lock() {
  // Must not be heap locked, it acquires heap lock only when log is enabled
  shenandoah_assert_not_heaplocked();
  if (LogTarget(Info, gc, free)::is_enabled()
      DEBUG_ONLY(|| LogTarget(Debug, gc, free)::is_enabled())) {
    ShenandoahHeapLocker locker(_heap->lock());
    log_status();
  }
}

void ShenandoahFreeSet::log_freeset_stats(ShenandoahFreeSetPartitionId partition_id, LogStream& ls) {
  size_t max_free_in_single_region = 0;
  size_t freeset_free = 0;
  size_t freeset_total_used = 0;

  for (idx_t idx = _partitions.leftmost(partition_id);
        idx <= _partitions.rightmost(partition_id); idx++) {
    if (_partitions.in_free_set(partition_id, idx)) {
      ShenandoahHeapRegion *r = _heap->get_region(idx);
      size_t free = alloc_capacity(r);
      max_free_in_single_region = MAX2(max_free_in_single_region, free);
      freeset_free += free;
      freeset_total_used += ShenandoahHeapRegion::region_size_bytes() - free;
    }
  }

  ls.print_cr("  %s partition stats: regions in capacity: %zu, regions in freeset: %zu. "
          "Used size including retired regions: " PROPERFMT ", used size in freeset: " PROPERFMT
          ". Free available size: " PROPERFMT ". Max free available in a single region: " PROPERFMT ".",
          partition_name(partition_id), _partitions.get_capacity_region_count(partition_id), _partitions.count(partition_id),
          PROPERFMTARGS(_partitions.get_used(partition_id)), PROPERFMTARGS(freeset_total_used),
          PROPERFMTARGS(freeset_free), PROPERFMTARGS(max_free_in_single_region)
          );
}

void ShenandoahFreeSet::log_status() {
  shenandoah_assert_heaplocked();

#ifdef ASSERT
  // Dump of the FreeSet details is only enabled if assertions are enabled
  LogTarget(Debug, gc, free) debug_free;
  if (debug_free.is_enabled()) {
#define BUFFER_SIZE 80
    LogStream ls(debug_free);

    char buffer[BUFFER_SIZE];
    for (uint i = 0; i < BUFFER_SIZE; i++) {
      buffer[i] = '\0';
    }


    ls.cr();
    ls.print_cr("Mutator free range [%zd..%zd] allocating from %s",
                _partitions.leftmost(ShenandoahFreeSetPartitionId::Mutator),
                _partitions.rightmost(ShenandoahFreeSetPartitionId::Mutator),
                _partitions.alloc_from_left_bias(ShenandoahFreeSetPartitionId::Mutator)? "left to right": "right to left");

    ls.print_cr("Collector free range [%zd..%zd] allocating from %s",
                _partitions.leftmost(ShenandoahFreeSetPartitionId::Collector),
                _partitions.rightmost(ShenandoahFreeSetPartitionId::Collector),
                _partitions.alloc_from_left_bias(ShenandoahFreeSetPartitionId::Collector)? "left to right": "right to left");

    ls.print_cr("Old collector free range [%zd..%zd] allocates from %s",
                _partitions.leftmost(ShenandoahFreeSetPartitionId::OldCollector),
                _partitions.rightmost(ShenandoahFreeSetPartitionId::OldCollector),
                _partitions.alloc_from_left_bias(ShenandoahFreeSetPartitionId::OldCollector)? "left to right": "right to left");
    ls.cr();
    ls.print_cr("FreeSet map legend:");
    ls.print_cr(" M/m:mutator, C/c:collector O/o:old_collector (Empty/Occupied)");
    ls.print_cr(" H/h:humongous, X/x:no alloc capacity, ~/_:retired (Old/Young)");

    for (uint i = 0; i < _heap->num_regions(); i++) {
      ShenandoahHeapRegion *r = _heap->get_region(i);
      uint idx = i % 64;
      if ((i != 0) && (idx == 0)) {
        ls.print_cr(" %6u: %s", i-64, buffer);
      }
      if (_partitions.in_free_set(ShenandoahFreeSetPartitionId::Mutator, i)) {
        size_t capacity = alloc_capacity(r);
        assert(!r->is_old() || r->is_trash(), "Old regions except trash regions should not be in mutator_free set");
        buffer[idx] = (capacity == ShenandoahHeapRegion::region_size_bytes()) ? 'M' : 'm';
      } else if (_partitions.in_free_set(ShenandoahFreeSetPartitionId::Collector, i)) {
        size_t capacity = alloc_capacity(r);
        assert(!r->is_old() || r->is_trash(), "Old regions except trash regions should not be in collector_free set");
        buffer[idx] = (capacity == ShenandoahHeapRegion::region_size_bytes()) ? 'C' : 'c';
      } else if (_partitions.in_free_set(ShenandoahFreeSetPartitionId::OldCollector, i)) {
        size_t capacity = alloc_capacity(r);
        buffer[idx] = (capacity == ShenandoahHeapRegion::region_size_bytes()) ? 'O' : 'o';
      } else if (r->is_humongous()) {
        buffer[idx] = (r->is_old() ? 'H' : 'h');
      } else if (alloc_capacity(r) == 0) {
        buffer[idx] = (r->is_old() ? 'X' : 'x');
      } else {
        buffer[idx] = (r->is_old() ? '~' : '_');
      }
    }
    uint remnant = _heap->num_regions() % 64;
    if (remnant > 0) {
      buffer[remnant] = '\0';
    } else {
      remnant = 64;
    }
    ls.print_cr(" %6u: %s", (uint) (_heap->num_regions() - remnant), buffer);
  }
#endif

  LogTarget(Info, gc, free) lt;
  if (lt.is_enabled()) {
    ResourceMark rm;
    LogStream ls(lt);

    {
      idx_t last_idx = 0;
      size_t max_contig = 0;
      size_t empty_contig = 0;

      size_t total_used_in_freeset = 0;
      size_t total_free_ext = 0;

      for (idx_t idx = _partitions.leftmost(ShenandoahFreeSetPartitionId::Mutator);
           idx <= _partitions.rightmost(ShenandoahFreeSetPartitionId::Mutator); idx++) {
        if (_partitions.in_free_set(ShenandoahFreeSetPartitionId::Mutator, idx)) {
          ShenandoahHeapRegion *r = _heap->get_region(idx);
          size_t free = alloc_capacity(r);
          size_t used_in_region = r->used();
          if (r->is_empty_or_trash()) {
            used_in_region = 0;
            total_free_ext += free;
            if (last_idx + 1 == idx) {
              empty_contig++;
            } else {
              empty_contig = 1;
            }
          } else {
            empty_contig = 0;
          }
          total_used_in_freeset += used_in_region;
          max_contig = MAX2(max_contig, empty_contig);
          last_idx = idx;
        }
      }

      size_t max_humongous = max_contig * ShenandoahHeapRegion::region_size_bytes();

      size_t total_free = available_locked() + collector_available_locked();
      total_free += old_collector_available_locked();
      ls.print("Whole heap stats: Total free: " PROPERFMT ", Total used: " PROPERFMT
               ", Max humongous allocatable: " PROPERFMT "; ",
               PROPERFMTARGS(total_free), PROPERFMTARGS(global_used()), PROPERFMTARGS(max_humongous));

      double frag_ext;
      if (total_free_ext > 0) {
        frag_ext = 100 - (100.0 * max_humongous / total_free_ext);
      } else {
        frag_ext = 0;
      }
      ls.print("External fragmentation: %.2f%%; ", frag_ext);

      double mutator_filling_percentage = 0;
      size_t mutator_partition = _partitions.count(ShenandoahFreeSetPartitionId::Mutator);
      if (mutator_partition > 0) {
        mutator_filling_percentage = 100 * (1.0 * total_used_in_freeset / mutator_partition)
                    / ShenandoahHeapRegion::region_size_bytes();
      }
      ls.print_cr("Mutator freeset filling percentage: %.2f%%", mutator_filling_percentage);
    }

    log_freeset_stats(ShenandoahFreeSetPartitionId::Mutator, ls);
    log_freeset_stats(ShenandoahFreeSetPartitionId::Collector, ls);
    if (_heap->mode()->is_generational()) {
      log_freeset_stats(ShenandoahFreeSetPartitionId::OldCollector, ls);
    }
  }
}

void ShenandoahFreeSet::decrease_humongous_waste_for_regular_bypass(ShenandoahHeapRegion*r, size_t waste) {
  shenandoah_assert_heaplocked();
  assert(_partitions.membership(r->index()) == ShenandoahFreeSetPartitionId::NotFree, "Humongous regions should be NotFree");
  ShenandoahFreeSetPartitionId p =
    r->is_old()? ShenandoahFreeSetPartitionId::OldCollector: ShenandoahFreeSetPartitionId::Mutator;
  _partitions.decrease_humongous_waste(p, waste);
  if (waste >= PLAB::min_size() * HeapWordSize) {
    _partitions.decrease_used(p, waste);
    _partitions.unretire_to_partition(r, p);
    if (r->is_old()) {
      recompute_total_used</* UsedByMutatorChanged */ false,
                           /* UsedByCollectorChanged */ false, /* UsedByOldCollectorChanged */ true>();
    } else {
      recompute_total_used</* UsedByMutatorChanged */ true,
                           /* UsedByCollectorChanged */ false, /* UsedByOldCollectorChanged */ false>();
    }
  }
  _total_humongous_waste -= waste;
}

void ShenandoahFreeSet::print_on(outputStream* out) const {
  out->print_cr("Mutator Free Set: %zu", _partitions.count(ShenandoahFreeSetPartitionId::Mutator));
  ShenandoahLeftRightIterator mutator(const_cast<ShenandoahRegionPartitions*>(&_partitions), ShenandoahFreeSetPartitionId::Mutator);
  for (idx_t index = mutator.current(); mutator.has_next(); index = mutator.next()) {
    _heap->get_region(index)->print_on(out);
  }

  out->print_cr("Collector Free Set: %zu", _partitions.count(ShenandoahFreeSetPartitionId::Collector));
   ShenandoahLeftRightIterator collector(const_cast<ShenandoahRegionPartitions*>(&_partitions), ShenandoahFreeSetPartitionId::Collector);
  for (idx_t index = collector.current(); collector.has_next(); index = collector.next()) {
    _heap->get_region(index)->print_on(out);
  }

  if (_heap->mode()->is_generational()) {
    out->print_cr("Old Collector Free Set: %zu", _partitions.count(ShenandoahFreeSetPartitionId::OldCollector));
    for (idx_t index = _partitions.leftmost(ShenandoahFreeSetPartitionId::OldCollector);
         index <= _partitions.rightmost(ShenandoahFreeSetPartitionId::OldCollector); index++) {
      if (_partitions.in_free_set(ShenandoahFreeSetPartitionId::OldCollector, index)) {
        _heap->get_region(index)->print_on(out);
      }
    }
  }
}

double ShenandoahFreeSet::internal_fragmentation() {
  double squared = 0;
  double linear = 0;

  ShenandoahLeftRightIterator iterator(&_partitions, ShenandoahFreeSetPartitionId::Mutator);
  for (idx_t index = iterator.current(); iterator.has_next(); index = iterator.next()) {
    ShenandoahHeapRegion* r = _heap->get_region(index);
    size_t used = r->used();
    squared += used * used;
    linear += used;
  }

  if (linear > 0) {
    double s = squared / (ShenandoahHeapRegion::region_size_bytes() * linear);
    return 1 - s;
  } else {
    return 0;
  }
}

double ShenandoahFreeSet::external_fragmentation() {
  idx_t last_idx = 0;
  size_t max_contig = 0;
  size_t empty_contig = 0;
  size_t free = 0;

  ShenandoahLeftRightIterator iterator(&_partitions, ShenandoahFreeSetPartitionId::Mutator);
  for (idx_t index = iterator.current(); iterator.has_next(); index = iterator.next()) {
    ShenandoahHeapRegion* r = _heap->get_region(index);
    if (r->is_empty()) { 
      free += ShenandoahHeapRegion::region_size_bytes();
      if (last_idx + 1 == index) {
        empty_contig++;
      } else {
        empty_contig = 1;
      }
    } else {
      empty_contig = 0;
    }
    max_contig = MAX2(max_contig, empty_contig);
    last_idx = index;
  }

  if (free > 0) {
    return 1 - (1.0 * max_contig * ShenandoahHeapRegion::region_size_bytes() / free);
  } else {
    return 0;
  }
}

void ShenandoahFreeSet::shift_retired_regions_to_higher_address() {
  assert(_early_recycled_retired_regions + num_retired_fwt_regions() + 1
         < _early_recycled_shared_alloc_regions - num_shared_alloc_regions(), "Too many early recycled regions!");
  size_t retired_regions = num_retired_fwt_regions();
  _early_recycled_retired_regions[retired_regions] = _early_recycled_retired_regions[0];
  _early_recycled_retired_regions++;
}

void ShenandoahFreeSet::shift_retired_regions_to_lower_address() {
  assert(_early_recycled_tlab_regions + num_tlab_regions() <= _early_recycled_retired_regions - 1,
         "Too many early recycled regions!");
  _early_recycled_retired_regions--;
  size_t retired_regions = num_retired_fwt_regions();
  _early_recycled_retired_regions[0] = _early_recycled_retired_regions[retired_regions];
}

inline uint32_t ShenandoahFreeSet::live_words_in_gc_worker_candidate_region(ShenandoahHeapRegion* r,
                                                                            ShenandoahMarkingContext* ctx) {
  return r->get_live_data_words() + (r->top() - ctx->top_at_mark_start(r));
}

ShenandoahMarkingContext* __my_private_ctx;

static int compare_by_increasing_live(ShenandoahHeapRegion* a, ShenandoahHeapRegion* b) {
  uint32_t a_live = ShenandoahFreeSet::live_words_in_gc_worker_candidate_region(a, __my_private_ctx);
  uint32_t b_live = ShenandoahFreeSet::live_words_in_gc_worker_candidate_region(b, __my_private_ctx);
  if (a_live > b_live) {
    return 11;
  } else if (a_live < b_live) {
    return -11;
  } else {
    return 0;
  }
}

static int compare_by_increasing_mark_words(ShenandoahHeapRegion* a, ShenandoahHeapRegion* b) {
  uint32_t a_marks = a->get_mark_words<false>();
  uint32_t b_marks = b->get_mark_words<false>();
  if (a_marks > b_marks) {
    return 1;
  } else if (a_marks < b_marks) {
    return -1;
  } else {
    return 0;
  }
}

void ShenandoahFreeSet::sort_early_recycle_no_table_for_update_refs(size_t num_no_fwt_regions) {
#ifdef KELVIN_NO_TABLE
  log_info(gc)("sort_early_recycle_no_table_for_update_refs(num_no_fwt_regions: %zu) starting at effective offset %zu",
               num_no_fwt_regions, (size_t) (_early_recycled_no_table_regions - _early_recycled_regions));
#endif
  QuickSort::sort<ShenandoahHeapRegion*>(_early_recycled_no_table_regions,
                                         num_no_fwt_regions, compare_by_increasing_mark_words);
}

// This sorts regions in order of increasing live data
void ShenandoahFreeSet::sort_early_recycle_for_evac(size_t cset_region_count) {
  __my_private_ctx = ShenandoahHeap::heap()->marking_context();
  QuickSort::sort<ShenandoahHeapRegion*>(_early_recycled_regions, cset_region_count, compare_by_increasing_live);
}

// Prepare for evacuation by setting aside cset_regions slots in the tlab segment of the early recycled regions array.
// No other part of the array will be accessed during evacuation. This range of memory will be used for iterating over
// all cset regions.
//
// We also initialize _early_recycled_no_table_regions here, because this is used in the first stage of recycle_collection_set(),
// before we know the number of no-table regions.
//
// This initialization enables the following operations:
//   set_tlab_region_slot(slot_no, heap_region_ptr)
//   get_tlab_region(slot_no)
//   save_no_table_region(index_from_end, heap_region_ptr)
void ShenandoahFreeSet::preinitialize_recycled_regions_array(size_t cset_regions) {
  size_t total_regions = _heap->num_regions();
  _early_recycled_tlab_regions = _early_recycled_regions;
  _early_recycled_tlab_regions_data = _early_recycled_regions_data;
#define KELVIN_DEBUG_NO_TABLE
#ifdef KELVIN_DEBUG_NO_TABLE
  log_info(gc)("preinitialize_recycled_regions_array(cset_regions: %zu, total_regions: %zu)",
               cset_regions, total_regions);
#endif
  _early_recycled_no_table_regions_end = &_early_recycled_regions[total_regions - 1];
}

// This initializes indexes that provide access to this shared array.
void ShenandoahFreeSet::initialize_recycled_region_arrays(size_t fwd_table_regions, size_t no_table_regions) {
  size_t total_regions = _heap->num_regions();

#ifdef KELVIN_DEBUG
  log_info(gc)("initialize_recycled_region_arrays(fwd_table_regions: %zu, no_table_regions: %zu), base: " PTR_FORMAT,
               fwd_table_regions, no_table_regions, p2i(_early_recycled_regions));
#endif

  //    <---------------- total_regions ------------------------------------------------------------->
  //                                                                            <- no-table_regions ->
  //  [ < tlab-allocatable > (gap)  < retired-fwd > (gap) < shared-allocatable ><  no-table-regions  > ]
  //    ^                           ^--- fwt_midpoint                         ^  ^-- _early_recycled_no_table_regions
  //    +-- _early_recycled_tlab_regions                                      +-- _early_recycled_shared_alloc_regions


  // _early_recycled_tlab_regions and _early_recycled_tlab_regions_data initialized in preinitialize_recycled_regions_array
  _early_recycled_tlab_regions_count = 0;
  _early_recycled_tlab_used = 0;

  _early_recycled_shared_alloc_regions = &_early_recycled_regions[total_regions - (no_table_regions + 1)];
  _early_recycled_shared_alloc_regions_data = &_early_recycled_regions_data[total_regions - (no_table_regions + 1)];
  _early_recycled_shared_alloc_regions_count = 0;
  _early_recycled_shared_alloc_used = 0;

  // Assume "equal" numbers of tlab and shared-allocatable regions.  Put the retired regions exactly in the middle.
  // Adjust as necessary according to growth of the independent segments.  _early_recycled_regions array contains:

  size_t fwt_midpoint = (total_regions - (no_table_regions + 1)) / 2;
  _early_recycled_retired_regions = &_early_recycled_regions[fwt_midpoint];
  _early_recycled_retired_regions_count = 0;
  _early_recycled_retired_used = 0;

#ifdef KELVIN_DEBUG_NO_TABLE
  log_info(gc)("initialize_recycled_regions_array(fwd_regions: %zu, no_table_regions: %zu) sets no_table_regions to offset: %zu",
               fwd_table_regions, no_table_regions, total_regions - no_table_regions);
#endif

  _early_recycled_no_table_regions = &_early_recycled_regions[total_regions - no_table_regions];
  _early_recycled_no_table_regions_data = &_early_recycled_regions_data[total_regions - no_table_regions];
  _early_recycled_no_table_regions_count = 0;
  _early_recycled_no_table_used = 0;
  _early_recycled_no_table_total_regions_count = no_table_regions;

  size_t initial_active_no_table_regions =
    (no_table_regions >= TargetNumActiveNoTableRegions)? TargetNumActiveNoTableRegions: no_table_regions;

#ifdef KELVIN_DEBUG_NO_TABLE
  log_info(gc)("initialize_recycled_regions_array() sets _early_recycled_no_table_retired_regions to effective offset %zu",
               (_early_recycled_no_table_regions + initial_active_no_table_regions) - _early_recycled_regions);
#endif

  _early_recycled_no_table_retired_regions = &_early_recycled_no_table_regions[initial_active_no_table_regions];
  _early_recycled_no_table_retired_regions_count = 0;
  _early_recycled_no_table_retired_used = 0;

#ifdef KELVIN_DEBUG
  log_info(gc)("after initialize, tlab_regions: " PTR_FORMAT ", no_table_regions: " PTR_FORMAT
               ", no_table_retired: " PTR_FORMAT ", shared_alloc: " PTR_FORMAT ", fwt_retired: " PTR_FORMAT,
               p2i(_early_recycled_tlab_regions), p2i(_early_recycled_no_table_regions),
               p2i(_early_recycled_no_table_retired_regions), p2i(_early_recycled_shared_alloc_regions),
               p2i(_early_recycled_retired_regions));
#endif
}

void ShenandoahFreeSet::clear_early_recycling_totals() {
  _early_recycled_tlab_regions_count = 0;
  _early_recycled_tlab_used = 0;

  _early_recycled_no_table_regions_count = 0;
  _early_recycled_no_table_used = 0;

  _early_recycled_no_table_benched_used = 0;
  _early_recycled_no_table_benched_regions_count = 0;

  _early_recycled_shared_alloc_regions_count = 0;
  _early_recycled_shared_alloc_used = 0;

  _early_recycled_retired_regions_count = 0;
  _early_recycled_retired_used = 0;

  _early_recycled_no_table_retired_regions_count = 0;
  _early_recycled_no_table_retired_used = 0;
}

size_t ShenandoahFreeSet::get_tlab_allocatable_size(size_t index) {
  assert(index < _early_recycled_tlab_regions_count, "Precondition: index: %zu, count: %zu",
         index, _early_recycled_tlab_regions_count);
  return _early_recycled_tlab_regions_data[index];
}

size_t ShenandoahFreeSet::get_shared_allocatable_size(size_t index) {
  assert(index < _early_recycled_shared_alloc_regions_count, "Precondition");
  return _early_recycled_shared_alloc_regions_data[-index];
}

ShenandoahHeapRegion* ShenandoahFreeSet::get_retired_fwt_region(size_t index) {
  assert(index < _early_recycled_retired_regions_count, "Precondition");
  return _early_recycled_retired_regions[index];
}

#ifdef DMITRY_BUILD
ShenandoahHeapRegion* ShenandoahFreeSet::get_shared_alloc_region(size_t index) {
  assert(index < _early_recycled_shared_alloc_regions_count, "Precondition");
  return _early_recycled_shared_alloc_regions[index];
}
#endif

void ShenandoahFreeSet::overwrite_shared_alloc_region_data(size_t idx, size_t available) {
  _early_recycled_shared_alloc_regions_data[-idx] = available;
}

size_t ShenandoahFreeSet::overwrite_tlab_region_data(size_t idx, size_t max_tlab_size) {
  size_t orig = _early_recycled_tlab_regions_data[idx];
  _early_recycled_tlab_regions_data[idx] = max_tlab_size;
  return orig;
}

void ShenandoahFreeSet::insert_tlab_region(ShenandoahHeapRegion* r, size_t max_tlab_size) {
#define KELVIN_DEBUG_USED
#ifdef KELVIN_DEBUG_USED
  log_info(gc)("insert_no_tlab_region(%zu, max_tlab_size: %zu) used_with_reserve: %zu, yielding _early_recycled_tlab_used: %zu",
               r->index(), max_tlab_size, r->used_with_reserve<true>(), _early_recycled_tlab_used + r->used_with_reserve<true>());
#endif
  if (_early_recycled_tlab_regions + _early_recycled_tlab_regions_count + 1 >= _early_recycled_retired_regions) {
    shift_retired_regions_to_higher_address();
  }
  _early_recycled_tlab_used += r->used_with_reserve<true>();
  set_tlab_region_slot(_early_recycled_tlab_regions_count, r);
  _early_recycled_tlab_regions_data[_early_recycled_tlab_regions_count++] = max_tlab_size;
  heapify_upward<true, false>(_early_recycled_tlab_regions, _early_recycled_tlab_regions_data,
                              _early_recycled_tlab_regions_count - 1, _early_recycled_tlab_regions_count);
}

void ShenandoahFreeSet::remove_tlab_region(size_t index) {
  ShenandoahHeapRegion* r = get_tlab_region(index);
#ifdef KELVIN_DEBUG_USED
  log_info(gc)("remove_tlab_region(%zu) used_with_reserve: %zu, yielding _early_recycled_tlab_used: %zu",
               r->index(), r->used_with_reserve<true>(), _early_recycled_tlab_used - r->used_with_reserve<true>());
#endif
  _early_recycled_tlab_used -= r->used_with_reserve<true>();
  if (index == _early_recycled_tlab_regions_count - 1) {
    // Removing the last entry in the partition is easy.  Just decrement the count.
    _early_recycled_tlab_regions_count--;
  } else {
    // Move the last entry into position of the removed entry. Then heapify downward and upward.
    _early_recycled_tlab_regions_count--;
    set_tlab_region_slot(index, _early_recycled_tlab_regions[_early_recycled_tlab_regions_count]);
    _early_recycled_tlab_regions_data[index] = _early_recycled_tlab_regions_data[_early_recycled_tlab_regions_count];
    heapify_downward<true, false>(_early_recycled_tlab_regions, _early_recycled_tlab_regions_data,
                                  index, _early_recycled_tlab_regions_count);
    heapify_upward<true, false>(_early_recycled_tlab_regions, _early_recycled_tlab_regions_data,
                                index, _early_recycled_tlab_regions_count);
  }
}

void ShenandoahFreeSet::insert_no_table_region(ShenandoahHeapRegion* r, size_t available_in_gap) {
#undef KELVIN_DEBUG_NO_TABLE
#ifdef KELVIN_DEBUG_NO_TABLE
  log_info(gc)("insert_no_table_region(%zu, available: %zu) used_with_reserve: %zu, yielding _early_recycled_to_table_used: %zu",
               r->index(), available_in_gap, r->used_with_reserve<false>(),
               _early_recycled_no_table_used + r->used_with_reserve<false>());
#endif
  _early_recycled_no_table_used += r->used_with_reserve<false>();
  set_no_table_region_slot(_early_recycled_no_table_regions_count, r);
  _early_recycled_no_table_regions_data[_early_recycled_no_table_regions_count++] = available_in_gap;
  heapify_upward<true, false>(_early_recycled_no_table_regions, _early_recycled_no_table_regions_data,
                              _early_recycled_no_table_regions_count - 1, _early_recycled_no_table_regions_count);
#ifdef KELVIN_DEBUG_NO_TABLE
  log_info(gc)("After insert_no_table_region(), heap has");
  for (size_t i = 0; i < _early_recycled_no_table_regions_count; i++) {
    log_info(gc)(" region[%zu] has index: %zu, available_gap: %zu", i, _early_recycled_no_table_regions[i]->index(),
                 _early_recycled_no_table_regions_data[i]);
  }
#endif
}

void ShenandoahFreeSet::remove_no_table_region(size_t index) {
  ShenandoahHeapRegion* r = get_no_table_region(index);
#undef KELVIN_DEBUG_USED
#ifdef KELVIN_DEBUG_USED
  log_info(gc)("remove_no_table_region(%zu) used_with_reserve: %zu, yielding _early_recycled_to_table_used: %zu",
               r->index(), r->used_with_reserve<false>(), _early_recycled_no_table_used - r->used_with_reserve<false>());
#endif
  _early_recycled_no_table_used -= r->used_with_reserve<false>();
  if (index == _early_recycled_no_table_regions_count - 1) {
    // Removing the last entry in the partition is easy.  Just decrement the count.
    _early_recycled_no_table_regions_count--;
  } else {
    // Move the last entry into position of the removed entry. Then heapify downward and upward.
    _early_recycled_no_table_regions_count--;
    set_no_table_region_slot(index, _early_recycled_no_table_regions[_early_recycled_no_table_regions_count]);
    _early_recycled_no_table_regions_data[index] = _early_recycled_no_table_regions_data[_early_recycled_no_table_regions_count];
    heapify_downward<true, false>(_early_recycled_no_table_regions, _early_recycled_no_table_regions_data,
                                  index, _early_recycled_no_table_regions_count);
    heapify_upward<true, false>(_early_recycled_no_table_regions, _early_recycled_no_table_regions_data,
                                index, _early_recycled_no_table_regions_count);
  }
#ifdef KELVIN_DEBUG_NO_TABLE
  log_info(gc)("After remove_no_table_region(), heap has");
  for (size_t i = 0; i < _early_recycled_no_table_regions_count; i++) {
    log_info(gc)(" region[%zu] has index: %zu, available_gap: %zu", i, _early_recycled_no_table_regions[i]->index(),
                 _early_recycled_no_table_regions_data[i]);
  }
#endif
}

// If parity is true, we prioritize for larger values near top of heap.  Else, we prioritize for smaller values near top of heap.
template <bool parity, bool is_backward>
void ShenandoahFreeSet::heapify_upward(ShenandoahHeapRegion** base_region, size_t* base_data, size_t index, size_t count) {
  const idx_t idx_factor = is_backward? -1: 1;
#undef KELVIN_DEBUG_HEAPIFY
#ifdef KELVIN_DEBUG_HEAPIFY
  log_info(gc)("heapify_upward(base: " PTR_FORMAT ", parity: %s, is_backward: %s, index: %zu, count: %zu",
               p2i(base_region), parity? "true": "false", is_backward? "true": "false", index, count);
  log_info(gc)("  <== kelvin suspects parity is not properly enforced ==>");
#endif
  while (true) {
    if (index == 0) {
      // There's nothing above me with which to compare.
      break;
    }
    size_t parent_index = (index - 1) / 2;
    size_t left_index = 2 * parent_index + 1;
    size_t right_index = 2 * parent_index + 2;

    // Assume the parent is the prioritized index.  If it is, we're done.  We already know that parent value is greater
    // than index's sibling value.  We figure out below whether index is left or right sibling.
    size_t prioritized_index = parent_index;
    if (index == left_index) {
#ifdef KELVIN_DEBUG_HEAPIFY
      log_info(gc)("heapify_upward() index == left_index, parent_index: %zu, left_index: %zu, right_index: %zu, prioritized_idx: %zu",
                   parent_index, left_index, right_index, prioritized_index);
      log_info(gc)(" base_data[left: %zd]: %zu, base_data[right: %zd]: %zu, base_data[parent: %zd]: %zu",
                   idx_factor * left_index, base_data[idx_factor * left_index],
                   idx_factor * right_index, base_data[idx_factor * right_index],
                   idx_factor * parent_index, base_data[idx_factor * parent_index]);
#endif
      assert(left_index < count, "Sanity");
      if (parity) {
        if (base_data[idx_factor * left_index] > base_data[idx_factor * prioritized_index]) {
          prioritized_index = left_index;
        }
      } else {
        if (base_data[idx_factor * left_index] < base_data[idx_factor * prioritized_index]) {
          prioritized_index = left_index;
        }
      }
    } else {
#ifdef KELVIN_DEBUG_HEAPIFY
      log_info(gc)("heapify_upward() index != left_index, parent_index: %zu, left_index: %zu, right_index: %zu, prioritized_idx: %zu",
                   parent_index, left_index, right_index, prioritized_index);
      log_info(gc)(" base_data[left: %zd]: %zu, base_data[right: %zd]: %zu, base_data[parent: %zd]: %zu",
                   idx_factor * left_index, base_data[idx_factor * left_index],
                   idx_factor * right_index, base_data[idx_factor * right_index],
                   idx_factor * parent_index, base_data[idx_factor * parent_index]);
#endif
      assert(index == right_index, "Sanity");
      assert(right_index < count, "Sanity");
      if (parity) {
        if ((right_index < count) && (base_data[idx_factor * right_index] > base_data[idx_factor * prioritized_index])) {
          prioritized_index = right_index;
        }
      } else {
        if ((right_index < count) && (base_data[idx_factor * right_index] < base_data[idx_factor * prioritized_index])) {
          prioritized_index = right_index;
        }
      }
    }

    // If the prioritized index is not the root, swap. Then upward_heapify the parent by iterating.
    if (prioritized_index != parent_index) {
#ifdef KELVIN_DEBUG_HEAPIFY
      log_info(gc)("heapify_upward() prioritized_index: %zu != parent_index %zu, swapping", prioritized_index, parent_index);
#endif

      // Since prioritized_index != parent_index, we know that prioritized_index value is at least as large as its sibling's value.
      size_t t = base_data[idx_factor * prioritized_index];
      base_data[idx_factor * prioritized_index] = base_data[idx_factor * parent_index];
      base_data[idx_factor * parent_index] = t;

      ShenandoahHeapRegion* r = base_region[idx_factor * prioritized_index];
      base_region[idx_factor * prioritized_index] = base_region[idx_factor * parent_index];
      base_region[idx_factor * parent_index] = r;

      // Iterate, with new value of index
      index = parent_index;
    } else {
      // Since prioritized_index == parent_index, we know its value is at least as prioritized as each of its children's values.
      // We're done.
      break;
    }
  }
#ifdef ASSERT
  verify_heap<parity, is_backward>(base_region, base_data, count);
#endif
}

// If parity is true, we prioritize for larger values near top of heap.  Else, we prioritize for smaller values near top of heap.
template <bool parity, bool is_backward>
void ShenandoahFreeSet::heapify_downward(ShenandoahHeapRegion** base_region, size_t* base_data, size_t index, size_t count) {
  const idx_t idx_factor = is_backward? -1: 1;
#ifdef KELVIN_DEBG
  log_info(gc)("heapify_downward(base: " PTR_FORMAT ", parity: %s, is_backward: %s, index: %zu, count: %zu",
               p2i(base_region), parity? "true": "false", is_backward? "true": "false", index, count);
#endif
  while (true) {
    size_t parent_index = index;
    size_t left_index = 2 * parent_index + 1;
    size_t right_index = 2 * parent_index + 2;

    // Assume the parent is the prioritized index.  If it is, we're done.
    size_t prioritized_index = parent_index;
    if (parity) {
      if ((left_index < count) && (base_data[idx_factor * left_index] > base_data[idx_factor * prioritized_index])) {
        prioritized_index = left_index;
      } 
      if ((right_index < count) && (base_data[idx_factor * right_index] > base_data[idx_factor * prioritized_index])) {
        prioritized_index = right_index;
      }
    } else {
      if ((left_index < count) && (base_data[idx_factor * left_index] < base_data[idx_factor * prioritized_index])) {
        prioritized_index = left_index;
      }
      if ((right_index < count) && (base_data[idx_factor * right_index] < base_data[idx_factor * prioritized_index])) {
        prioritized_index = right_index;
      }
    }

    // If the prioritized index is not the root, swap. Then downward heapify the parent
    if (prioritized_index != parent_index) {
#ifdef KELVIN_DEBUG_HEAPIFY
      log_info(gc)("heapify_downward() prioritized_index (%zu) != parent_index, parent_index: %zu, left_index: %zu, right_index: %zu",
                   prioritized_index, parent_index, left_index, right_index);
      log_info(gc)(" base_data[left: %zd]: %zu, base_data[right: %zd]: %zu, base_data[parent: %zd]: %zu",
                   idx_factor * left_index, base_data[idx_factor * left_index],
                   idx_factor * right_index, base_data[idx_factor * right_index],
                   idx_factor * parent_index, base_data[idx_factor * parent_index]);
#endif

      // Since prioritized_index != index, we know that prioritized_index value is at least as large as its sibling's value.
      size_t t = base_data[idx_factor * prioritized_index];
      base_data[idx_factor * prioritized_index] = base_data[idx_factor * parent_index];
      base_data[idx_factor * parent_index] = t;

      ShenandoahHeapRegion* r = base_region[idx_factor * prioritized_index];
      base_region[idx_factor * prioritized_index] = base_region[idx_factor * parent_index];
      base_region[idx_factor * parent_index] = r;

      // Iterate, with swapped child as the new parent
      index = prioritized_index;
    } else {
      // Since prioritized_index == index, we know its value is at least as large as each of its children's values.  We're done.
      // If this node has no children, its value will be the prioritized and we'll terminate here.
      break;
    }
  }
#ifdef ASSERT
  verify_heap<parity, is_backward>(base_region, base_data, count);
#endif
}

template <bool parity, bool is_backward>
void ShenandoahFreeSet::verify_heap(ShenandoahHeapRegion** base_region, size_t* base_data, size_t count) {
  const idx_t idx_factor = is_backward? -1: 1;
  for (size_t index = 0; index < count; index++) {
    if (index > 0) {
      size_t parent_index = (index - 1) / 2;
      size_t parent_data = base_data[idx_factor * parent_index];
      size_t index_data = base_data[idx_factor * index];
      if (parity) {
        assert(parent_data >= index_data, "Heap invariant: parent_data: %zu @ %zu should be >= index_data: %zu @ %zu",
               parent_data, parent_index, index_data, index);
      } else {
        assert(parent_data <= index_data, "Heap invariant: parent_data: %zu @ %zu should be <= index_data: %zu @ %zu",
               parent_data, parent_index, index_data, index);
      }
    }
  }
}

void ShenandoahFreeSet::insert_shared_alloc_region(ShenandoahHeapRegion* r) {
  size_t shared_allocatable_words = (r->end() - r->top()) - r->reserved_bytes<true>() / HeapWordSize;
  if (_early_recycled_shared_alloc_regions - _early_recycled_shared_alloc_regions_count <=
      _early_recycled_retired_regions + _early_recycled_retired_regions_count) {
    shift_retired_regions_to_lower_address();
  }
#undef KELVIN_DEBUG_EARLY_USED
#ifdef KELVIN_DEBUG_EARLY_USED
  log_info(gc)("insert_shared_alloc_region(%zu), region has used_with_reserve: %zu, accumulating to _early_recycled_shared_alloc_used: %zu",
               r->index(), r->used_with_reserve<true>(), _early_recycled_shared_alloc_used + r->used_with_reserve<true>());
#endif
  _early_recycled_shared_alloc_used += r->used_with_reserve<true>();
  set_shared_alloc_region_slot(_early_recycled_shared_alloc_regions_count, r);
  _early_recycled_shared_alloc_regions_data[-_early_recycled_shared_alloc_regions_count++] = shared_allocatable_words;
  heapify_upward<true, true>(_early_recycled_shared_alloc_regions, _early_recycled_shared_alloc_regions_data,
                             _early_recycled_shared_alloc_regions_count - 1, _early_recycled_shared_alloc_regions_count);
}

void ShenandoahFreeSet::remove_shared_alloc_region(size_t index) {
  ShenandoahHeapRegion* r = get_shared_alloc_region(index);
#ifdef KELVIN_DEBUG_EARLY_USED
  log_info(gc)("remove_shared_alloc_region(%zu), region has used_with_reserve: %zu, subtracting from _early_recycled_shared_alloc_used: %zu",
               r->index(), r->used_with_reserve<true>(), _early_recycled_shared_alloc_used - r->used_with_reserve<true>());
#endif

  _early_recycled_shared_alloc_used -= r->used_with_reserve<true>();
  if (index == _early_recycled_shared_alloc_regions_count - 1) {
    // Removing the last entry in the partition is easy.  Just decrement the count.
    _early_recycled_shared_alloc_regions_count--;
  } else {
    // Move the last entry into position of the removed entry. Then heapify downward and upward.
    _early_recycled_shared_alloc_regions_count--;
    set_shared_alloc_region_slot(index, _early_recycled_shared_alloc_regions[-_early_recycled_shared_alloc_regions_count]);
    _early_recycled_shared_alloc_regions_data[-index] =
      _early_recycled_shared_alloc_regions_data[-_early_recycled_shared_alloc_regions_count];
    heapify_downward<true, true>(_early_recycled_shared_alloc_regions, _early_recycled_shared_alloc_regions_data,
                                 index, _early_recycled_shared_alloc_regions_count);
    heapify_upward<true, true>(_early_recycled_shared_alloc_regions, _early_recycled_shared_alloc_regions_data,
                               index, _early_recycled_shared_alloc_regions_count);
  }
}

void ShenandoahFreeSet::insert_retired_region(ShenandoahHeapRegion* r) {
  if (_early_recycled_retired_regions + _early_recycled_retired_regions_count + 1 >
      _early_recycled_shared_alloc_regions - (_early_recycled_shared_alloc_regions_count - 1)) {
    shift_retired_regions_to_lower_address();
  }
  r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Retired_FWT);
  _early_recycled_retired_regions[_early_recycled_retired_regions_count++] = r;
  // Once a region is retired, we count all of its memory as used.
  _early_recycled_retired_used += ShenandoahHeapRegion::region_size_bytes();
}

void ShenandoahFreeSet::insert_no_table_retired_region(ShenandoahHeapRegion* r) {
  assert(r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Retired_NO_FWT, "Precondition");
  size_t index = _early_recycled_no_table_retired_regions_count++;
  // _early_recycled_no_table_regions_end is the last slot in the array.
  // If the retired segment is full, grow the retired segment at its front.
  if (_early_recycled_no_table_retired_regions + index > _early_recycled_no_table_regions_end) {
    _early_recycled_no_table_retired_regions--;
    assert(_early_recycled_no_table_regions + _early_recycled_no_table_regions_count <= _early_recycled_no_table_retired_regions,
           "Collision detected");
    _early_recycled_no_table_retired_regions[0] = r;
#undef KELVIN_DEBUG_NO_TABLE
#ifdef KELVIN_DEBUG_NO_TABLE
    log_info(gc)("insert_no_table_retired_region(%zu), growing at front, retired start at offset %zu",
                 r->index(), (size_t)(_early_recycled_no_table_retired_regions - _early_recycled_regions));
#endif
  } else {
#ifdef KELVIN_DEBUG_NO_TABLE
    log_info(gc)("insert_no_table_retired_region(%zu) at end, effective offset %zu",
                 r->index(), (size_t)(_early_recycled_no_table_retired_regions - _early_recycled_regions) + index);
#endif
    _early_recycled_no_table_retired_regions[index] = r;
  }
  _early_recycled_no_table_retired_used += r->used_with_reserve<false>();
}

// Find a gap of memory between from and r->alloc_end() that is at least floor words large.  Return the
// size of the gap, in words.  If the search for a sufficiently large gap fails, and there was not even a gap
// large enough to hold a min_fill_size() object, park the cursor at end of allocatable memory so we can retire this
// region.
size_t ShenandoahFreeSet::scan_reuse_gap(ShenandoahHeapRegion* r, HeapWord* from, size_t floor) {
  assert(r->was_early_recycled_without_fwd_table(), "Reuse gaps are for no-table recycling only");
  ShenandoahMarkingContext* ctx = _heap->marking_context();
  HeapWord* const limit = r->alloc_end<false>();
#undef KELVIN_DEBUG_SCAN_REUSE
#ifdef KELVIN_DEBUG_SCAN_REUSE
  log_info(gc)("scan_reuse_gap(rBTE (%zu, " PTR_FORMAT ", " PTR_FORMAT ", " PTR_FORMAT ") from: " PTR_FORMAT ", min_size: %zu",
               r->index(), p2i(r->bottom()), p2i(r->top()), p2i(r->end()), p2i(from), floor);
#endif
  HeapWord* p = from;
  if (p < r->top()) {
    p = r->top();
  }
  size_t largest_gap = 0;
  while (p < limit) {
    HeapWord* const end = ctx->get_next_marked_addr_ignore_tams(p, limit);
    if (end == p) {
      // Cannot allocate here because p is a marked addr
#ifdef KELVIN_DEBUG_SCAN_REUSE
      log_info(gc)(" cannot allocate at " PTR_FORMAT " because is marked (shouldn't happen on iteration)", p2i(p));
#endif
      p = ctx->get_next_unmarked_addr_ignore_tams(p, limit);
      continue;
    }
    size_t const gap = align_down(size_t(end - p), (size_t) MinObjAlignment);
    // There are gap words between current value of p and next marked address.
    if (gap >= floor) {
      // Since the gap >= floor, remember where it is in the cache and return the available size.
      r->set_reuse_gap(p, gap);
#ifdef KELVIN_DEBUG_SCAN_REUSE
      log_info(gc)(" found sufficient gap at " PTR_FORMAT " of size %zu", p2i(p), gap);
#endif
      return gap;
    }
#ifdef KELVIN_DEBUG_SCAN_REUSE
    log_info(gc)(" gap at " PTR_FORMAT " of size %zu is too small", p2i(p), gap);
#endif
    if (gap > largest_gap) {
      largest_gap = gap;
    }
    // This gap was smaller than floor.  Advance p (without limit) in search of a larger gap.
    p = end;
  }
  if (largest_gap < PLAB::min_size()) {
    // Fail quickly.  This region is not going to be productive for no-table allocations.
    // Park cursor at end of alloctable so we can retire this region without further search efforts.
    // Leave top undisturbed so we can allocate over this dense space after update refs.
    r->set_reuse_gap(limit, 0);
  }
  return 0;
}

// Return the number of words of available memory in the current gap cache if the gap cache is valid and the
// gap is at least as large as min_size.  Otherwise, return 0.
size_t ShenandoahFreeSet::reuse_gap_cached(ShenandoahHeapRegion* r, size_t min_size) {
  HeapWord* const top = r->top();
  HeapWord* const gap_start = r->reuse_gap_start();
  if (gap_start != nullptr && gap_start >= top) {
    uint32_t gap_size = r->reuse_gap_size();
    size_t const aligned_size = align_down(size_t(gap_size), (size_t)MinObjAlignment);
    if (aligned_size >= min_size) {
      return aligned_size;
    }
  }
  return 0;
}

// Return the size of the cached reuse gap if it is at least min_size large, refreshing the cached reuse gap if necessary.
size_t ShenandoahFreeSet::prepare_reuse_gap(ShenandoahHeapRegion* r, size_t min_size) {
  assert(r->was_early_recycled_without_fwd_table(), "Reuse gaps are for no-table early recycling");
  size_t const cached = reuse_gap_cached(r, min_size);
  if (cached != 0) {
    return cached;
  }
  HeapWord* const gap_start = r->reuse_gap_start();
  if (gap_start != nullptr && gap_start >= r->alloc_end<false>()) {
    return 0;
  }
  return scan_reuse_gap(r, r->top(), min_size);
}

void ShenandoahFreeSet::commit_reuse_alloc(ShenandoahHeapRegion* r, HeapWord* gap_start, size_t gap_words, size_t alloc_words) {
  assert(r->was_early_recycled_without_fwd_table(), "Precondition");
  r->make_young_on_first_early_recycle_alloc();
  size_t const used_before = r->used_with_reserve<false>();
  HeapWord* const new_top = gap_start + alloc_words;
  // no filler - below-top is not walked as raw oops.
  r->set_top(new_top);
  // Advance the cursor.
  r->set_reuse_gap(new_top, gap_words - alloc_words);
  size_t const used_delta = r->used_with_reserve<false>() - used_before;
  increase_early_recycled_no_fwt_regions_used(used_delta);
  log_debug(gc, alloc)("Reuse (lazy) allocated %zu words at " PTR_FORMAT " in region %zu gap=[" PTR_FORMAT ", " PTR_FORMAT ")",
                       alloc_words, p2i(gap_start), r->index(), p2i(gap_start), p2i(gap_start + gap_words));
}

// Return the size of the first uninterrupted span of allocatable tlab memory within ShenandoahCSetAllocationMaxTLABPad of
// first unmarked word or zero if none found. Has the side effect of incrementing top to first unmarked word if it was not
// already pointing to an unmarked word.  If top is incremented, it is incremented by at least min_fill_size().
size_t ShenandoahFreeSet::fwt_tlab_available_size(ShenandoahHeapRegion* r) {
  assert(r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Published_FWT, "Precondition");
  ShenandoahMarkingContext* ctx = _heap->marking_context();
  const size_t min_fill = ShenandoahHeap::min_fill_size();
  HeapWord* top = r->top();
  HeapWord* alloc_limit = r->alloc_end<true>();
  // Advance top to first unmarked that satisfies min_fill. This is first potential allocation spot for either TLAB
  // or shared alloc.
  if (ctx->is_marked_ignore_tams(top)) {
    top += min_fill;
    if (ctx->is_marked_ignore_tams(top)) {
      top = ctx->get_next_unmarked_addr_ignore_tams(top, alloc_limit);
    }
    r->set_top(top);
  }

  HeapWord* next_candidate_start = top;
  for (size_t pad = 0; pad <= ShenandoahCSetAllocationMaxTLABPad; ) {
    HeapWord* candidate_start = next_candidate_start;
    HeapWord* end_of_allocatable = ctx->get_next_marked_addr_ignore_tams(candidate_start, alloc_limit);
    if (pad == 0) {
      r->set_next_conflict<true>(end_of_allocatable);
    }
    size_t candidate_tlab_size = end_of_allocatable - candidate_start;
    // Mirror the carve's rounding.
    candidate_tlab_size = align_down(candidate_tlab_size, (size_t) MinObjAlignment);
    if (candidate_tlab_size >= PLAB::min_size()) {
      return candidate_tlab_size;
    }
    next_candidate_start = ctx->get_next_unmarked_addr_ignore_tams(end_of_allocatable + 1, alloc_limit);
    if (next_candidate_start >= alloc_limit) {
      return 0;
    }
    pad = next_candidate_start - top;
  }
  return 0;
}

// Retire when no PLAB-sized tail remains, migrate to the tlab heap when it can still host a LAB,
// else keep it in the shared-alloc heap.
void ShenandoahFreeSet::reclassify_shared_alloc_region(ShenandoahHeapRegion* r, size_t idx) {
  assert(r->was_early_recycled_with_fwd_table(), "Precondition");
  if (too_small_for_plab<true>(r)) {
    remove_shared_alloc_region(idx);
    insert_retired_region(r);
  } else {
    size_t potential_tlab_size = fwt_tlab_available_size(r);
    if (potential_tlab_size >= PLAB::min_size()) {
      remove_shared_alloc_region(idx);
      insert_tlab_region(r, potential_tlab_size);
    }
#ifdef KELVIN_TODO
    // Dmitry had added some code to accelerate retirement of regions for which alloc_end() - top() > PLAB::min_size() but
    // for which the memory above top is so filled with mark words that we cannot fine a single slot of size min_fill_size
    // within which to allocate.  Maybe the "best" place to recognize and deal with this condition is inside
    // try_allocate_shared_from_early_recycled().  We should retire the region without advancing top(), so that the
    // remainder of the memory above the preserved top() is made available following completion of update references.
    else if (new_tlab_size < min_fill_size()) {
      // No usable gap; exclude r from allocation.
      remove_tlab_region(idx);
      insert_retired_region(r);
    } 
#endif
    else {
      // We knkow the current data for this region is smaller than the original value, so we only heapify downward.
      heapify_downward<true, true>(_early_recycled_shared_alloc_regions, _early_recycled_shared_alloc_regions_data,
                                   idx, _early_recycled_shared_alloc_regions_count);
    }
  }
}

void ShenandoahFreeSet::reclassify_tlab_region(ShenandoahHeapRegion* r, size_t idx,
                                               size_t original_tlab_size, size_t new_tlab_size) {
  assert(r->was_early_recycled_with_fwd_table(), "Precondition");
  ShenandoahMarkingContext* ctx = _heap->marking_context();
  if (too_small_for_plab<true>(r)) {
    remove_tlab_region(idx);
    insert_retired_region(r);
  } else {
    if (new_tlab_size >= PLAB::min_size()) {
      if (new_tlab_size > original_tlab_size) {
        heapify_upward<true, false>(_early_recycled_tlab_regions, _early_recycled_tlab_regions_data,
                                    idx, _early_recycled_tlab_regions_count);
      } else {
        heapify_downward<true, false>(_early_recycled_tlab_regions, _early_recycled_tlab_regions_data,
                                      idx, _early_recycled_tlab_regions_count);
      }
    }
#ifdef KELVIN_TODO
    // Dmitry had added some code to accelerate retirement of regions for which alloc_end() - top() > PLAB::min_size() but
    // for which the memory above top is so filled with mark words that we cannot fine a single slot of size min_fill_size
    // within which to allocate.  Maybe the "best" place to recognize and deal with this condition is inside
    // try_allocate_shared_from_early_recycled().  We should retire the region without advancing top(), so that the
    // remainder of the memory above the preserved top() is made available following completion of update references.
    else if (new_tlab_size < min_fill_size()) {
      // No usable gap; exclude r from allocation.
      remove_tlab_region(idx);
      insert_retired_region(r);
    } 
#endif
    else {
#ifdef KELVIN_NOISE
      log_info(gc)("remove_tlab_region(%zu) at line 4373", idx);
#endif
      remove_tlab_region(idx);
#ifdef KELVIN_NOISE
      log_info(gc)("insert_shared_alloc_region(%zu) at line 4374", r->index());
#endif
      insert_shared_alloc_region(r);
    }
  }
}

HeapWord* ShenandoahFreeSet::try_allocate_shared_from_early_recycled(ShenandoahAllocRequest& req) {
  assert(req.affiliation() == ShenandoahAffiliation::YOUNG_GENERATION, "Precondition");
  // Try to fill this shared-alloc request from an early-recycled shared-alloc region so that we can preserve
  // the non-early-recycled regions for TLAB allocations.
  size_t num_shared_alloc_candidates = num_shared_alloc_regions();
  for (size_t i = 0; i < num_shared_alloc_candidates; i++) {
    ShenandoahHeapRegion* r = get_shared_alloc_region(i);
    HeapWord* orig_top = r->top();
    bool should_retire;
    HeapWord* result = try_allocate_shared_in_early_recycled(r, req.size(), should_retire);
    if (result != nullptr) { // Successful allocation.
      req.set_actual_size(req.size());
      req.set_waste(result - orig_top);
      overwrite_shared_alloc_region_data(i, r->alloc_end<true>() - r->top());
      reclassify_shared_alloc_region(r, i);
      // Note: Since the current implementation only supports Mutator allocations, there's no need to register
      //  objects or clear remembered set cards.  Usage has been adjusted by try_allocate_shared_in_early_recycled().
      return result;
    } else if (should_retire) {
      remove_shared_alloc_region(i);
      insert_retired_region(r);
      // restart our traversal after upheaval of the heap
      i = 0;
      num_shared_alloc_candidates = num_shared_alloc_regions();
    }
  }
  // We failed to allocate in a shared-alloc region.  Let's try allocating from the early-recycled tlab regions,
  // starting with the regions that are "least" ideal (smallest potential TLAB size) for TLAB allocations. We want
  // to preserve the "ideal" TLAB regions for TLAB allocation requests.
  for (size_t i = num_tlab_regions(); i > 0; i--) {
    ShenandoahHeapRegion* r = get_tlab_region(i - 1);
    HeapWord* orig_top = r->top();
    bool should_retire;
    HeapWord* result = try_allocate_shared_in_early_recycled(r, req.size(), should_retire, true /* is_tlab_region */);
    if (result != nullptr) { // Successful allocation.
      size_t potential_tlab_size = fwt_tlab_available_size(r);
      size_t original_tlab_size = overwrite_tlab_region_data(i - 1, potential_tlab_size);
      reclassify_tlab_region(r, i - 1, original_tlab_size, potential_tlab_size);
      // Note: Since the current implementation only supports Mutator allocations, there's no need to register
      //  objects or clear remembered set cards.  Usage has been adjusted by try_allocate_shared_in_early_recycled().
      req.set_actual_size(req.size());
      req.set_waste(result - orig_top);
      assert(req.affiliation() == ShenandoahAffiliation::YOUNG_GENERATION, "Do not YET support early recycle during evac");
      return result;
    } else if (should_retire) {
      remove_tlab_region(i - 1);
      insert_retired_region(r);
      // Restart our traversal after upheaval of the heap. Loop decrement at top of loop brings i to num_tlab_regions().
      i = num_tlab_regions() + 1;
    }
  }
  // We tried to service shared-alloc request from early recycled regions but this failed, so we'll
  // fall through and try to allocate from the Mutator partition.
  return nullptr;
}

HeapWord* ShenandoahFreeSet::try_allocate_lab_from_early_recycled(ShenandoahAllocRequest& req) {
  if (num_tlab_regions() > 0) {
    assert(req.affiliation() == ShenandoahAffiliation::YOUNG_GENERATION, "Do not YET support early recycle during evac");
    // This is the back-up plan for LAB allocations if we were unable to satisfy the allocation from the freeset partitions.
    if (req.min_size() == PLAB::min_size()) {
      // This is a modest LAB request. Any region in the set of early-recycled TLAB regions can satisfy the request.
      // Allocate from the back of the queue, as this preserves the regions that have "large TLAB potential" for possible future
      // allocation requests that require larger than the minimum size.
      // There's no need to iterate here.
      size_t i = num_tlab_regions() - 1;
      ShenandoahHeapRegion* r = get_tlab_region(i);
      HeapWord* orig_top = r->top();
      size_t actual_size;
      HeapWord* result = try_allocate_TLAB_in_early_recycled(r, req, actual_size);
      if (result == nullptr) {
        return nullptr;
      }
      size_t potential_tlab_size = fwt_tlab_available_size(r);
      size_t original_tlab_size = overwrite_tlab_region_data(i, potential_tlab_size);
      reclassify_tlab_region(r, i, original_tlab_size, potential_tlab_size);
      // Note: Since the current implementation only supports Mutator allocations, there's no need to register
      //  objects or clear remembered set cards.  Usage has been adjusted by try_allocate_shared_in_early_recycled().
      req.set_actual_size(actual_size);
      req.set_waste(result - orig_top);
      return result;
    } else {
      // This LAB needs to be larger than the minimum size. Allocate from the head of the list of early-recycled TLAB-eligible
      // regions. The head represents the largest possible TLAB. If allocation from head fails, there's no value in trying
      // other regions.
      size_t i = 0;
      ShenandoahHeapRegion* r = get_tlab_region(i);
      HeapWord* orig_top = r->top();
      size_t actual_size;
      HeapWord* result = try_allocate_TLAB_in_early_recycled(r, req, actual_size);
      if (result != nullptr) {
        size_t potential_tlab_size = fwt_tlab_available_size(r);
        size_t original_tlab_size = overwrite_tlab_region_data(i, potential_tlab_size);
        reclassify_tlab_region(r, i, original_tlab_size, potential_tlab_size);
        // Note: Since the current implementation only supports Mutator allocations, there's no need to register
        //  objects or clear remembered set cards.  Usage has been adjusted by try_allocate_shared_in_early_recycled().
        req.set_actual_size(actual_size);
        req.set_waste(result - orig_top);
        assert(req.affiliation() == ShenandoahAffiliation::YOUNG_GENERATION, "Do not YET support early recycle during evac");
        return result;
      }
      // Otherwise, we were unable to allocate a TLAB of sufficient size.  Fail fast without iterating over lots of
      // regions.  This allows the request to be reformulated as a shared-allocation.
    }
  }
  return nullptr;
}

// Returns address of TLAB, overwrites size argument, and adjusts top() if allocation is successful.
// Returns nullptr without modifying size or top() if allocation fails.
HeapWord* ShenandoahFreeSet::try_allocate_TLAB_in_early_recycled(ShenandoahHeapRegion* r,
                                                                 ShenandoahAllocRequest& req, size_t& size) {
  assert(req.is_lab_alloc(), "Precondition");
  assert(r->was_early_recycled_with_fwd_table(), "Precondition");
  assert(!req.is_gc_alloc(), "GC allocs follow a different path");
  const size_t min_size       = req.min_size();
  const size_t max_size       = req.size();

  HeapWord* top = r->top();
  const size_t used_before = r->used_with_reserve<true>();
  HeapWord* alloc_limit = r->alloc_end<true>();
  HeapWord* conflict = r->get_next_conflict<true>();
  HeapWord* result = nullptr;;
  ShenandoahMarkingContext* ctx = nullptr;
  assert((top < conflict) && (top + PLAB::min_size() <= conflict), "Invariant");
  if (top + min_size <= conflict) {
    // allocate in this region
    if (top + max_size <= conflict) {
      size = max_size;
    } else {
      size = conflict - top;
    }
    result = top;
    HeapWord* candidate_top = result + size;
    if (candidate_top > conflict) {
      ShenandoahMarkingContext* const ctx = _heap->marking_context();
      conflict = ctx->get_next_marked_addr_ignore_tams(candidate_top, alloc_limit);
      r->set_next_conflict<true>(conflict);
    }
    if (candidate_top == conflict) {
      if (ctx == nullptr) {
        ctx = _heap->marking_context();
      }
      const size_t min_fill = ShenandoahHeap::min_fill_size();
      HeapWord* new_top = candidate_top + min_fill;
      conflict = ctx->get_next_marked_addr_ignore_tams(new_top, alloc_limit);
      if (new_top >= conflict) {
        new_top = ctx->get_next_unmarked_addr_ignore_tams(new_top + 1, alloc_limit);
        conflict = ctx->get_next_marked_addr_ignore_tams(new_top, alloc_limit);
      }
      // Waste comes after the allocation, because we align top to avoid mark-word conflicts.
      req.set_waste(new_top - candidate_top);
      r->set_top(new_top);
      r->set_next_conflict<true>(conflict);
    } else {
      r->set_top(candidate_top);
      req.set_waste(0);
    }
    req.set_actual_size(size);
    increase_early_recycled_tlab_regions_used(r->used_with_reserve<true>() - used_before);
    r->make_young_on_first_early_recycle_alloc();
  }
  return result;
}

// Returns address of allocated object and adjusts top() if allocation is successful. Padding may be inserted following
// allocated memory in order to assure that top() points to unmarked memory.
// Returns nullptr without modifying top() if allocation fails.
HeapWord* ShenandoahFreeSet::try_allocate_shared_in_early_recycled(ShenandoahHeapRegion* r, size_t size,
                                                                   bool& should_retire, bool is_tlab_region) {
  ShenandoahMarkingContext* ctx = _heap->marking_context();
  assert(r->was_early_recycled_with_fwd_table(), "Precondition");
  HeapWord* alloc_end = r->alloc_end<true>();
  if (r->top() + size <= alloc_end) {
    HeapWord* result = r->top();
    HeapWord* object_end = result + size;
    HeapWord* new_top = ctx->get_next_unmarked_addr_ignore_tams(object_end, alloc_end);
    size_t pad = new_top - object_end;
    const size_t min_fill_size  = ShenandoahHeap::min_fill_size();
    if ((pad != 0) && (pad < min_fill_size)) {
      new_top = ctx->get_next_unmarked_addr_ignore_tams(new_top + min_fill_size, alloc_end);
    }
    const size_t used_before = r->used_with_reserve<true>();
    r->set_top(new_top);
    const size_t used_delta = r->used_with_reserve<true>() - used_before;
    if (is_tlab_region) {
      increase_early_recycled_tlab_regions_used(used_delta);
    } else {
      increase_early_recycled_shared_alloc_regions_used(used_delta);
    }
    r->make_young_on_first_early_recycle_alloc();
    should_retire = ((size_t) (alloc_end - new_top) < PLAB::min_size());
    return result;
  } else if (r->top() + PLAB::min_size() > alloc_end) {
    should_retire = true;
    return nullptr;
  } else {
    should_retire = false;
    return nullptr;
  }
}

// Returns address of allocated memory and adjusts top() if allocation is successful.
// Returns nullptr without modifying top() if allocation fails.
HeapWord* ShenandoahFreeSet::try_allocate_from_no_table_early_recycled(ShenandoahAllocRequest& req) {

  // Allocation strategy:
  //  * If allocation request <= PLAB::min_size(), allocate from the last active region (the one with smallest gap)
  //  * Otherwise, if allcation request is lab and req.min_size() <= PLAB::min_size(), allocate from last active region
  //  * Otherwise, allocate from first acdtive region (the one with the largest gap)
  //
  //  * If a LAB allocation fails in its requested size from its targeted allocation region, allocate as large as
  //    possible within the targeted region. (This makes the most effective use of the available gap sizes)
  //
  // Fail fast if the allocation request cannot be satisfied at initially selected region and gap. Do not search for
  // larger gaps in the current region, and do not search other regions.

  assert(req.affiliation() == ShenandoahAffiliation::YOUNG_GENERATION, "Only allocate young on this path");
  size_t num_regions = num_no_table_regions();
  if (num_regions <= 0) {
    return nullptr;
  } else {
    size_t size = req.size();
    size_t region_index =
      ((size <= PLAB::min_size()) || (req.is_lab_alloc() && req.min_size() <= PLAB::min_size()))? num_regions - 1: 0;
    ShenandoahHeapRegion* r = get_no_table_region(region_index);
    uint32_t available = reuse_gap_cached(r, 0);
    if (available < size) {
      if (req.is_lab_alloc() && (available >= req.min_size())) {
        size = available;
      } else {
        return nullptr;
      }
    }
    HeapWord* orig_top = r->top();
    HeapWord* result = r->reuse_gap_start();
    // Note that we do not advance top() until after we decide to allocate within a gap. All of the memory above top
    // becomes available as soon as update refs finishes. This behavior preserves more of that memory for traditional uses.
    commit_reuse_alloc(r, result, available, size);
    remove_no_table_region(region_index);
    req.set_actual_size(size);
    req.set_waste(result - orig_top);

    size_t new_available = prepare_reuse_gap(r, PLAB::min_size());
    if (new_available >= PLAB::min_size()) {
      insert_no_table_region(r, new_available);
    } else {
      // This loop attempts to replace region r with a new region from the bench.  If the loop fails, the number of
      // active no-table regions will shrink.
      while (num_benched_no_table_regions() > 0) {
        // Replace the region that we are about to retire
        ShenandoahHeapRegion* replacement_candidate =
          _early_recycled_no_table_retired_regions[_early_recycled_no_table_retired_regions_count];
        _early_recycled_no_table_benched_regions_count--;
        _early_recycled_no_table_benched_used -= replacement_candidate->used_with_reserve<false>();
        new_available = prepare_reuse_gap(replacement_candidate, PLAB::min_size());
        if (new_available >= PLAB::min_size()) {
          insert_no_table_region(replacement_candidate, new_available);
          break;
        } else {
          // The candidate failed to provide minimal memory.  Retire it.
          replacement_candidate->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Retired_NO_FWT);
          insert_no_table_retired_region(replacement_candidate);
        }
      }
      r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Retired_NO_FWT);
      insert_no_table_retired_region(r);
    }
    return result;
  }
}

// Precondition: we are doing preprocessing.  The only prepared regions are the ones prepared for the purpose of becoming
// forward-table carrier regions.  Preprocessing cannot finish until the thread that invokes this function finishes its
// preprocessing work.
void ShenandoahFreeSet::publish_carrier_regions(size_t num_carrier_regions, ShenandoahCollectionSet* cset, bool concurrent) {
  static const CSetState fwt_state =
    ShenandoahEarlyRecycleInfo<true>::use_compact()? CSetState::REUSABLE_FWDTABLE_COMPACT: CSetState::REUSABLE_FWDTABLE_WIDE;
  size_t actual_carrier_regions = 0;
  {
    ShenandoahHeapLocker locker(_heap->lock());
    for (size_t i = 0; i < num_carrier_regions; i++) {
      ShenandoahHeapRegion*r = cset->cset_region(i);
      ShenandoahEarlyRecycleStatus status = r->get_early_recycle_status();
      if (status == ShenandoahEarlyRecycleStatus::Prepared_FWT) {
        bool success = recycle_during_evacuation<true>(r);
        if (success) {
          actual_carrier_regions++;
#undef KELVIN_CLAIM
#ifdef KELVIN_CLAIM
          log_info(gc)("publish_carrier_regions() is claiming carrier region %zu", r->index());
#endif
          success = r->compare_set_early_recycle_status(ShenandoahEarlyRecycleStatus::Prepared_FWT,
                                                        ShenandoahEarlyRecycleStatus::Claimed_FWT);
          assert(success, "Should be no contention during this effort");
          // The forwarding table is ready. Tell all Mutators to start using it. The purpose of publishing is to assure
          // that no mutators are still relying on mark-word forwarding for this region.
          cset->update_map_state(r->index(), fwt_state);
        } else {
          // There was not enough available memory within region r to hold even a single min-size PLAB
          r->abandon_early_recycle<true>();
        }
      } else if (status == ShenandoahEarlyRecycleStatus::Prepared_NO_FWT) {
        bool success = recycle_during_evacuation<false>(r);
        if (!success) {
          // There was not enough available memory within region r to hold even a single min-size PLAB
          r->abandon_early_recycle<true>();
        }
      }
    }
  }
  // Everything stored above should become visible to other threads after handshake
  OrderAccess::storeload();
#ifdef KELVIN_DEBUG
  log_info(gc)("Moving to rendezvous() with intent to publish %zu bootstrap regions", num_carrier_regions);
#endif
  if (concurrent) {
    // When the control thread invokes publish_prepared_regions(), current thread is not suspendible
    // and we don't need to leave the Suspendible Set.
    SuspendibleThreadSetLeaver stsl(Thread::current()->is_suspendible_thread());
    assert(!SafepointSynchronize::is_at_safepoint(), "Cannot rendezvous if we're at a safepoint");
    assert(!Thread::current()->is_suspendible_thread(), "must not hold STS join across rendezvous");
    _heap->rendezvous_threads("Switch to selected forward tables");
  }
  // else, no need to rendezvous because we are not running concurrently

  compare_set_first_unpublished_fwt(0, num_carrier_regions);
  compare_set_upper_bound_on_unpublished_fwt(0, num_carrier_regions);

  // We don't count this memory as published, because we do not intend for this memory to be directly available to
  // GC workers.

  // For the same reason, we make no endowments to collector or old-collector reserves.

#define DMITRY_TODO
#ifdef DMITRY_TODO
  log_info(gc)("DMITRY: These %zu of %zu regions have been prepared to carry forwarding tables for other regions",
               actual_carrier_regions, num_carrier_regions);
  for (size_t i = 0; i < num_carrier_regions; i++) {
    ShenandoahHeapRegion* r = cset->cset_region(i);
    if (r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Claimed_FWT) {
      log_info(gc)(" Region %zu has available words: %zu", r->index(), r->alloc_end<true>() - r->bottom());
    } else {
      log_info(gc)(" Planned carrier region %zu was abandoned.  Should be extremely rare", r->index());
    }
  }
  // Dmitry: note that it is possible in very rare scenario that there is no candidate carrier region. If this happens,
  // we'll just have to build the first few forwarding tables in region, until we've evacuated at least one region that
  // can serve as a carrier region for other forewarding tables. We still won't bother to prune, because this should be
  // so rare that it "is not worth the effort of special case code" (says Kelvin).

  log_info(gc)("The regions are already CLAIMED for your exclusive use");
  log_info(gc)("When you are done with each region, you should call:");
  log_info(gc)("  free_set->gc_worker_unclaim_early_recycle_region(r) if the region still has PLAB:min_size()");
  log_info(gc)("  free_set->gc_worker_retire_early_recycle_region(r) otherwise");
  log_info(gc)(" Note: before unclaiming, you should set r->alloc_end to bottom of last carried forward table");

  // Since DMITRY code not yet implemented, unclaim these early recycled regions so they can hold evacuations.
  for (size_t i = 0; i < num_carrier_regions; i++) {
    ShenandoahHeapRegion* r = cset->cset_region(i);
    if (r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Claimed_FWT) {
#undef KELVIN_CLAIM
#ifdef KELVIN_CLAIM
      log_info(gc)("publish_carrier_regions() is unclaiming region %zu", r->index());
#endif
      gc_worker_unclaim_early_recycle_region(r, i);
    }
  }
#endif
}

bool ShenandoahFreeSet::publish_prepared_regions(uint worker_id, uint workers, bool concurrent,
                                                 bool cset_is_finished, ShenandoahCollectionSet* cset, bool is_generational) {
  static const CSetState fwt_state =
    ShenandoahEarlyRecycleInfo<true>::use_compact()? CSetState::REUSABLE_FWDTABLE_COMPACT: CSetState::REUSABLE_FWDTABLE_WIDE;

  size_t now_prepared = fwt_regions_prepared();
  size_t original_published = fwt_regions_published();
  size_t consumed_regions = fwt_regions_consumed_by_gc();
  // Publish if:
  //  (Nothing has been published yet and we have at least one (probably more) prepared regions) or
  //  ((Prepared > previously published) and
  //   ((there are no more regions to prepare (aka cset_is_finished)) or
  //    (original_published - consumed_regions < workers)))
  // unless we decide otherwise below
#undef KELVIN_DEBUG
#ifdef KELVIN_DEBUG
  bool failed_lock = false;
  bool lost_race = false;
  bool unworthy = false;
#endif

  if (((original_published == 0) && (now_prepared > 0)) ||
      ((now_prepared > original_published) && (cset_is_finished || (original_published - consumed_regions < workers)))) {
    uint32_t started, finished;
    fwt_handshakes(started, finished);
    if ((started == finished) && fwt_start_handshake(started, finished)) {
#ifdef KELVIN_DEBUG
      log_info(gc)("worker %u acquired lock with started: %u, finished: %u", worker_id, started + 1, finished);
      log_info(gc)("%s worker %u has publish lock because original_published: %zu, now_prepared: %zu, consumed: %zu",
                   cset_is_finished? "Finished": "Unfinished", 
                   worker_id, original_published, now_prepared, consumed_regions);
#endif
      // We hold exclusive lock for publishing fwt regions.  Refresh unpublished range because other workers may have prepared
      // additional regions while we were acquiring publish lock.
      size_t bytes_to_publish = 0;
      size_t regions_to_publish = 0;
      size_t first_unpublished = first_unpublished_fwt();
      size_t upper_bound_on_unpublished = upper_bound_on_unpublished_fwt();
#ifdef KELVIN_DEBUG
      log_info(gc)("worker %u examining regions from %zu to upper bound %zu",
                   worker_id, first_unpublished, upper_bound_on_unpublished);
#endif
      size_t index = first_unpublished;
      {
        ShenandoahHeapLocker locker(_heap->lock());
        while (true) {
          while (index < upper_bound_on_unpublished) {
            ShenandoahHeapRegion* r = cset->cset_region(index);
            ShenandoahEarlyRecycleStatus status = r->get_early_recycle_status();
#ifdef KELVIN_DEBUG
            log_info(gc)("worker %u fetched @ index %zu, examining region %zu, status is %s", worker_id, index, r->index(),
                         ShenandoahEarlyRecycleInfo<true>::status_name(status));
#endif
            if (status == ShenandoahEarlyRecycleStatus::Prepared_FWT) {
              // The forwarding table is ready. Tell all Mutators to start using it. The purpose of publishing is to assure
              // that no mutators are still relying on mark-word forwarding for this region.
              bool success = recycle_during_evacuation<true>(r);
              if (success) {
                regions_to_publish++;
                bytes_to_publish += (r->alloc_end<true>() - r->top()) * HeapWordSize;
                success = r->compare_set_early_recycle_status(ShenandoahEarlyRecycleStatus::Prepared_FWT,
                                                              ShenandoahEarlyRecycleStatus::Publishing_FWT);
                assert(success, "Lock violation");
                cset->update_map_state(r->index(), fwt_state);
#ifdef KELVIN_DEBUG
                log_info(gc)("worker %u sets region %zu status to Publishing_FWT, bytes_to_publish: %zu",
                             worker_id, r->index(), (r->alloc_end<true>() - r->top()) * HeapWordSize);
#endif
              } else {
                // There was not enough available memory within region r to hold even a single min-size PLAB
                r->abandon_early_recycle<true>();
              }
#ifdef KELVIN_DEBUG
            } else {
              log_info(gc)("worker %u skipping over region %zu because status is %s",
                           worker_id, r->index(), ShenandoahEarlyRecycleInfo<true>::status_name(status));
#endif
            }
            index++;
          }
          size_t new_upper_bound_on_unpublished = upper_bound_on_unpublished_fwt();
#ifdef KELVIN_DEBUG
          log_info(gc)("worker %u re-queries upper_bound_on_unpublished after examining all previously unpublished: %zu",
                       worker_id, new_upper_bound_on_unpublished);
#endif
          if (new_upper_bound_on_unpublished == upper_bound_on_unpublished) {
            break;
          } else {
            // Otherwise, more regions have been prepared.  Let's try to publish them as well.
            upper_bound_on_unpublished = new_upper_bound_on_unpublished;
#ifdef KELVIN_DEBUG
            log_info(gc)("worker %u extends its search for publishable to %zu", worker_id, upper_bound_on_unpublished);
#endif
          }
        }
      }  // release the heap lock here

      // Everything stored above should become visible to other threads after handshake
      OrderAccess::storeload();
      if (concurrent) {
#ifdef KELVIN_DEBUG
        log_info(gc)("Worker %u moving to rendezvous() with intent to publish %zu regions, %zu bytes",
                     worker_id, regions_to_publish, bytes_to_publish);
#endif
#undef KELVIN_SUSPENDIBLE
#ifdef KELVIN_SUSPENDIBLE
        log_info(gc)("worker %u leaves Suspendible to rendezvous", worker_id);
#endif
        // When the control thread invokes publish_prepared_regions(), current thread is not suspendible
        // and we don't need to leave the Suspendible Set.
        SuspendibleThreadSetLeaver stsl(Thread::current()->is_suspendible_thread());
        assert(!SafepointSynchronize::is_at_safepoint(), "Cannot rendezvous if we're at a safepoint");
        assert(!Thread::current()->is_suspendible_thread(), "must not hold STS join across rendezvous");
#ifdef KELVIN_DEBUG
        log_info(gc)("Worker %u satisfied is_suspendible_thread() test", worker_id);
#endif
        _heap->rendezvous_threads("Switch to selected forward tables");
#ifdef KELVIN_DEBUG
        log_info(gc)("worker %u back from rendezous_threads, first_unpublished: %zu, upper_bound: %zu",
                     worker_id, first_unpublished, upper_bound_on_unpublished);
#endif
#ifdef KELVIN_SUSPENDIBLE
        log_info(gc)("worker %u reattaches Suspendible after rendezvous", worker_id);
#endif
      } else {
#ifdef KELVIN_DEBUG
        log_info(gc)("worker %u skips rendezous_threads because we're in degen, first_unpublished: %zu, upper_bound: %zu",
                     worker_id, first_unpublished, upper_bound_on_unpublished);
#endif
      }
      size_t first_newly_published = upper_bound_on_unpublished;
      size_t last_newly_published = 0;
      size_t new_first_unpublished = upper_bound_on_unpublished;
      size_t new_last_unpublished = first_unpublished;
      for (size_t index = first_unpublished; index < upper_bound_on_unpublished; index++) {
        ShenandoahHeapRegion* r = cset->cset_region(index);
        ShenandoahEarlyRecycleStatus status = r->get_early_recycle_status();
        if (status == ShenandoahEarlyRecycleStatus::Publishing_FWT) {
          bool success = r->compare_set_early_recycle_status(ShenandoahEarlyRecycleStatus::Publishing_FWT,
                                                             ShenandoahEarlyRecycleStatus::Published_FWT);
#ifdef KELVIN_DEBUG
          log_info(gc)("worker %u %s to change region %zu (at cset index %zu) status from Publishing_FWT to Published_FWT",
                       worker_id, success? "succeeded": "failed", r->index(), index);
#endif
          assert(success, "Lock violation");
          if (index < first_newly_published) {
            first_newly_published = index;
          }
          if (index > last_newly_published) {
            last_newly_published = index;
          }
          // This would be the time to prune region r, given that its forward table has now been published. We'd rather
          // not prune, because that extends the efforts spent in publishing, ultimately extending the time of the
          // evacuation cycle.  Pruning is unnecessary since we are planning to use consolidated forward tables residing
          // in regions that do not have active mark words.
        } else if ((status == ShenandoahEarlyRecycleStatus::Planned_FWT)
                   || (status == ShenandoahEarlyRecycleStatus::Prepared_FWT)) {
          if (new_first_unpublished == upper_bound_on_unpublished) {
            new_first_unpublished = index;
          }
          new_last_unpublished = index;
        }
      }
#ifdef KELVIN_DEBUG
      log_info(gc)("worker %u published %zu regions, representing %zu bytes", worker_id, regions_to_publish, bytes_to_publish);
      log_info(gc)("worker %u refined unpublished range is from %zu to %zu",
                   worker_id, new_first_unpublished, new_last_unpublished);
#endif

      if (first_unpublished < upper_bound_on_unpublished) {
        // If the loop iterates, adjust the bounds when appropriate.  Otherwise, leave bounds as is.

        // If this fails, the range has already expanded downward. Only this worker thread can shrink the range, because
        // this thread holds the publish lock.
        compare_set_first_unpublished_fwt(first_unpublished, new_first_unpublished);

        if (new_last_unpublished >= new_first_unpublished) {
          // If this fails, the range has already expanded upward. Only this worker thread can shrink the range, because
          // this thread holds the publish lock.
          compare_set_upper_bound_on_unpublished_fwt(upper_bound_on_unpublished, new_last_unpublished + 1);
        }
      }

      // Published is at least as much as was prepared before our handshake. It's likely more, but we
      // don't know that for sure, so we act conservatively.
      add_to_fwt_regions_published(regions_to_publish);

      // Makes no sense to transfer to Mutator if we are in degenerated GC.
      if (concurrent) {
        size_t total_available_to_xfer = add_to_fwt_bytes_published(bytes_to_publish);

        // Still holding the handshake lock, transfer as much memory as possible from Reserves to Mutator.
        if (is_generational) {
          size_t young_transfers = young_fwt_bytes_to_mutator();
          size_t old_transfers = old_fwt_bytes_to_mutator();
          size_t transferable = total_available_to_xfer - (young_transfers + old_transfers);
#ifdef KELVIN_DEBUG
          log_info(gc)("worker %u transferable is %zu bytes", worker_id, transferable);
#endif
          size_t newly_transferred = endow_mutator_from_collector(transferable);
          size_t transfer_from_collector = newly_transferred;
          set_young_fwt_bytes_to_mutator(young_transfers + newly_transferred);
          transferable -= newly_transferred;
          newly_transferred = endow_mutator_from_old_collector(transferable);
          size_t transfer_from_old_collector = newly_transferred;
          set_old_fwt_bytes_to_mutator(old_transfers + newly_transferred);
#ifdef KELVIN_DEBUG
          log_info(gc)("worker %u transferred %zu bytes from collector and %zu bytes from old_collector",
                       worker_id, transfer_from_collector, transfer_from_old_collector);
#endif
        } else {
          size_t young_transfers = young_fwt_bytes_to_mutator();
          size_t transferable = total_available_to_xfer - young_transfers;
          size_t newly_transferred = endow_mutator_from_collector(transferable);
          size_t transfer_from_collector = newly_transferred;
          set_young_fwt_bytes_to_mutator(young_transfers + newly_transferred);
#ifdef KELVIN_DEBUG
          log_info(gc)("worker %u transferred %zu bytes from collector", worker_id, transfer_from_collector);
#endif
        }
      }

      size_t first_unclaimed_young_fwt = _first_unclaimed_young_fwt.load_relaxed();
      size_t upper_bound_on_unclaimed_young_fwt = _upper_bound_on_unclaimed_young_fwt.load_relaxed();
      size_t first_unclaimed_old_fwt = _first_unclaimed_old_fwt.load_relaxed();
      size_t upper_bound_on_unclaimed_old_fwt = _upper_bound_on_unclaimed_old_fwt.load_relaxed();

      while (first_newly_published < first_unclaimed_young_fwt) {
        if (_first_unclaimed_young_fwt.compare_set(first_unclaimed_young_fwt, first_newly_published)) {
          break;
        } else {
          // compare-set failed because somebody unclaimed or claimed since we last queried.
          first_unclaimed_young_fwt = _first_unclaimed_young_fwt.load_relaxed();
        }
      }

      while (first_newly_published < first_unclaimed_old_fwt) {
        if (_first_unclaimed_old_fwt.compare_set(first_unclaimed_old_fwt, first_newly_published)) {
          break;
        } else {
          // compare-set failed because somebody unclaimed or claimed since we last queried.
          first_unclaimed_old_fwt = _first_unclaimed_old_fwt.load_relaxed();
        }
      }

      size_t new_upper_bound = last_newly_published + 1;
      while (new_upper_bound > upper_bound_on_unclaimed_young_fwt) {
        if (_upper_bound_on_unclaimed_young_fwt.compare_set(upper_bound_on_unclaimed_young_fwt, new_upper_bound)) {
          break;
        } else {
          // compare-set failed because somebody unclaimed or claimed since we last queried.
          upper_bound_on_unclaimed_young_fwt = _upper_bound_on_unclaimed_young_fwt.load_relaxed();
        }
      }

      while (new_upper_bound > upper_bound_on_unclaimed_old_fwt) {
        if (_upper_bound_on_unclaimed_old_fwt.compare_set(upper_bound_on_unclaimed_old_fwt, new_upper_bound)) {
          break;
        } else {
          // compare-set failed because somebody unclaimed or claimed since we last queried.
          upper_bound_on_unclaimed_old_fwt = _upper_bound_on_unclaimed_old_fwt.load_relaxed();
        }
      }

      // Release the publication lock
      bool result = fwt_finish_handshake(started+1, finished);
      assert(result, "Nobody else should modify starts and finishes while I hold the lock");
#ifdef KELVIN_DEBUG
      log_info(gc)("worker %d %s finished handshake with started: %u, finished: %u",
                   worker_id, result? "successfully": "unsuccessfully", started+1, finished+1);
#endif
      if (regions_to_publish > 0) {
        return true;
      } else {
        // else, we did not publish anything; some other thread must have published what we planned to publish.
        // fall through without publishing
#ifdef KELVIN_DEBUG
        lost_race = true;
#endif
      }
    } else {
      // else, we did not get the publication lock
#ifdef KELVIN_DEBUG
      log_info(gc)("Worker %u failed to get the lock: started: %u should equal finished: %u", worker_id, started, finished);
      failed_lock = true;
#endif
    }
  } else {
    // else, not worthwhile to publish.  we'll wait until the need is greater or more unpublished have accumulated
#ifdef KELVIN_DEBUG
    unworthy = true;
#endif
  }
#ifdef KELVIN_DEBUG
  log_info(gc)("%s worker %u did not publish because %s, %s, %s", cset_is_finished? "Finished": "Unfinished", worker_id,
               unworthy? "unworthy": "worthy", failed_lock? "failed lock": "obtained lock", lost_race? "lost race": "won race");
  log_info(gc)("  original_published: %zu, now_prepared: %zu, consumed: %zu",
               original_published, now_prepared, consumed_regions);
#endif
  // If we fall through to here, we "chose" not to publish, so no need to publish again.
  return false;
}
