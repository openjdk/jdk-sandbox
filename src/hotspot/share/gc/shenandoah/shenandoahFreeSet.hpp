/*
 * Copyright (c) 2016, 2019, Red Hat, Inc. All rights reserved.
 * Copyright Amazon.com Inc. or its affiliates. All Rights Reserved.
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

#ifndef SHARE_GC_SHENANDOAH_SHENANDOAHFREESET_HPP
#define SHARE_GC_SHENANDOAH_SHENANDOAHFREESET_HPP

#include "gc/shared/plab.hpp"
#include "gc/shenandoah/shenandoahHeap.hpp"
#include "gc/shenandoah/shenandoahHeapRegionSet.hpp"
#include "gc/shenandoah/shenandoahLock.hpp"
#include "gc/shenandoah/shenandoahSimpleBitMap.hpp"
#include "logging/logStream.hpp"
#include "runtime/atomic.hpp"

typedef ShenandoahLock                           ShenandoahRebuildLock;
typedef ShenandoahLocker<ShenandoahRebuildLock>  ShenandoahRebuildLocker;

// Each ShenandoahHeapRegion is associated with a ShenandoahFreeSetPartitionId.
enum class ShenandoahFreeSetPartitionId : uint8_t {
  Mutator,                      // Region is in the Mutator free set: available memory is available to mutators.
  Collector,                    // Region is in the Collector free set: available memory is reserved for evacuations.
  OldCollector,                 // Region is in the Old Collector free set:
                                //    available memory is reserved for old evacuations and for promotions.
  NotFree                       // Region is in no free set: it has no available memory.  Consult region affiliation
                                //    to determine whether this retired region is young or old.  If young, the region
                                //    is considered to be part of the Mutator partition.  (When we retire from the
                                //    Collector partition, we decrease total_region_count for Collector and increaese
                                //    for Mutator, making similar adjustments to used (net impact on available is neutral).
};

// ShenandoahRegionPartitions provides an abstraction to help organize the implementation of ShenandoahFreeSet.  This
// class implements partitioning of regions into distinct sets.  Each ShenandoahHeapRegion is either in the Mutator free set,
// the Collector free set, or in neither free set (NotFree).  When we speak of a "free partition", we mean partitions that
// for which the ShenandoahFreeSetPartitionId is not equal to NotFree.
class ShenandoahRegionPartitions {

using idx_t = ShenandoahSimpleBitMap::idx_t;

public:
  // We do not maintain counts, capacity, or used for regions that are not free.  Informally, if a region is NotFree, it is
  // in no partition.  NumPartitions represents the size of an array that may be indexed by Mutator or Collector.
  static constexpr ShenandoahFreeSetPartitionId NumPartitions     =      ShenandoahFreeSetPartitionId::NotFree;
  static constexpr int                          IntNumPartitions  =  int(ShenandoahFreeSetPartitionId::NotFree);
  static constexpr uint                         UIntNumPartitions = uint(ShenandoahFreeSetPartitionId::NotFree);

private:
  const idx_t _max;           // The maximum number of heap regions
  const size_t _region_size_bytes;
  const ShenandoahFreeSet* _free_set;
  // For each partition, we maintain a bitmap of which regions are affiliated with his partition.
  ShenandoahSimpleBitMap _membership[UIntNumPartitions];
  // For each partition, we track an interval outside of which a region affiliated with that partition is guaranteed
  // not to be found. This makes searches for free space more efficient.  For each partition p, _leftmosts[p]
  // represents its least index, and its _rightmosts[p] its greatest index. Empty intervals are indicated by the
  // canonical [_max, -1].
  idx_t _leftmosts[UIntNumPartitions];
  idx_t _rightmosts[UIntNumPartitions];

  // Allocation for humongous objects needs to find regions that are entirely empty.  For each partion p, _leftmosts_empty[p]
  // represents the first region belonging to this partition that is completely empty and _rightmosts_empty[p] represents the
  // last region that is completely empty.  If there is no completely empty region in this partition, this is represented
  // by the canonical [_max, -1].
  idx_t _leftmosts_empty[UIntNumPartitions];
  idx_t _rightmosts_empty[UIntNumPartitions];

  // For each partition p:
  //  _capacity[p] represents the total amount of memory within the partition, including retired regions, as adjusted
  //                       by transfers of memory between partitions
  //  _used[p] represents the total amount of memory that has been allocated within this partition (either already
  //                       allocated as of the rebuild, or allocated since the rebuild).
  //  _available[p] represents the total amount of memory that can be allocated within partition p, calculated from
  //                       _capacity[p] minus _used[p], where the difference is computed and assigned under heap lock
  //
  //  _region_counts[p] represents the number of regions associated with the partition which currently have available memory.
  //                       When a region is retired from partition p, _region_counts[p] is decremented.
  //  total_region_counts[p] is _capacity[p] / RegionSizeBytes.
  //  _empty_region_counts[p] is number of regions associated with p which are entirely empty
  //
  // capacity and used values are expressed in bytes.
  //
  // When a region is retired, the used[p] is increased to account for alignment waste.  capacity is unaffected.
  //
  // When a region is "flipped", we adjust capacities and region counts for original and destination partitions.  We also
  // adjust used values when flipping from mutator to collector.  Flip to old collector does not need to adjust used because
  // only empty regions can be flipped to old collector.
  //
  // All memory quantities (capacity, available, used) are represented in bytes.

  size_t _capacity[UIntNumPartitions];

  size_t _used[UIntNumPartitions];
  size_t _available[UIntNumPartitions];

  // Some notes:
  //  total_region_counts[p] is _capacity[p] / region_size_bytes
  //  retired_regions[p] is total_region_counts[p] - _region_counts[p]
  //  _empty_region_counts[p] <= _region_counts[p] <= total_region_counts[p]
  //  affiliated regions is total_region_counts[p] - empty_region_counts[p]
  //  used_regions is affilaited_regions * region_size_bytes
  //  _available[p] is _capacity[p] - _used[p]
  size_t _region_counts[UIntNumPartitions];
  size_t _empty_region_counts[UIntNumPartitions];

  // Humongous waste, in bytes, can exist in Mutator partition for recently allocated humongous objects
  // and in OldCollector partition for humongous objects that have been promoted in place.
  size_t _humongous_waste[UIntNumPartitions];

  // For each partition p, _left_to_right_bias is true iff allocations are normally made from lower indexed regions
  // before higher indexed regions.
  bool _left_to_right_bias[UIntNumPartitions];

  inline bool is_mutator_partition(ShenandoahFreeSetPartitionId p);
  inline bool is_young_collector_partition(ShenandoahFreeSetPartitionId p);
  inline bool is_old_collector_partition(ShenandoahFreeSetPartitionId p);
  inline bool available_implies_empty(size_t available);

#ifndef PRODUCT
  void dump_bitmap_row(idx_t region_idx) const;
  void dump_bitmap_range(idx_t start_region_idx, idx_t end_region_idx) const;
  void dump_bitmap() const;
#endif
public:
  ShenandoahRegionPartitions(size_t max_regions, ShenandoahFreeSet* free_set);
  ~ShenandoahRegionPartitions() {}

  inline idx_t max() const { return _max; }

  // At initialization, reset OldCollector tallies
  void initialize_old_collector();

  // Remove all regions from all partitions and reset all bounds
  void make_all_regions_unavailable();

  // Set the partition id for a particular region without adjusting interval bounds or usage/capacity tallies
  inline void raw_assign_membership(size_t idx, ShenandoahFreeSetPartitionId p) {
    _membership[int(p)].set_bit(idx);
  }

  // Clear the partition id for a particular region without adjusting interval bounds or usage/capacity tallies
  inline void raw_clear_membership(size_t idx, ShenandoahFreeSetPartitionId p) {
    _membership[int(p)].clear_bit(idx);
  }

  void one_region_is_no_longer_empty(ShenandoahFreeSetPartitionId partition);

  // Set the Mutator intervals, usage, and capacity according to arguments.  Reset the Collector intervals, used, capacity
  // to represent empty Collector free set.  We use this at the end of rebuild_free_set() to avoid the overhead of making
  // many redundant incremental adjustments to the mutator intervals as the free set is being rebuilt.
  void establish_mutator_intervals(idx_t mutator_leftmost, idx_t mutator_rightmost,
                                   idx_t mutator_leftmost_empty, idx_t mutator_rightmost_empty,
                                   size_t total_mutator_regions, size_t empty_mutator_regions,
                                   size_t mutator_region_count, size_t mutator_used, size_t mutator_humongous_words_waste);

  // Set the OldCollector intervals, usage, and capacity according to arguments.  We use this at the end of rebuild_free_set()
  // to avoid the overhead of making many redundant incremental adjustments to the mutator intervals as the free set is being
  // rebuilt.
  void establish_old_collector_intervals(idx_t old_collector_leftmost, idx_t old_collector_rightmost,
                                         idx_t old_collector_leftmost_empty, idx_t old_collector_rightmost_empty,
                                         size_t total_old_collector_region_count, size_t old_collector_empty,
                                         size_t old_collector_regions, size_t old_collector_used,
                                         size_t old_collector_humongous_words_waste);

  void establish_interval(ShenandoahFreeSetPartitionId partition, idx_t low_idx, idx_t high_idx,
                          idx_t low_empty_idx, idx_t high_empty_idx);

  // Shrink the intervals associated with partition when region idx is removed from this free set
  inline void shrink_interval_if_boundary_modified(ShenandoahFreeSetPartitionId partition, idx_t idx);

  // Shrink the intervals associated with partition when regions low_idx through high_idx inclusive are removed from this free set
  void shrink_interval_if_range_modifies_either_boundary(ShenandoahFreeSetPartitionId partition,
                                                         idx_t low_idx, idx_t high_idx, size_t num_regions);

  void expand_interval_if_boundary_modified(ShenandoahFreeSetPartitionId partition, idx_t idx, size_t capacity);
  void expand_interval_if_range_modifies_either_boundary(ShenandoahFreeSetPartitionId partition,
                                                         idx_t low_idx, idx_t high_idx,
                                                         idx_t low_empty_idx, idx_t high_empty_idx);

  // Retire region idx from within partition, , leaving its capacity and used as part of the original free partition's totals.
  // Requires that region idx is in in the Mutator or Collector partitions.  Hereafter, identifies this region as NotFree.
  // Any remnant of available memory at the time of retirement is added to the original partition's total of used bytes.
  // Return the number of waste bytes (if any).
  size_t retire_from_partition(ShenandoahFreeSetPartitionId p, idx_t idx, size_t used_bytes);

  // Retire all regions between low_idx and high_idx inclusive from within partition.  Requires that each region idx is
  // in the same Mutator or Collector partition.  Hereafter, identifies each region as NotFree.   Assumes that each region
  // is now considered fully used, since the region is presumably used to represent a humongous object.
  void retire_range_from_partition(ShenandoahFreeSetPartitionId partition, idx_t low_idx, idx_t high_idx);

  void unretire_to_partition(ShenandoahHeapRegion* region, ShenandoahFreeSetPartitionId which_partition);

  // Place region idx into free set which_partition.  Requires that idx is currently NotFree.
  void make_free(idx_t idx, ShenandoahFreeSetPartitionId which_partition, size_t region_capacity);

  // Place region idx into free partition new_partition, not adjusting used and capacity totals for the original and new partition.
  // available represents bytes that can still be allocated within this region.  Requires that idx is currently not NotFree.
  size_t move_from_partition_to_partition_with_deferred_accounting(idx_t idx, ShenandoahFreeSetPartitionId orig_partition,
                                                                   ShenandoahFreeSetPartitionId new_partition, size_t available);

  // Place region idx into free partition new_partition, adjusting used and capacity totals for the original and new partition.
  // available represents bytes that can still be allocated within this region.  Requires that idx is currently not NotFree.
  void move_from_partition_to_partition(idx_t idx, ShenandoahFreeSetPartitionId orig_partition,
                                        ShenandoahFreeSetPartitionId new_partition, size_t available);

  void transfer_used_capacity_from_to(ShenandoahFreeSetPartitionId from_partition, ShenandoahFreeSetPartitionId to_partition,
                                      size_t regions);

  // For recycled region r in the OldCollector partition but possibly not within the interval for empty OldCollector regions,
  // expand the empty interval to include this region.
  inline void adjust_interval_for_recycled_old_region_under_lock(ShenandoahHeapRegion* r);

  const char* partition_membership_name(idx_t idx) const;

  // Return the index of the next available region >= start_index, or maximum_regions if not found.
  idx_t find_index_of_next_available_region(ShenandoahFreeSetPartitionId which_partition,
                                                        idx_t start_index) const;

  // Return the index of the previous available region <= last_index, or -1 if not found.
  idx_t find_index_of_previous_available_region(ShenandoahFreeSetPartitionId which_partition,
                                                            idx_t last_index) const;

  // Return the index of the next available cluster of cluster_size regions >= start_index, or maximum_regions if not found.
  inline idx_t find_index_of_next_available_cluster_of_regions(ShenandoahFreeSetPartitionId which_partition,
                                                               idx_t start_index, size_t cluster_size) const;

  // Return the index of the previous available cluster of cluster_size regions <= last_index, or -1 if not found.
  inline idx_t find_index_of_previous_available_cluster_of_regions(ShenandoahFreeSetPartitionId which_partition,
                                                                   idx_t last_index, size_t cluster_size) const;

  inline bool in_free_set(ShenandoahFreeSetPartitionId which_partition, idx_t idx) const {
    return _membership[int(which_partition)].is_set(idx);
  }

  // Returns the ShenandoahFreeSetPartitionId affiliation of region idx, NotFree if this region is not currently in any partition.
  // This does not enforce that free_set membership implies allocation capacity.
  inline ShenandoahFreeSetPartitionId membership(idx_t idx) const {
    assert (idx < _max, "index is sane: %zu < %zu", idx, _max);
    ShenandoahFreeSetPartitionId result = ShenandoahFreeSetPartitionId::NotFree;
    for (uint partition_id = 0; partition_id < UIntNumPartitions; partition_id++) {
      if (_membership[partition_id].is_set(idx)) {
        assert(result == ShenandoahFreeSetPartitionId::NotFree, "Region should reside in only one partition");
        result = (ShenandoahFreeSetPartitionId) partition_id;
      }
    }
    return result;
  }

#ifdef ASSERT
  // Returns true iff region idx's membership is which_partition.  If which_partition represents a free set, asserts
  // that the region has allocation capacity.
  inline bool partition_id_matches(idx_t idx, ShenandoahFreeSetPartitionId which_partition) const;
#endif

  inline size_t region_size_bytes() const { return _region_size_bytes; };

  // The following four methods return the left-most and right-most bounds on ranges of regions representing
  // the requested set.  The _empty variants represent bounds on the range that holds completely empty
  // regions, which are required for humongous allocations and desired for "very large" allocations.
  //   if the requested which_partition is empty:
  //     leftmost() and leftmost_empty() return _max, rightmost() and rightmost_empty() return 0
  //   otherwise, expect the following:
  //     0 <= leftmost <= leftmost_empty <= rightmost_empty <= rightmost < _max
  idx_t leftmost(ShenandoahFreeSetPartitionId which_partition) const;
  idx_t rightmost(ShenandoahFreeSetPartitionId which_partition) const;
  idx_t leftmost_empty(ShenandoahFreeSetPartitionId which_partition);
  idx_t rightmost_empty(ShenandoahFreeSetPartitionId which_partition);

  bool is_empty(ShenandoahFreeSetPartitionId which_partition) const;

  inline void increase_region_counts(ShenandoahFreeSetPartitionId which_partition, size_t regions);
  inline void decrease_region_counts(ShenandoahFreeSetPartitionId which_partition, size_t regions);
  inline size_t get_region_counts(ShenandoahFreeSetPartitionId which_partition) {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    return _region_counts[int(which_partition)];
  }

  inline void increase_empty_region_counts(ShenandoahFreeSetPartitionId which_partition, size_t regions);
  inline void decrease_empty_region_counts(ShenandoahFreeSetPartitionId which_partition, size_t regions);
  inline size_t get_empty_region_counts(ShenandoahFreeSetPartitionId which_partition) {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    return _empty_region_counts[int(which_partition)];
  }

  inline void increase_capacity(ShenandoahFreeSetPartitionId which_partition, size_t bytes);
  inline void decrease_capacity(ShenandoahFreeSetPartitionId which_partition, size_t bytes);
  inline size_t get_capacity(ShenandoahFreeSetPartitionId which_partition) const {
    assert (which_partition < NumPartitions, "Partition must be valid");
    return _capacity[int(which_partition)];
  }

  inline size_t get_capacity_region_count(ShenandoahFreeSetPartitionId which_partition) const {
    return get_capacity(which_partition) / ShenandoahHeapRegion::region_size_bytes();
  }

  inline void increase_available(ShenandoahFreeSetPartitionId which_partition, size_t bytes);
  inline void decrease_available(ShenandoahFreeSetPartitionId which_partition, size_t bytes);
  inline size_t get_available(ShenandoahFreeSetPartitionId which_partition);

  void increase_used(ShenandoahFreeSetPartitionId which_partition, size_t bytes);
  inline void decrease_used(ShenandoahFreeSetPartitionId which_partition, size_t bytes);
  inline size_t get_used(ShenandoahFreeSetPartitionId which_partition) {
    assert (which_partition < NumPartitions, "Partition must be valid");
    return _used[int(which_partition)];
  }

  inline void increase_humongous_waste(ShenandoahFreeSetPartitionId which_partition, size_t bytes);
  inline void decrease_humongous_waste(ShenandoahFreeSetPartitionId which_partition, size_t bytes);

  inline size_t get_humongous_waste(ShenandoahFreeSetPartitionId which_partition);

  inline void set_bias_from_left_to_right(ShenandoahFreeSetPartitionId which_partition, bool value) {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    _left_to_right_bias[int(which_partition)] = value;
  }

  inline bool alloc_from_left_bias(ShenandoahFreeSetPartitionId which_partition) const {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    return _left_to_right_bias[int(which_partition)];
  }

  inline size_t capacity_of(ShenandoahFreeSetPartitionId which_partition) const {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    return _capacity[int(which_partition)];
  }

  inline size_t used_by(ShenandoahFreeSetPartitionId which_partition) const {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    return _used[int(which_partition)];
  }

  inline size_t available_in(ShenandoahFreeSetPartitionId which_partition) const {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    shenandoah_assert_heaplocked();
    assert(_available[int(which_partition)] == _capacity[int(which_partition)] - _used[int(which_partition)],
           "Expect available (%zu) equals capacity (%zu) - used (%zu) for partition %s",
           _available[int(which_partition)], _capacity[int(which_partition)], _used[int(which_partition)],
           partition_membership_name(idx_t(which_partition)));
    return _available[int(which_partition)];
  }

  // Return available_in assuming caller does not hold the heap lock but does hold the rebuild_lock.
  // The returned value may be "slightly stale" because we do not assure that every fetch of this value
  // sees the most recent update of this value.  Requiring the caller to hold the rebuild_lock assures
  // that we don't see "bogus" values that are "worse than stale".  During rebuild of the freeset, the
  // value of _available is not reliable.
  inline size_t available_in_locked_for_rebuild(ShenandoahFreeSetPartitionId which_partition) const {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    return _available[int(which_partition)];
  }

  // Returns bytes of humongous waste
  size_t humongous_waste(ShenandoahFreeSetPartitionId which_partition) const {
    assert (which_partition < NumPartitions, "selected free set must be valid");
    // This may be called with or without the global heap lock.  Changes to _humongous_waste[] are always made with heap lock.
    return _humongous_waste[int(which_partition)];
  }

  inline void set_capacity_of(ShenandoahFreeSetPartitionId which_partition, size_t value);

  inline void set_used_by(ShenandoahFreeSetPartitionId which_partition, size_t value);

  inline size_t count(ShenandoahFreeSetPartitionId which_partition) const { return _region_counts[int(which_partition)]; }

  // Assure leftmost, rightmost, leftmost_empty, and rightmost_empty bounds are valid for all free sets.
  // Valid bounds honor all of the following (where max is the number of heap regions):
  //   if the set is empty, leftmost equals max and rightmost equals 0
  //   Otherwise (the set is not empty):
  //     0 <= leftmost < max and 0 <= rightmost < max
  //     the region at leftmost is in the set
  //     the region at rightmost is in the set
  //     rightmost >= leftmost
  //     for every idx that is in the set {
  //       idx >= leftmost &&
  //       idx <= rightmost
  //     }
  //   if the set has no empty regions, leftmost_empty equals max and rightmost_empty equals 0
  //   Otherwise (the region has empty regions):
  //     0 <= leftmost_empty < max and 0 <= rightmost_empty < max
  //     rightmost_empty >= leftmost_empty
  //     for every idx that is in the set and is empty {
  //       idx >= leftmost &&
  //       idx <= rightmost
  //     }
  void assert_bounds() NOT_DEBUG_RETURN;
  // this checks certain sanity conditions related to the bounds with much less effort than is required to
  // more rigorously enforce correctness as is done by assert_bounds()
  void assert_bounds_sanity() NOT_DEBUG_RETURN;
};

// Publicly, ShenandoahFreeSet represents memory that is available to mutator threads.  The public capacity(), used(),
// and available() methods represent this public notion of memory that is under control of the mutator.  Separately,
// ShenandoahFreeSet also represents memory available to garbage collection activities for compaction purposes.
//
// The Shenandoah garbage collector evacuates live objects out of specific regions that are identified as members of the
// collection set (cset).
//
// The ShenandoahFreeSet tries to colocate survivor objects (objects that have been evacuated at least once) at the
// high end of memory.  New mutator allocations are taken from the low end of memory.  Within the mutator's range of regions,
// humongous allocations are taken from the lowest addresses, and LAB (local allocation buffers) and regular shared allocations
// are taken from the higher address of the mutator's range of regions.  This approach allows longer lasting survivor regions
// to congregate at the top of the heap and longer lasting humongous regions to congregate at the bottom of the heap, with
// short-lived frequently evacuated regions occupying the middle of the heap.
//
// Mutator and garbage collection activities tend to scramble the content of regions.  Twice, during each GC pass, we rebuild
// the free set in an effort to restore the efficient segregation of Collector and Mutator regions:
//
//  1. At the start of evacuation, we know exactly how much memory is going to be evacuated, and this guides our
//     sizing of the Collector free set.
//
//  2. At the end of GC, we have reclaimed all of the memory that was spanned by the cset.  We rebuild here to make
//     sure there is enough memory reserved at the high end of memory to hold the objects that might need to be evacuated
//     during the next GC pass.

class ShenandoahFreeSet : public CHeapObj<mtGC> {

using idx_t = ShenandoahSimpleBitMap::idx_t;
private:
  ShenandoahHeap* const _heap;
  ShenandoahRegionPartitions _partitions;

  // Temporarily holds mutator_Free allocatable bytes between prepare_to_rebuild() and finish_rebuild()
  size_t _prepare_to_rebuild_mutator_free;

  // This locks the rebuild process (in combination with the global heap lock).  Whenever we rebuild the free set,
  // we first acquire the global heap lock and then we acquire this _rebuild_lock in a nested context.  Threads that
  // need to check available, acquire only the _rebuild_lock to make sure that they are not obtaining the value of
  // available for a partially reconstructed free-set.
  //
  // Note that there is rank ordering of nested locks to prevent deadlock.  All threads that need to acquire both
  // locks will acquire them in the same order: first the global heap lock and then the rebuild lock.
  ShenandoahRebuildLock _rebuild_lock;


  size_t _total_humongous_waste;

  // We re-evaluate the left-to-right allocation bias whenever _alloc_bias_weight is less than zero.  Each time
  // we allocate an object, we decrement the count of this value.  Each time we re-evaluate whether to allocate
  // from right-to-left or left-to-right, we reset the value of this counter to _InitialAllocBiasWeight.
  ssize_t _alloc_bias_weight;

  const ssize_t INITIAL_ALLOC_BIAS_WEIGHT = 256;

  // All early recycled regions are placed into this array. The array is segmented as follows:
  //  First segment represents fwt-regions that are ideal for tlab allocations, then a gap
  //  Second segment represents fwt-regions that have been retired, then a gap
  //  Third segment represents fwt-regions that are set aside to shared allocations, indexed "negatively"
  //  Fourth segment is retired no-fwt regions
  //  Fifth segment is no-fwt regions, indexed "negatively" from the end of array
  ShenandoahHeapRegion** _early_recycled_regions;

  // This array associates a size_t value with each early recycled region.
  //  For tlab regions, this represents the maximum size of the allocatable tlab.
  //  For shared-alloc regions, this represents the allocatable memory (between top and end_of_alloc)
  //  For retired regions, this is a don't care.
  size_t* _early_recycled_regions_data;

  // This is an alias for _early_recycled_region_data.  The first N entries of the array represents regions
  // that are ideal candidates for tlab allocations.
  ShenandoahHeapRegion** _early_recycled_tlab_regions;
  size_t* _early_recycled_tlab_regions_data;
  size_t _early_recycled_tlab_regions_count;
  // bytes of used memory within early-recycled tlab regions
  size_t _early_recycled_tlab_used;

  // We prioritize allocation from the regions that have largest allocatable memory since these regions presumably have
  // the fewest conflicts with forwarded objects (and the smallest forwarding tables). If all goes well, we will finish
  // updating memory before we have to allocate from the regions that are "crowded" with forwarded objects. We do a
  // sequential search from low to high index to find the allocation region. If allocation from the region results in
  // less than PLAB::min_size() remaining available, we retire the region.
  ShenandoahHeapRegion** _early_recycled_shared_alloc_regions;
  size_t* _early_recycled_shared_alloc_regions_data;
  size_t _early_recycled_shared_alloc_regions_count;
  // bytes of used memory within early-recycled shared-alloc regions
  size_t _early_recycled_shared_alloc_used;

  // We don't bother to remove retired regions. We'll re-initialize recycled regions during next GC cycle.
  // We also do not maintain data for retired regions.
  ShenandoahHeapRegion** _early_recycled_retired_regions;
  size_t _early_recycled_retired_regions_count;
  // bytes of used memory within early-recycled retired regions
  size_t _early_recycled_retired_used;

  // This is the preferred number of active regions for no-table allocations during update refs.
  const size_t TargetNumActiveNoTableRegions = 7;

  // The last N slots of the _early_recycled_regions array hold regions that are available for early recycling without
  // forward table.
  // The no-table regions are iniitially sorted by mark-word conflicts, with least mark-words found in left-most position
  //
  //  * We try to keep 7 no-table regions active at a time, "sorted" by size of next-allocation-gap.
  //  * 7 is chosen because it allows a perfectly-packed "heap" data structure of height 2
  //  * These are kept in the seven left-most positions of the no-table regions array segment, which is where the initial
  //    values originated.
  //  * As entries are retired from the "active subset", we append them to the retired-region list, which starts at
  //    position 7 of the no-table region segment (immediately following the active regions).
  //  * Before retiring a region, we fetch the region that will be overwritten by retirement and insert it into the
  //    active set, when available.
  //  * When we want to retire a region and there are no more slots in the "retirement range", decrement retired_no_table_base
  //    and place the retired region at retired_no_table_base[0].  This effectively shrinks the active region count, which is
  //    the right thing to do, because there are no on-the-bench regions left to be made active.
  //  * Retire a region when we cannot find an allocation gap larger than PLAB::min_size()
  //
  // Having "more" active regions allows us to work with a better diversity of region allocation gap sizes.  We can allocate
  // more efficiently when we have better selection. But there's some overhead associated with keeping lots of regions
  // active, as we have to scan each one to find the first allocation gap.
  //
  // TODO: If/when we do CAS allocation within early-recycled no-table regions, I suggest that we increase the target number
  // of active regions to 15.  Perhaps we can partition the 32-bit requests component of the lock-word to be 16-bit count
  // from front-end of the no-table segment, and 16-bit count from the back-end of the no-table segment. Can do something
  // similar with CAS tlab-allocations.
  //
  // As future work, we should experiment with different target sizes for the active regions. Having more active regions lets
  // us more efficiently pack "smaller" allocations into "right-sized" smaller gaps, preserving larger gaps for when those
  // are needed by larger allocation requests.
  ShenandoahHeapRegion** _early_recycled_no_table_regions;
  ShenandoahHeapRegion** _early_recycled_no_table_retired_regions;
  ShenandoahHeapRegion** _early_recycled_no_table_regions_end;

  size_t* _early_recycled_no_table_regions_data;
  // We do not maintain regions_data for _early_recycled_no_table_retired_regions.

  size_t _early_recycled_no_table_regions_count;           // regions from which we are actively allocating
  size_t _early_recycled_no_table_retired_regions_count;   // regions with unsuitable remaning allocatable gaps
  size_t _early_recycled_no_table_total_regions_count;     // sum of active and retired, plus regions "not yet active"

  size_t _early_recycled_no_table_used;                    // bytes of used memory within active no-table regions
  size_t _early_recycled_no_table_retired_used;            // bytes of used memory within retired regions

  size_t _early_recycled_no_table_benched_regions_count;   // no-table regions that have not yet been made active (on the bench)
  size_t _early_recycled_no_table_benched_used;            // bytes of used memory within on-the-bench no-table regions

  // bytes used by young
  size_t _total_young_used;
  template<bool UsedByMutatorChanged, bool UsedByCollectorChanged>
  inline void recompute_total_young_used() {
    if (UsedByMutatorChanged || UsedByCollectorChanged) {
      shenandoah_assert_heaplocked();
      size_t used_by_mutator = _partitions.used_by(ShenandoahFreeSetPartitionId::Mutator);
      size_t used_by_collector = _partitions.used_by(ShenandoahFreeSetPartitionId::Collector);
      _total_young_used = used_by_mutator + used_by_collector;
    }
  }

  // bytes used by old
  size_t _total_old_used;
  template<bool UsedByOldCollectorChanged>
  inline void recompute_total_old_used() {
    if (UsedByOldCollectorChanged) {
      shenandoah_assert_heaplocked();
      size_t used_by_old_collector = _partitions.used_by(ShenandoahFreeSetPartitionId::OldCollector);
      _total_old_used = used_by_old_collector;
    }
  }

public:
  // We make this public so that native code can see its value
  // bytes used by global
  size_t _total_global_used;

  size_t num_tlab_regions() const {
    return _early_recycled_tlab_regions_count;
  }

  size_t num_shared_alloc_regions() const {
    return _early_recycled_shared_alloc_regions_count;
  }

  size_t num_retired_fwt_regions() const {
    return _early_recycled_retired_regions_count;
  }

  // Returns the number of active no-table regions.
  size_t num_no_table_regions() const {
    return _early_recycled_no_table_regions_count;
  }

  size_t num_retired_no_table_regions() const {
    return _early_recycled_no_table_retired_regions_count;
  }

  size_t num_benched_no_table_regions() const {
    return _early_recycled_no_table_benched_regions_count;
  }

  size_t early_recycled_no_table_benched_capacity() const {
    return _early_recycled_no_table_benched_regions_count * ShenandoahHeapRegion::region_size_bytes();
  }

  size_t early_recycled_no_table_benched_used() const {
    return _early_recycled_no_table_benched_used;
  }

  inline size_t total_no_table_regions() const {
    return _early_recycled_no_table_total_regions_count;
  }

  ShenandoahHeapRegion* get_no_table_region(size_t index) {
#define KELVIN_DEBUG_NO_TABLE
#ifdef KELVIN_DEBUG_NO_TABLE
    log_info(gc)("get_no_table_region(%zu) at effective offset %zu returns region %zu",
                 index, (_early_recycled_no_table_regions - _early_recycled_regions) + index,
                 _early_recycled_no_table_regions[index]->index());
#endif
    return _early_recycled_no_table_regions[index];
  }

  inline void set_no_table_region_slot(size_t slot_index, ShenandoahHeapRegion* r) {
#ifdef KELVIN_DEBUG_NO_TABLE
    log_info(gc)("set_no_table_region(%zu, region: %zu) at effective offset %zu",
                 slot_index, r->index(), (_early_recycled_no_table_regions - _early_recycled_regions) + slot_index);
#endif
    _early_recycled_no_table_regions[slot_index] = r;
  }

  ShenandoahHeapRegion* get_no_table_retired_region(size_t index) {
#ifdef KELVIN_DEBUG_NO_TABLE
    log_info(gc)("get_no_table_retired_region(%zu) at effective offset %zu returns region %zu",
                 index, (_early_recycled_no_table_retired_regions - _early_recycled_regions) + index,
                 _early_recycled_no_table_retired_regions[index]->index());
#endif
    return _early_recycled_no_table_retired_regions[index];
  }

  // Get the tlab region at requested index position.  Index 0 represents entry with largest allocatable tlab.
  // In general, lower index numbers have larger allocatable tlab memory than higher index numbers.  See discussion
  // of heapsort algorithm.
  //
  // Any call to insert or remove a shared-alloc region may renumber the shared-alloc regions.
  ShenandoahHeapRegion* get_tlab_region(size_t index) {
    // Do not assert that index < _early_recycled_tlab_regions_count because we reach beyond count during update-refs
    // initialization.
    return _early_recycled_tlab_regions[index];
  }

  // Get the shared allocation region at requested index position.  Index 0 represents entry with largest allocatable memory.
  // In general, lower index numbers have larger allocatable tlab memory than higher index numbers.  See discussion
  // of heapsort algorithm.
  //
  // Any call to insert or remove a shared-alloc retion may renumber the shared-alloc regions.
  ShenandoahHeapRegion* get_shared_alloc_region(size_t index) {
    assert(index < _early_recycled_shared_alloc_regions_count, "Precondition");
    return _early_recycled_shared_alloc_regions[-index];
  }

  inline void set_tlab_region_slot(size_t slot, ShenandoahHeapRegion* r) {
    _early_recycled_tlab_regions[slot] = r;
  }

  inline void save_no_table_region(size_t index_from_end, ShenandoahHeapRegion* r) {
#define KELVIN_DEBUG_NO_TABLE
#ifdef KELVIN_DEBUG_NO_TABLE
    log_info(gc)("save_no_table_region(index_from_end: %zu, region: %zu)", index_from_end, r->index());
    log_info(gc)("  effective offset: %zu", (_early_recycled_no_table_regions_end - _early_recycled_regions) - index_from_end);
#endif
    _early_recycled_no_table_regions_end[-index_from_end] = r;
  }

  inline void set_shared_alloc_region_slot(size_t slot, ShenandoahHeapRegion* r) {
    _early_recycled_shared_alloc_regions[slot] = r;
  }

  // Return retired region at index position between 0 and num_retired_fwt_regions() - 1.
  // Any call to insert() or remove tlab, shared-alloc, or retired regions may cause renumbering of the retired regions.
  ShenandoahHeapRegion* get_retired_fwt_region(size_t index);

  void sort_early_recycle_for_evac(size_t regions);
  void sort_early_recycle_no_table_for_update_refs(size_t num_no_fwt_regions);

private:
  // Prerequisite: _total_young_used and _total_old_used are valid
  template<bool UsedByMutatorChanged, bool UsedByCollectorChanged, bool UsedByOldCollectorChanged>
  inline void recompute_total_global_used() {
    if (UsedByMutatorChanged || UsedByCollectorChanged || UsedByOldCollectorChanged) {
      shenandoah_assert_heaplocked();
      _total_global_used = _total_young_used + _total_old_used;
    }
  }

  template<bool UsedByMutatorChanged, bool UsedByCollectorChanged, bool UsedByOldCollectorChanged>
  inline void recompute_total_used() {
    recompute_total_young_used<UsedByMutatorChanged, UsedByCollectorChanged>();
    recompute_total_old_used<UsedByOldCollectorChanged>();
    recompute_total_global_used<UsedByMutatorChanged, UsedByCollectorChanged, UsedByOldCollectorChanged>();
  }

  size_t _young_affiliated_regions;
  size_t _old_affiliated_regions;
  size_t _global_affiliated_regions;

  size_t _young_unaffiliated_regions;
  size_t _global_unaffiliated_regions;

  size_t _total_young_regions;
  size_t _total_global_regions;

  bool _allocating_from_early_recycled_regions;

  // The following early-recycle accounting fields are initialized to zero at start of evacuation.
  // They are updated with Atomic relaxed operations.
  //
  // After each forward table is built, we increment _fwt_regions_prepared. Then we ask if it is time to publish (handshake):
  //  Consult _fwt_handhsakes_started_and_finished.  If handshake is already in process, do not start.
  //  Consult _fwt_regions_published first.  Then subtract _fwt_regions_consumed_by_gc.  If difference is >= num_workers,
  //    do not start because there's plenty of runway and no urgency.
  //  Is (_fwt_regions_prepared - _fwt_regions_published) < half num_workers.  If so, publish.
  //    Publication is "atomic".  If  multiple workers attempt to publish simultaneously, one will succeed and others will fail.
  //    The worker that succeeds waits for handshake to finish.  Then it updates _fwt_regions_published and
  //    _fwt_bytes_available_to_gc.

  // After a publication handshake completes, the initiating worker thread updates _fwt_regions_published and
  // _fwt_bytes_available_to_gc.  Even though these bytes have not yet been "consumed" by the GC, they are now available
  // to the GC, so we can transfer memory from the free-set reserves.
  //  We don't yet know whether these bytes will be consumed by the young or old collector. Let's assume memory will be used by
  //  young first (because it's easier to flip mutator reserves back to young GC if our assumption is invalid).
  //    Let available_xfer_bytes = _fwt_bytes_available_to_gc - (_young_fwt_bytes_to_mutator + _old_fwt_bytes_to_mutator)
  //    Transfer up to available_xfer_bytes from Collector partition to mutator partition and adjust _young_fwt_bytes_to_mutator
  //    Recompute available_xfer_bytes
  //    Transfer up to available_xfer_bytes from OldCollector partition to mutator partition and adjust _old_fwt_bytes_to_mutator

  // When a GC worker obtains a PLAB or GCLAB from the _fwt_regions_published, it increases _fwt_regions_consumed_by_gc
  // and _fwt_bytes_consumed_by_young_gc or _fwt_bytes_consumed_by_old_gc. Reevaluate the question if
  //      (_fwt_regions_published - _fwt_regions_consumed_by_gc) < num_workers.
  // If true and if
  //      (_fwt_regions_prepared - _fwt_regions_published >= half num_workers)
  // start a publication handshake using the same protocol as above.

  Atomic<size_t> _fwt_regions_prepared;             // This many regions have been evacuated with built fwt
  Atomic<size_t> _fwt_bytes_prepared;               // This many bytes are available for allocation in regions with built fwt

  Atomic<size_t> _fwt_regions_published;            // Handshake has made these visible/available to all threads

  Atomic<size_t> _fwt_bytes_published;              // This many bytes available in published fwt regions (excludes fwt memory)
                                                    //  (aka bytes available to gc)

  // Regions/bytes consumed by GC may shrink when regions are unclaimed by GC workers which no longer have need for allocation.
  Atomic<size_t> _fwt_regions_consumed_by_gc;       // GC workers are allocating out of this many fwt regions
  Atomic<size_t> _fwt_bytes_consumed_by_young_gc;   // This many fwt bytes are claimed by GC workers for young evac
  Atomic<size_t> _fwt_bytes_consumed_by_old_gc;     // This many fwt bytes are claimed by GC workers for old/mixed evac

  // Regions/bytes retired by GC workers. A region is retired if available memory is less than PLAB::min_size()
  Atomic<size_t> _fwt_regions_retired;              // GC workers have retired region because
  Atomic<size_t>  _fwt_bytes_retired;               // Bytes which had been published, either allocated or retired before allocated
  
  // Bytes are transferred from reserves to mutator as soon as the bytes have been published rather than waiting for them
  // to be claimed.
  Atomic<size_t> _young_fwt_bytes_to_mutator;       // This many bytes were transferred from Collector to Mutator
  Atomic<size_t> _old_fwt_bytes_to_mutator;         // This many bytes were transferred from OldCollector to Mutator

  // High-order 32 unsigned bits represent started handshakes, low-order represents finished handshakes.  If these values
  // are not equal, a handshake is in process.
  Atomic<uint64_t> _fwt_handshakes_started_and_finished;

  // Although we begin evacuation of regions in order of increasing density, it may be that we finish evacuation and
  // preparation of forward tables out of order. This may require us to allocate the regions out of order.  Each alloc
  // request by a GC worker starts its search for an unclaimed region at _first_unclaimed_young_fwt or _first_unclaimed_old_fwt.
  // We only allocate regions that have been published. We cannot overwrite mark words until the region has been publsihed.

  // Within early_recycle_regions array, no young or unaffiliated published regions below are unclaimed (available)
  // Because of races and lazy updates, the region at _first_unclaimed_young_fwt may not be Published_FWT.
  Atomic<size_t> _first_unclaimed_young_fwt; 
  // Within early_recycle_regions array, no young or unaffiliated published regions at or above are unclaimed (available)
  // Because of races and lazy updates, the region at _last_unclaimed_young_fwt - 1 may not be Published_FWT. Empty range is
  // denoted by _first_unclaimed_young_fwt >= _upper_bound_on_unclaimed_young_fwt = 0.
  Atomic<size_t> _upper_bound_on_unclaimed_young_fwt;

  // Within early_recycle_regions array, no old or unaffiliated published regions below are unclaimed (available)
  // Because of races and lazy updates, the region at _first_unclaimed_young_old may not be Published_FWT.
  Atomic<size_t> _first_unclaimed_old_fwt; 
  // Within early_recycle_regions array, no old or unaffiliated publsihed regions at or above are unclaimed (available)
  // Because of races and lazy updates, the region at _upper_bound_on_unclaimed__old_fwt - 1 may not be Published_FWT.
  // Empty range is denoted by _first_unclaimed_old_fwt >= _upper_bound_on_unclaimed_old_fwt = 0.
  Atomic<size_t> _upper_bound_on_unclaimed_old_fwt;
  
  // Within early_recycle_regions array, no region below is Prepared_FWT.  Because of races and lazy updates, the
  // region at _first_unpublished_fwt may not be Prepared_FWT.
  Atomic<size_t> _first_unpublished_fwt;
  // Within early_recycle_regions array, none region at or above is Prepared_FWT.  Because of races and lazy updates,
  // the region at _upper_bound_on_unpublished_fwt - 1 may not be Prepared_FWT.
  // Empty range is denoted by _frst_unpublished_fwt >= _upper_bound_on_unpublished_fwt - 0.
  Atomic<size_t> _upper_bound_on_unpublished_fwt;

public:
  // Set up the early-recycled region array to support efficient evacuation
  void preinitialize_recycled_regions_array(size_t cset_size);

  size_t first_unpublished_fwt() {
    return _first_unpublished_fwt.load_relaxed();
  }
  size_t upper_bound_on_unpublished_fwt() {
    return _upper_bound_on_unpublished_fwt.load_relaxed();
  }
  void set_first_unpublished_fwt(size_t value) {
    _first_unpublished_fwt.store_relaxed(value);
  }
  void set_upper_bound_on_unpublished_fwt(size_t value) {
    _upper_bound_on_unpublished_fwt.store_relaxed(value);
  }
  bool compare_set_first_unpublished_fwt(size_t original, size_t modified) {
    return _first_unpublished_fwt.compare_set(original, modified, memory_order_relaxed);
  }
  bool compare_set_upper_bound_on_unpublished_fwt(size_t original, size_t modified) {
    return _upper_bound_on_unpublished_fwt.compare_set(original, modified, memory_order_relaxed);
  }
  void set_first_unclaimed_young_fwt(size_t value) {
    _first_unclaimed_young_fwt.store_relaxed(value);
  }
  size_t first_unclaimed_young_fwt() {
    return _first_unclaimed_young_fwt.load_relaxed();
  }
  void set_upper_bound_on_unclaimed_young_fwt(size_t value) {
    _upper_bound_on_unclaimed_young_fwt.store_relaxed(value);
  }
  size_t upper_bound_on_unclaimed_young_fwt() {
    return _upper_bound_on_unclaimed_young_fwt.load_relaxed();
  }
  bool compare_set_first_unclaimed_young_fwt(size_t original, size_t modified) {
    return _first_unclaimed_young_fwt.compare_set(original, modified, memory_order_relaxed);
  }
  bool compare_set_upper_bound_on_unclaimed_young_fwt(size_t original, size_t modified) {
    return _upper_bound_on_unclaimed_young_fwt.compare_set(original, modified, memory_order_relaxed);
  }
  void set_first_unclaimed_old_fwt(size_t value) {
    _first_unclaimed_old_fwt.store_relaxed(value);
  }
  size_t first_unclaimed_old_fwt() {
    return _first_unclaimed_old_fwt.load_relaxed();
  }
  void set_upper_bound_on_unclaimed_old_fwt(size_t value) {
    _upper_bound_on_unclaimed_old_fwt.store_relaxed(value);
  }
  size_t upper_bound_on_unclaimed_old_fwt() {
    return _upper_bound_on_unclaimed_old_fwt.load_relaxed();
  }
  bool compare_set_first_unclaimed_old_fwt(size_t original, size_t modified) {
    return _first_unclaimed_old_fwt.compare_set(original, modified, memory_order_relaxed);
  }
  bool compare_set_upper_bound_on_unclaimed_old_fwt(size_t original, size_t modified) {
    return _upper_bound_on_unclaimed_old_fwt.compare_set(original, modified, memory_order_relaxed);
  }
  size_t fwt_regions_prepared() {
    return _fwt_regions_prepared.load_relaxed();
  }
  void set_fwt_regions_prepared(size_t regions) {
    _fwt_regions_prepared.store_relaxed(regions);
  }
  bool compare_set_fwt_regions_prepared(size_t original, size_t modified) {
    return _fwt_regions_prepared.compare_set(original, modified, memory_order_relaxed);
  }
  size_t fwt_bytes_prepared() {
    return _fwt_bytes_prepared.load_relaxed();
  }
  void set_fwt_bytes_prepared(size_t bytes) {
    return _fwt_bytes_prepared.store_relaxed(bytes);
  }
  bool compare_set_fwt_bytes_prepared(size_t original, size_t modified) {
    return _fwt_bytes_prepared.compare_set(original, modified, memory_order_relaxed);
  }
  size_t fwt_regions_published() {
    return _fwt_regions_published.load_relaxed();
  }
  void set_fwt_regions_published(size_t new_value) {
    _fwt_regions_published.store_relaxed(new_value);
  }
  size_t add_to_fwt_regions_published(size_t new_regions) {
    return _fwt_regions_published.add_then_fetch(new_regions);
  }
  size_t fwt_bytes_published() {
    return _fwt_bytes_published.load_relaxed();
  }
  void set_fwt_bytes_published(size_t bytes) {
    _fwt_bytes_published.store_relaxed(bytes);
  }
  size_t add_to_fwt_bytes_published(size_t new_bytes) {
    return _fwt_bytes_published.add_then_fetch(new_bytes);
  }
  size_t fwt_regions_consumed_by_gc() {
    return _fwt_regions_consumed_by_gc.load_relaxed();
  }
  void set_fwt_regions_consumed_by_gc(size_t regions) {
    _fwt_regions_consumed_by_gc.store_relaxed(regions);
  }
  size_t compare_set_fwt_regions_consumed_by_gc(size_t original, size_t modified) {
    return _fwt_regions_consumed_by_gc.compare_set(original, modified, memory_order_relaxed);
  }
  void set_fwt_bytes_consumed_by_young_gc(size_t bytes) {
    return _fwt_bytes_consumed_by_young_gc.store_relaxed(bytes);
  }
  void set_fwt_bytes_consumed_by_old_gc(size_t bytes) {
    return _fwt_bytes_consumed_by_old_gc.store_relaxed(bytes);
  }
  void set_young_fwt_bytes_to_mutator(size_t bytes) {
    _young_fwt_bytes_to_mutator.store_relaxed(bytes);
  }
  size_t young_fwt_bytes_to_mutator() {
    return _young_fwt_bytes_to_mutator.load_relaxed();
  }
  void set_old_fwt_bytes_to_mutator(size_t bytes) {
    _old_fwt_bytes_to_mutator.store_relaxed(bytes);
  }
  size_t old_fwt_bytes_to_mutator() {
    return _old_fwt_bytes_to_mutator.load_relaxed();
  }
  size_t compare_set_fwt_regions_retired(size_t original, size_t modified) {
    return _fwt_regions_retired.compare_set(original, modified, memory_order_relaxed);
  }
  void set_fwt_regions_retired(size_t regions) {
    return _fwt_regions_retired.store_relaxed(regions);
  }
  size_t fwt_regions_retired() {
    return _fwt_regions_retired.load_relaxed();
  }
  void set_fwt_bytes_retired(size_t bytes) {
    _fwt_bytes_retired.store_relaxed(bytes);
  }
  size_t compare_set_fwt_bytes_retired(size_t original, size_t modified) {
    return _fwt_bytes_retired.compare_set(original, modified);
  }

  // Remove region r from its current partition (either Mutator or OldCollector), adjusting used and capacity.
  // Set affiliation to FREE. This region is early-recycled from the collection set.
  void remove_region_from_freeset_partitions(ShenandoahHeapRegion* r);

  // Publish the bootstrap carrier regions during preprocessing for evacuation.
  void publish_carrier_regions(size_t num_carrier_regions, ShenandoahCollectionSet* cset, bool concurrent);

  // Publish any regions that have been prepared but not yet published, returning true iff at least one region was newly published.
  bool publish_prepared_regions(uint worker_id, uint workers,
                                bool concurrent, bool cset_is_finished, ShenandoahCollectionSet* cset, bool is_generational);

  // Call this if I have claimed the region at original_value.  Will adjust upward.
  void adjust_first_unclaimed_young(size_t original_value, size_t upper_bound) {
    assert(get_tlab_region(original_value)->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Claimed_FWT,
           "Precondition");
    for (size_t candidate_index = original_value + 1; candidate_index < upper_bound; candidate_index++) {
      ShenandoahHeapRegion* r = get_tlab_region(candidate_index);
      if ((r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Published_FWT) && !r->is_old()) {
        // Allow compare_set to fail when shrinking range.
        _first_unclaimed_young_fwt.compare_set(original_value, candidate_index);
        return;
      }
    }
    // We found no unclaimed young regions. We allow compare_set to fail when we are shrinking range.
    _first_unclaimed_young_fwt.compare_set(original_value, upper_bound);
  }

  // Call this if I have claimed the region at original_value - 1.  Will adjust downward.
  void adjust_upper_bound_on_unclaimed_young(size_t original_value) {
#ifdef ASSERT
    assert(original_value > 0, "Can't claim region at index -1");
    ShenandoahHeapRegion* orig = get_tlab_region(original_value - 1);
    assert(orig->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Claimed_FWT, "Precondition");
#endif
    for (size_t candidate_upper_bound = original_value - 1; candidate_upper_bound >= 1; candidate_upper_bound--) {
      ShenandoahHeapRegion* r = get_tlab_region(candidate_upper_bound - 1);
      if ((r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Published_FWT) && !r->is_old()) {
        // Allow compare_set to fail when shrinking range.
        _upper_bound_on_unclaimed_young_fwt.compare_set(original_value, candidate_upper_bound);
        return;
      }
    }
    // We found no unclaimed young regions. We allow compare_set to fail when we are shrinking range.
    _upper_bound_on_unclaimed_young_fwt.compare_set(original_value, 0);
  }

  // Call this if I have claimed the region at original_value.  Will adjust upward.
  void adjust_first_unclaimed_old(size_t original_value, size_t upper_bound) {
    assert(get_tlab_region(original_value)->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Claimed_FWT,
           "Precondition");
    for (size_t candidate_index = original_value + 1; candidate_index < upper_bound; candidate_index++) {
      ShenandoahHeapRegion* r = get_tlab_region(candidate_index);
      if ((r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Published_FWT) && (r->is_old() || !r->is_affiliated())) {
        // Allow compare_set to fail when shrinking range.
        _first_unclaimed_old_fwt.compare_set(original_value, candidate_index);
        return;
      }
    }
    // We found no unclaimed old regions. We allow compare_set to fail when we are shrinking range.
    _first_unclaimed_old_fwt.compare_set(original_value, upper_bound);
  }

  // Call this if I have claimed the region at original_value - 1.  Will adjust downward.
  void adjust_upper_bound_on_unclaimed_old(size_t original_value) {
#ifdef ASSERT
    assert(original_value > 0, "Can't claim region at index -1");
    ShenandoahHeapRegion* orig = get_tlab_region(original_value - 1);
    assert(orig->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Claimed_FWT, "Precondition");
#endif
    for (size_t candidate_upper_bound = original_value - 1; candidate_upper_bound >= 1; candidate_upper_bound--) {
      ShenandoahHeapRegion* r = get_tlab_region(candidate_upper_bound - 1);
      if ((r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Published_FWT) && (r->is_old() || !r->is_affiliated())) {
        // Allow compare_set to fail when shrinking range.
        _upper_bound_on_unclaimed_old_fwt.compare_set(original_value, candidate_upper_bound);
        return;
      }
    }
    // We found no unclaimed old regions. We allow compare_set to fail when we are shrinking range.
    _upper_bound_on_unclaimed_old_fwt.compare_set(original_value, 0);
  }

  // Call this if I have taken responsibility for publishing region at original_value.  Adjust upward.
  void adjust_first_unpublished(size_t original_value, size_t upper_bound) {
#ifdef ASSERT
    ShenandoahHeapRegion* orig = get_tlab_region(original_value);
    assert(orig->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Publishing_FWT, "Precondition");
#endif
    for (size_t candidate_index = original_value + 1; candidate_index < upper_bound; candidate_index++) {
      ShenandoahHeapRegion* r = get_tlab_region(candidate_index);
      if (r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Prepared_FWT) {
        // Allow compare_set to fail when shrinking range.
        _first_unpublished_fwt.compare_set(original_value, candidate_index);
        return;
      }
    }
    // We found no unclaimed unpublished regions. We allow compare_set to fail when we are shrinking range.
    _first_unpublished_fwt.compare_set(original_value, upper_bound);
  }

  // Call this if I have taken responsibility for publishing the region at original_value - 1.  Will adjust downward.
  void adjust_upper_bound_on_unpublished(size_t original_value) {
#ifdef ASSERT
    assert(original_value > 0, "Can't claim region at index -1");
    ShenandoahHeapRegion* orig = get_tlab_region(original_value - 1);
    assert(orig->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Publishing_FWT, "Precondition");
#endif
    for (size_t candidate_upper_bound = original_value - 1; candidate_upper_bound >= 1; candidate_upper_bound--) {
      ShenandoahHeapRegion* r = get_tlab_region(candidate_upper_bound - 1);
      if (r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Prepared_FWT) {
        // Allow compare_set to fail when shrinking range.
        _upper_bound_on_unpublished_fwt.compare_set(original_value, candidate_upper_bound);
        return;
      }
    }
    // We found no unclaimed unpublished regions. We allow compare_set to fail when we are shrinking range.
    _upper_bound_on_unpublished_fwt.compare_set(original_value, 0);
  }

  ShenandoahHeapRegion* gc_worker_claim_empty_early_recycle_region() {
    // for consolidated forward table.
    size_t start_index = _first_unclaimed_young_fwt.load_relaxed();
    size_t upper_bound = _upper_bound_on_unclaimed_young_fwt.load_relaxed();
    for (size_t i = start_index; i < upper_bound; i++) {
      ShenandoahHeapRegion* r = get_tlab_region(i);
      if (r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Published_FWT) {
        if (!r->is_affiliated()) {
          if (r->compare_set_early_recycle_status(ShenandoahEarlyRecycleStatus::Published_FWT,
                                                  ShenandoahEarlyRecycleStatus::Claimed_FWT)) {
            if (r->is_affiliated()) {
              // Very unlikely race. Another thread has claimed, allocated, and unclaimed the region while
              // we were placing our own claim. Unclaim the region and keep searching.
              r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Published_FWT);
            } else {
              assert(r->top() == r->bottom(), "Should be affiliated");
              if (i == start_index) {
                adjust_first_unclaimed_young(i, num_tlab_regions());
              }
              if (i + 1 == upper_bound) {
                adjust_upper_bound_on_unclaimed_young(i + 1);
              }
              if (i == _first_unclaimed_old_fwt.load_relaxed()) {
                adjust_first_unclaimed_old(i, num_tlab_regions());
              }
              if (i + 1 == _upper_bound_on_unclaimed_old_fwt.load_relaxed()) {
                adjust_upper_bound_on_unclaimed_old(i + 1);
              }
              return r;
            }
          } // else, we failed to claim the region
        } // else, this region is not empty (affiliated), so keep searching
      } // else, this region is not Published (maybe already claimed, maybe not yet Prepared, maybe Publishing)
    } // end of for loop
    return nullptr;
  }

  ShenandoahHeapRegion* gc_worker_claim_early_recycle_survivor_region(size_t& early_recycle_index) {
    size_t start_index = _first_unclaimed_young_fwt.load_relaxed();
    size_t upper_bound = _upper_bound_on_unclaimed_young_fwt.load_relaxed();
    for (size_t i = start_index; i < upper_bound; i++) {
      ShenandoahHeapRegion* r = get_tlab_region(i);
      if (r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Published_FWT) {
        if (!r->is_old()) {
          if (r->compare_set_early_recycle_status(ShenandoahEarlyRecycleStatus::Published_FWT,
                                                  ShenandoahEarlyRecycleStatus::Claimed_FWT)) {
            if (r->is_old()) {
              // Very unlikely race. Another thread has claimed, allocated, and unclaimed the region while
              // we were placing our own claim. Unclaim the region and keep searching.
              r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Published_FWT);
            } else {
              if (i == start_index) {
                adjust_first_unclaimed_young(i, num_tlab_regions());
              }
              if (i + 1 == upper_bound) {
                adjust_upper_bound_on_unclaimed_young(i + 1);
              }
              if (!r->is_affiliated()) {
                if (i == _first_unclaimed_old_fwt.load_relaxed()) {
                  adjust_first_unclaimed_old(i, num_tlab_regions());
                }
                if (i + 1 == _upper_bound_on_unclaimed_old_fwt.load_relaxed()) {
                  adjust_upper_bound_on_unclaimed_old(i + 1);
                }
              }
              early_recycle_index = i;
              return r;
            }
          } // else, we failed to claim the region
        } // else, this region is old so we can't use it as a young region.
      } // else, this region is not Published (maybe already claimed, maybe not yet Prepared, maybe Publishing)
    } // end of for loop
    return nullptr;
  }

  // The returned region is either already affiliated with old, or it does not yet have allocations, so it can
  // be affiliated with old.
  ShenandoahHeapRegion* gc_worker_claim_early_recycle_old_region(size_t& early_recycle_index) {
    size_t start_index = _first_unclaimed_old_fwt.load_relaxed();
    size_t upper_bound = _upper_bound_on_unclaimed_old_fwt.load_relaxed();
    for (size_t i = start_index; i < upper_bound; i++) {
      ShenandoahHeapRegion* r = get_tlab_region(i);
      if (r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Published_FWT) {
        if (!r->is_young()) {
          if (r->compare_set_early_recycle_status(ShenandoahEarlyRecycleStatus::Published_FWT,
                                                  ShenandoahEarlyRecycleStatus::Claimed_FWT)) {
            if (r->is_young()) {
              // Very unlikely race. Another thread has claimed, allocated, and unclaimed the region while
              // we were placing our own claim. Upnclaim the region and keep searching.
              r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Published_FWT);
            } else {
              if (i == start_index) {
                adjust_first_unclaimed_old(i, num_tlab_regions());
              }
              if (i + 1 == upper_bound) {
                adjust_upper_bound_on_unclaimed_old(i + 1);
              }
              if (!r->is_affiliated()) {
                if (i == _first_unclaimed_young_fwt.load_relaxed()) {
                  adjust_first_unclaimed_young(i, num_tlab_regions());
                }
                if (upper_bound == _upper_bound_on_unclaimed_young_fwt.load_relaxed()) {
                  adjust_upper_bound_on_unclaimed_young(i + 1);
                }
              }
              early_recycle_index = i;
              return r;
            }
          } // else, we failed to claim the region
        } // else, this region is young and cannot be affiliated with old
      } // else, this region is not Published (maybe already claimed, maybe not yet Prepared, maybe Publishing)
    } // end of for loop
    return nullptr;
  }

  inline static uint32_t live_words_in_gc_worker_candidate_region(ShenandoahHeapRegion* r, ShenandoahMarkingContext* ctx);

  void gc_worker_unclaim_early_recycle_region(ShenandoahHeapRegion* r, size_t early_recycle_index) {
    // The worker had a claim on this region, but no longer needs it, and it has at least PLAB::min_size() allocatable memory
    assert(r->top() + PLAB::min_size() <= r->alloc_end<true>(), "Precondition");
    assert(r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Claimed_FWT, "Precondition");
    // Since this thread has claim on the region, only this thread can change its status.
    r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Published_FWT);
    if (r->is_old()) {
      size_t first_index, upper_bound;
      do {
        first_index = _first_unclaimed_old_fwt.load_relaxed();
        if (first_index <= early_recycle_index) {
          break;
        }
        // We are expanding range of unclaimed.  Require successful compare_set.
      } while (!_first_unclaimed_old_fwt.compare_set(first_index, early_recycle_index));
      do {
        upper_bound = _upper_bound_on_unclaimed_old_fwt.load_relaxed();
        if (upper_bound >= early_recycle_index + 1) {
          break;
        }
        // We are expanding range of unclaimed.  Require successful compare_set.
      } while (!_upper_bound_on_unclaimed_old_fwt.compare_set(upper_bound, early_recycle_index + 1));
    } else {
      size_t first_index, upper_bound;;
      do {
        first_index = _first_unclaimed_young_fwt.load_relaxed();
        if (first_index <= early_recycle_index) {
          break;
        }
        // We are expanding range of unclaimed.  Require successful compare_set.
      } while (!_first_unclaimed_young_fwt.compare_set(first_index, early_recycle_index));
      do {
        upper_bound = _upper_bound_on_unclaimed_young_fwt.load_relaxed();
        if (upper_bound >= early_recycle_index + 1) {
          break;
        }
        // We are expanding range of unclaimed.  Require successful compare_set.
      } while (!_upper_bound_on_unclaimed_young_fwt.compare_set(upper_bound, early_recycle_index + 1));
    }
  }

  // A GC worker may retire a region because the region is fully expended (available is less than PLAB::min_size()).
  void gc_worker_retire_early_recycle_region(ShenandoahHeapRegion* r) {
    assert(r->get_early_recycle_status() == ShenandoahEarlyRecycleStatus::Claimed_FWT, "Precondition");
    r->set_early_recycle_status(ShenandoahEarlyRecycleStatus::Retired_FWT);
    // We leave the region in place with retired status. At end of evacuation, this will be moved to the retired partition.
  }

  void fwt_handshakes(uint32_t& started, uint32_t& finished) {
    uint64_t handshake_data = _fwt_handshakes_started_and_finished.load_relaxed();
    started = (uint32_t) (handshake_data >> 32);
    finished = (uint32_t) (handshake_data & 0xffffffff);
  }
  // Given that handshake data recently held started and finished, update to started+1 and finished if it hasn't changed
  bool fwt_start_handshake(uint32_t started, uint32_t finished) {
    assert(started == finished, "Do not request lock unless started: %u equals finished: %u", started, finished);
    uint64_t original = (((uint64_t) started) << 32) | finished;
    uint64_t modified = (((uint64_t) (started + 1)) << 32) | finished;
    return _fwt_handshakes_started_and_finished.compare_set(original, modified, memory_order_relaxed);
  }
  // Given that handshake data recently held started and finished, update to started and finished+1 if it hasn't changed
  bool fwt_finish_handshake(uint32_t started, uint32_t finished) {
    uint64_t original = (((uint64_t) started) << 32) | finished;
    uint64_t modified = (((uint64_t) started) << 32) | (finished + 1);
    bool result =  _fwt_handshakes_started_and_finished.compare_set(original, modified, memory_order_relaxed);
#define KELVIN_DEBUG
#ifdef KELVIN_DEBUG
    if (!result) {
      log_info(gc)("fwt_finish_handshake() failed, expecting " UINT64_FORMAT_X
                   ", modified: " UINT64_FORMAT_X " but current value: " UINT64_FORMAT_X,
                   original, modified, _fwt_handshakes_started_and_finished.load_relaxed());
    }
#endif
    return result;
  }

  // Transfer regions from the collector to mutator, up to max_bytes.  This normally happens when we've been able to replace
  // reserve regions with early recycled regions during evacuation.
  size_t endow_mutator_from_either_collector(ShenandoahFreeSetPartitionId which_collector, size_t max_bytes);

  // Transfer regions from the collector to mutator, up to max_bytes.  This normally happens when we've been able to replace
  // reserve regions with early recycled regions during evacuation.
  size_t endow_mutator_from_collector(size_t max_bytes);

  // Transfer regions from the old collector to mutator, up to max_bytes.  This normally happens when we've been able to replace
  // reserve regions with early recycled regions during evacuation.
  size_t endow_mutator_from_old_collector(size_t max_bytes);

private:

  // All collection-set regions that are not early-recycled-with-fwt are eligible for early recycling without fwt.
  void initialize_recycled_region_arrays(size_t collection_set_regions, size_t early_recycled_fwt_regions);

  void insert_tlab_region(ShenandoahHeapRegion* r, size_t max_tlab_size);
  void insert_shared_alloc_region(ShenandoahHeapRegion* r);
  void insert_retired_region(ShenandoahHeapRegion* r);

  void insert_no_table_region(ShenandoahHeapRegion* r, size_t available_in_gap_cache);
  void remove_no_table_region(size_t index);

  void insert_no_table_retired_region(ShenandoahHeapRegion* r);

  void increase_early_recycled_tlab_regions_used(size_t delta_bytes) {
    _early_recycled_tlab_used += delta_bytes;
  }

  void increase_early_recycled_shared_alloc_regions_used(size_t delta_bytes) {
#define KELVIN_DEBUG_USED
#ifdef KELVIN_DEBUG_USED
    log_info(gc)("Someone called increase_early_recycled_shared_alloc_regions_used(%zu), yielding %zu",
                 delta_bytes,  _early_recycled_shared_alloc_used + delta_bytes);
#endif
    _early_recycled_shared_alloc_used += delta_bytes;
  }

  void increase_early_recycled_no_fwt_regions_used(size_t delta_bytes) {
#define KELVIN_DEBUG_USED
#ifdef KELVIN_DEBUG_USED
    log_info(gc)("Someone called increase_early_recycled_no_fwt_regions_used(%zu), yielding %zu",
                 delta_bytes,  _early_recycled_no_table_used + delta_bytes);
#endif
    _early_recycled_no_table_used += delta_bytes;
  }

  // How large of a tlab can we allocate in the region at specified index position?
  // Any call to insert or remove a shared-alloc retion may renumber the shared-alloc regions.
  size_t get_tlab_allocatable_size(size_t index);

  // How much memory is currently available in this region for the purposes of shared allocations (minus any padding that
  // might be required to avoid allocating at a forwarded address).
  // Any call to insert or remove a shared-alloc retion may renumber the shared-alloc regions.
  size_t get_shared_allocatable_size(size_t index);

  // The heap is represented by an array. For a node at position index within the heap, the left child of the node
  // is at 2 * index + 1 and the right child is at 2 * index + 2.
  //
  // The heap invariant: each entry's is no smaller than the value held by either of the entries held by subtrees.
  //
  // Precondition: All nodes from position 0 .. heap_size - 1 satisfy the property that their value is no smaller than
  // either of their two child nodes except that the parent at position index may be smaller than one or both of its
  // child values.
  //
  // Restore the heap invariant by swapping this node with one of its child nodes.

  // base_region points to the heap element 0
  // base_data points to data element 0
  // parity determines whether element 0 has largest value (parity true), or smallest data value (partity false).
  // is_backward is true iff the array entries are counted in the negative direction from the base pointers.
  // Note: no-tlab regions prioritize for lowest mark-word density (partity false).
  //       shared-alloc regions prioritize for largest available memory
  template <bool parity, bool is_backward>
  void heapify_downward(ShenandoahHeapRegion** base_region, size_t* base_data, size_t index, size_t count);

  template <bool parity, bool is_backward>
  void verify_heap(ShenandoahHeapRegion** base_region, size_t* base_data, size_t count);

  // Overwrite tlab region data in preparation for heapify_upward or downward or for removeal from tlab regions.
  // Return the original value of this region data.
  size_t overwrite_tlab_region_data(size_t idx, size_t max_tlab_size);

  // Overwrite tlab region data in preparation for heapify_downward or for removal from shared-alloc regions
  void overwrite_shared_alloc_region_data(size_t idx, size_t available);

  // The heap is represented by an array. For a node at position index within the heap, the left child of the node
  // is at 2 * index + 1 and the right child is at 2 * index + 2.
  //
  // The heap invariant: each entry's is no smaller than the value held by either of the entries held by subtrees.
  // Precondition: All nodes from position 0 .. heap_size - 1 satisfy the property that their value is no smaller than
  // either of their two child nodes except that the child at position index may be larger than its parent.
  //
  // Restore the heap invariant by swapping this node with its parent and/or its sibling nodes.

  // base_region points to the heap element 0
  // base_data points to data element 0
  // parity determines whether element 0 has largest data value (parity true), or smallest data value (partity false).
  // is_backward is true iff the array entries are counted in the negative direction from the base pointers.
  // Note: no-tlab regions prioritize for lowest mark-word density (partity false).
  //       shared-alloc regions prioritize for largest available memory
  template <bool parity, bool is_backward>
  void heapify_upward(ShenandoahHeapRegion** base_region, size_t* base_data, size_t index, size_t count);

  void remove_tlab_region(size_t index);

  void remove_shared_alloc_region(size_t index);

  // We need no API to remove retired regions. We'll re-initialize recycled regions during next GC cycle.

  // Make room for expansion of tlab regions
  void shift_retired_regions_to_higher_address();

  // Make room for expansion of shared-allocation regions
  void shift_retired_regions_to_lower_address();

  size_t fwt_tlab_available_size(ShenandoahHeapRegion* r);

  // Find the first clean run of at least 'floor' words starting at max('from', top()), record it in
  // r's gap cursor, and return its size in words; park at alloc_end and return 0 if none remain.
  size_t scan_reuse_gap(ShenandoahHeapRegion* r, HeapWord* from, size_t floor);

  size_t reuse_gap_cached(ShenandoahHeapRegion* r, size_t min_size);

  // Find and return the region's current usable reuse gap size in words.
  // If not zero, the gap cursor points at the gap.
  size_t prepare_reuse_gap(ShenandoahHeapRegion* r, size_t min_size);

  void commit_reuse_alloc(ShenandoahHeapRegion* r, HeapWord* gap_start, size_t gap_words, size_t alloc_words);

  // Place an early-recycled region into the right priority heap after an allocation shrank it.
  void reclassify_shared_alloc_region(ShenandoahHeapRegion* r, size_t idx);
  void reclassify_tlab_region(ShenandoahHeapRegion* r, size_t idx, size_t original_tlab_size, size_t new_tlab_size);
  NOINLINE HeapWord* try_allocate_TLAB_in_early_recycled(ShenandoahHeapRegion* r, ShenandoahAllocRequest& req, size_t& size);
  NOINLINE HeapWord* try_allocate_shared_in_early_recycled(ShenandoahHeapRegion* r, size_t size,
                                                           bool& should_retire, bool is_tlab_region = false);

  // If only affiliation changes are promote-in-place and generation sizes have not changed,
  //    we have AffiliatedChangesAreGlobalNeutral
  // If only affiliation changes are non-empty regions moved from Mutator to Collector and young size has not changed,
  //    we have AffiliatedChangesAreYoungNeutral
  // If only unaffiliated changes are empty regions from Mutator to/from Collector, we have UnaffiliatedChangesAreYoungNeutral
  template<bool MutatorEmptiesChanged, bool CollectorEmptiesChanged, bool OldCollectorEmptiesChanged,
           bool MutatorSizeChanged, bool CollectorSizeChanged, bool OldCollectorSizeChanged,
           bool AffiliatedChangesAreYoungNeutral, bool AffiliatedChangesAreGlobalNeutral,
           bool UnaffiliatedChangesAreYoungNeutral>
  inline void recompute_total_affiliated() {
    shenandoah_assert_heaplocked();
    size_t region_size_bytes = ShenandoahHeapRegion::region_size_bytes();
    if (!UnaffiliatedChangesAreYoungNeutral && (MutatorEmptiesChanged || CollectorEmptiesChanged)) {
      _young_unaffiliated_regions = (_partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::Mutator) +
                                     _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::Collector));
    }
    if (!AffiliatedChangesAreYoungNeutral &&
        (MutatorSizeChanged || CollectorSizeChanged || MutatorEmptiesChanged || CollectorEmptiesChanged)) {
      size_t mutator_capacity = _partitions.get_capacity(ShenandoahFreeSetPartitionId::Mutator);
      size_t collector_capacity = _partitions.get_capacity(ShenandoahFreeSetPartitionId::Collector);
      _young_affiliated_regions = (mutator_capacity + collector_capacity) / region_size_bytes - _young_unaffiliated_regions;
    }
    if (OldCollectorSizeChanged || OldCollectorEmptiesChanged) {
      _old_affiliated_regions = (_partitions.get_capacity(ShenandoahFreeSetPartitionId::OldCollector) / region_size_bytes -
                                 _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector));
    }
    if (!AffiliatedChangesAreGlobalNeutral &&
        (MutatorEmptiesChanged || CollectorEmptiesChanged || OldCollectorEmptiesChanged)) {
      _global_unaffiliated_regions =
        _young_unaffiliated_regions + _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector);
    }
    if (!AffiliatedChangesAreGlobalNeutral &&
        (MutatorSizeChanged || CollectorSizeChanged || MutatorEmptiesChanged || CollectorEmptiesChanged ||
         OldCollectorSizeChanged || OldCollectorEmptiesChanged)) {
      _global_affiliated_regions = _young_affiliated_regions + _old_affiliated_regions;
    }
#ifdef ASSERT
    if (ShenandoahHeap::heap()->mode()->is_generational()) {
      assert(_young_affiliated_regions * ShenandoahHeapRegion::region_size_bytes() >= _total_young_used,
             "sanity: _young_affiliated_regions: %zu vs. _total_young_used: %zu",
             _young_affiliated_regions, _total_young_used);
      assert(_old_affiliated_regions * ShenandoahHeapRegion::region_size_bytes() >= _total_old_used,
             "sanity: _old_affiliated_regions: %zu vs. _total_old_used: %zu",
             _old_affiliated_regions, _total_old_used);
    }
    assert(_global_affiliated_regions * ShenandoahHeapRegion::region_size_bytes() >= _total_global_used,
           "sanity: _global_affiliated_regions: %zu vs. _total_global_used: %zu",
           _global_affiliated_regions, _total_global_used);
#endif
  }

  bool transfer_one_region_from_mutator_to_old_collector(size_t idx, size_t alloc_capacity);

  // Change region r from the Mutator partition to the GC's Collector or OldCollector partition.  This requires that the
  // region is entirely empty.
  //
  // Typical usage: During evacuation, the GC may find it needs more memory than had been reserved at the start of evacuation to
  // hold evacuated objects.  If this occurs and memory is still available in the Mutator's free set, we will flip a region from
  // the Mutator free set into the Collector or OldCollector free set. The conditions to move this region are checked by
  // the caller, so the given region is always moved.
  void flip_to_gc(ShenandoahHeapRegion* r);

  // Return true if and only if the given region is successfully flipped to the old partition
  bool flip_to_old_gc(ShenandoahHeapRegion* r);

  // Update allocation bias and decided whether to allocate from the left or right side of the heap.
  void update_allocation_bias();

  void clear_internal();

  // Returns true iff this region is entirely available, either because it is empty() or because it has been found to represent
  // immediate trash and we'll be able to immediately recycle it.  Note that we cannot recycle immediate trash if
  // concurrent weak root processing is in progress.
  bool can_allocate_from(ShenandoahHeapRegion *r) const;
  bool can_allocate_from(size_t idx) const;

  void transfer_empty_regions_from_to(ShenandoahFreeSetPartitionId source_partition,
                                      ShenandoahFreeSetPartitionId dest_partition,
                                      size_t num_regions);

  size_t transfer_empty_regions_from_collector_set_to_mutator_set(ShenandoahFreeSetPartitionId which_collector,
                                                                  size_t max_xfer_regions,
                                                                  size_t& bytes_transferred);
  size_t transfer_non_empty_regions_from_collector_set_to_mutator_set(ShenandoahFreeSetPartitionId which_collector,
                                                                      size_t max_xfer_regions,
                                                                      size_t& bytes_transferred);

  // Determine whether we prefer to allocate from left to right or from right to left within the OldCollector free-set.
  void establish_old_collector_alloc_bias();

  void reduce_young_reserve(size_t adjusted_young_reserve, size_t requested_young_reserve);
  void reduce_old_reserve(size_t adjusted_old_reserve, size_t requested_old_reserve);

  void log_freeset_stats(ShenandoahFreeSetPartitionId partition_id, LogStream& ls);

  // log status, assuming lock has already been acquired by the caller.
  void log_status();

#ifdef KELVIN_DEPRECATE
  // Admit a reusable CSet region's freed body into the Mutator free set; returns false if too small.
  bool recycle_cset_region_before_update(ShenandoahHeapRegion* r,
//                                         idx_t& mutator_low_idx, idx_t& mutator_high_idx,
                                         size_t& recycled_bytes, size_t& recycled_regions, size_t& young_recycled_regions);
  // Recycle one region at the start of update refs, returning true if the region is successfully recycled.
  bool recycle_before_update_refs(ShenandoahHeapRegion* r);

#endif

  // Recycle one region dudring evacuation, returning true if the region is successfully recycled.
  template <bool has_fwd_table>
  bool recycle_during_evacuation(ShenandoahHeapRegion* r);

public:
  ShenandoahFreeSet(ShenandoahHeap* heap, size_t max_regions);

  ShenandoahRebuildLock* rebuild_lock() {
    return &_rebuild_lock;
  }

  inline size_t max_regions() const { return _partitions.max(); }
  ShenandoahFreeSetPartitionId membership(size_t index) const { return _partitions.membership(index); }
  inline void shrink_interval_if_range_modifies_either_boundary(ShenandoahFreeSetPartitionId partition,
                                                                idx_t low_idx, idx_t high_idx, size_t num_regions) {
    return _partitions.shrink_interval_if_range_modifies_either_boundary(partition, low_idx, high_idx, num_regions);
  }

  // Called by ShenandoahAllocator after a successful allocation to update used/affiliated totals.
  // boundary_changed indicates if partition boundaries were modified (retire or new-region),
  // triggering a full bounds validation in debug builds.
  void notify_allocation(ShenandoahFreeSetPartitionId partition, bool in_new_region, bool boundary_changed);

  // Find a region in the given partition with at least min_size_words of allocatable capacity.
  // Handles bias direction, trash recycling, and affiliation setup for new (empty) regions.
  // Returns nullptr if no suitable region found. Sets in_new_region if the returned region was empty.
  // Caller must hold the heap lock.
  template<ShenandoahFreeSetPartitionId PARTITION>
  ShenandoahHeapRegion* find_region_for_alloc(size_t min_size_words, bool& in_new_region);

  // Steal an empty region from the Mutator partition for the given collector partition.
  // Flips the region, sets up affiliation, and returns it ready for allocation.
  // The returned region is always empty (newly available for allocation).
  // Returns nullptr if no region can be stolen. Caller must hold the heap lock.
  ShenandoahHeapRegion* steal_from_mutator(ShenandoahFreeSetPartitionId target_partition,
                                           ShenandoahAllocRequest& req);

  // Allocate contiguous regions for humongous objects. Caller must hold heap lock.
  HeapWord* allocate_contiguous(ShenandoahAllocRequest& req, bool is_humongous);

  // Partition accounting APIs for allocators.
  void increase_partition_used(ShenandoahFreeSetPartitionId partition, size_t bytes);
  void mark_region_used(ShenandoahFreeSetPartitionId partition);
  size_t retire_region(ShenandoahFreeSetPartitionId partition, size_t idx, size_t used_bytes);

  HeapWord* try_allocate_shared_from_early_recycled(ShenandoahAllocRequest& req);
  HeapWord* try_allocate_lab_from_early_recycled(ShenandoahAllocRequest& req);
  HeapWord* try_allocate_from_no_table_early_recycled(ShenandoahAllocRequest& req);

  // Public because ShenandoahRegionPartitions assertions require access.
  size_t alloc_capacity(ShenandoahHeapRegion *r) const;
  size_t alloc_capacity(size_t idx) const;

  // Return bytes used by old
  inline size_t old_used() {
    return _total_old_used;
  }

  ShenandoahFreeSetPartitionId prepare_to_promote_in_place(size_t idx, size_t bytes);
  void account_for_pip_regions(size_t mutator_regions, size_t mutator_bytes, size_t collector_regions, size_t collector_bytes);

  // This is used for unit testing.  Not for preoduction.  Invokes exit() if old cannot be resized.
  void resize_old_collector_capacity(size_t desired_regions);

  // Return bytes used by young
  inline size_t young_used() {
    return _total_young_used;
  }

  // Return bytes used by global
  inline size_t global_used() {
    return _total_global_used;
  }

  // A negative argument results in moving from old_collector to collector
  void move_unaffiliated_regions_from_collector_to_old_collector(ssize_t regions);

  inline size_t global_unaffiliated_regions() {
    return _global_unaffiliated_regions;
  }

  inline size_t young_unaffiliated_regions() {
    return _young_unaffiliated_regions;
  }

  inline size_t collector_unaffiliated_regions() {
    return _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::Collector);
  }

  inline size_t old_collector_unaffiliated_regions() {
    return _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector);
  }

  inline size_t old_unaffiliated_regions() {
    return _partitions.get_empty_region_counts(ShenandoahFreeSetPartitionId::OldCollector);
  }

  inline size_t young_affiliated_regions() {
    return _young_affiliated_regions;
  }

  inline size_t old_affiliated_regions() {
    return _old_affiliated_regions;
  }

  inline size_t global_affiliated_regions() {
    return _global_affiliated_regions;
  }

  inline size_t total_young_regions() {
    return _total_young_regions;
  }

  inline size_t total_old_regions() {
    return _partitions.get_capacity_region_count(ShenandoahFreeSetPartitionId::OldCollector);
  }

  size_t total_global_regions() {
    return _total_global_regions;
  }

  void clear();

  // Examine the existing free set representation, capturing the current state into var arguments:
  //
  // young_trashed_regions is the number of trashed regions (immediate garbage at final mark, cset regions after update refs)
  //   old_trashed_regions is the number of trashed regions
  //                       (immediate garbage at final old mark, cset regions after update refs for mixed evac)
  //   first_old_region is the index of the first region that is part of the OldCollector set
  //    last_old_region is the index of the last region that is part of the OldCollector set
  //   old_region_count is the number of regions in the OldCollector set that have memory available to be allocated
  void prepare_to_rebuild(size_t &young_trashed_regions, size_t &old_trashed_regions,
                          size_t &first_old_region, size_t &last_old_region, size_t &old_region_count);

  // At the end of final mark, but before we begin evacuating, heuristics calculate how much memory is required to
  // hold the results of evacuating to young-gen and to old-gen.  These quantities, stored in reserves for their
  // respective generations, are consulted prior to rebuilding the free set (ShenandoahFreeSet) in preparation for
  // evacuation.  When the free set is rebuilt, we make sure to reserve sufficient memory in the collector and
  // old_collector sets to hold evacuations.  Likewise, at the end of update refs, we rebuild the free set in order
  // to set aside reserves to be consumed during the next GC cycle.
  //
  // young_trashed_regions is the number of trashed regions (immediate garbage at final mark, cset regions after update refs)
  //   old_trashed_regions is the number of trashed regions
  //                       (immediate garbage at final old mark, cset regions after update refs for mixed evac)
  //    num_old_regions is the number of old-gen regions that have available memory for further allocations (excluding old cset)
  void finish_rebuild(size_t young_trashed_regions, size_t old_trashed_regions, size_t num_old_regions);

  // When a region is promoted in place, we add the region's available memory if it is greater than plab_min_size()
  // into the old collector partition by invoking this method.
  void add_promoted_in_place_region_to_old_collector(ShenandoahHeapRegion* region);

  // Move up to cset_regions number of regions from being available to the collector to being available to the mutator.
  //
  // Typical usage: At the end of evacuation, when the collector no longer needs the regions that had been reserved
  // for evacuation, invoke this to make regions available for mutator allocations.
  void move_regions_from_collector_to_mutator(size_t cset_regions);

  // Admit reusable CSet regions' freed bodies into the Mutator free set at start of update-refs.
  void recycle_collection_set();

  void finish_recycle_of_one_cset_region(ShenandoahHeapRegion* r, size_t& released_regions,
                                         size_t& released_bytes, size_t& emptied_regions,
                                         size_t& early_recycled_allocation_regions);

  // Release the reserved FWT tails of reusable CSet regions, after update-refs.
  void finish_cset_region_recycling();

  // Set internal state to denote that we are no longer allocating from early recycled regions.
  void stop_allocating_from_early_recycled_regions();

  // Reset all tallies describing early-recycle region status.
  void clear_early_recycling_totals();

  void transfer_humongous_regions_from_mutator_to_old_collector(size_t xfer_regions, size_t humongous_waste_words);

  void recycle_trash();

  // Acquire heap lock and log status, assuming heap lock is not acquired by the caller.
  void log_status_under_lock();

  // All four of the following functions may produce stale data if called without owning the global heap lock.
  // Changes to the values of these variables are performed with a lock.  A change to capacity or used "atomically"
  // adjusts available with respect to lock holders.  However, sequential calls to these three functions may produce
  // inconsistent data: available may not equal capacity - used because the intermediate states of any "atomic"
  // locked action can be seen by these unlocked functions.

  // Note that capacity is the number of regions that had available memory at most recent rebuild.  It is not the
  // entire size of the young or global generation.  (Regions within the generation that were fully utilized at time of
  // rebuild are not counted as part of capacity.)
  inline size_t capacity_holding_lock() const {
    shenandoah_assert_heaplocked();
    return _partitions.capacity_of(ShenandoahFreeSetPartitionId::Mutator);
  }
  inline size_t capacity_not_holding_lock() {
    shenandoah_assert_not_heaplocked();
    ShenandoahRebuildLocker locker(rebuild_lock());
    return _partitions.capacity_of(ShenandoahFreeSetPartitionId::Mutator);
  }
  inline size_t used_holding_lock() const {
    shenandoah_assert_heaplocked();
    return _partitions.used_by(ShenandoahFreeSetPartitionId::Mutator);
  }
  inline size_t used_not_holding_lock() {
    shenandoah_assert_not_heaplocked();
    ShenandoahRebuildLocker locker(rebuild_lock());
    return _partitions.used_by(ShenandoahFreeSetPartitionId::Mutator);
  }
  inline size_t reserved()  const { return _partitions.capacity_of(ShenandoahFreeSetPartitionId::Collector);           }
  inline size_t available() {
    shenandoah_assert_not_heaplocked();
    ShenandoahRebuildLocker locker(rebuild_lock());
    return _partitions.available_in_locked_for_rebuild(ShenandoahFreeSetPartitionId::Mutator);
  }

  // Use this version of available() if the heap lock is held.
  inline size_t available_locked() const {
    return _partitions.available_in(ShenandoahFreeSetPartitionId::Mutator);
  }

  inline size_t collector_available_locked() const {
    return _partitions.available_in(ShenandoahFreeSetPartitionId::Collector);
  }

  inline size_t old_collector_available_locked() const {
    return _partitions.available_in(ShenandoahFreeSetPartitionId::OldCollector);
  }

  inline size_t total_humongous_waste() const      { return _total_humongous_waste; }
  inline size_t humongous_waste_in_mutator() const {
    return _partitions.humongous_waste(ShenandoahFreeSetPartitionId::Mutator);
  }
  inline size_t humongous_waste_in_old() const {
    return _partitions.humongous_waste(ShenandoahFreeSetPartitionId::OldCollector);
  }

  void decrease_humongous_waste_for_regular_bypass(ShenandoahHeapRegion* r, size_t waste);

  /*
   * Internal fragmentation metric: describes how fragmented the heap regions are.
   *
   * It is derived as:
   *
   *               sum(used[i]^2, i=0..k)
   *   IF = 1 - ------------------------------
   *              C * sum(used[i], i=0..k)
   *
   * ...where k is the number of regions in computation, C is the region capacity, and
   * used[i] is the used space in the region.
   *
   * The non-linearity causes IF to be lower for the cases where the same total heap
   * used is densely packed. For example:
   *   a) Heap is completely full  => IF = 0
   *   b) Heap is half full, first 50% regions are completely full => IF = 0
   *   c) Heap is half full, each region is 50% full => IF = 1/2
   *   d) Heap is quarter full, first 50% regions are completely full => IF = 0
   *   e) Heap is quarter full, each region is 25% full => IF = 3/4
   *   f) Heap has one small object per each region => IF =~ 1
   */
  double internal_fragmentation();

  /*
   * External fragmentation metric: describes how fragmented the heap is.
   *
   * It is derived as:
   *
   *   EF = 1 - largest_contiguous_free / total_free
   *
   * For example:
   *   a) Heap is completely empty => EF = 0
   *   b) Heap is completely full => EF = 0
   *   c) Heap is first-half full => EF = 1/2
   *   d) Heap is half full, full and empty regions interleave => EF =~ 1
   */
  double external_fragmentation();

  void print_on(outputStream* out) const;

  // This function places all regions that have allocation capacity into the mutator partition, or if the region
  // is already affiliated with old, into the old collector partition, identifying regions that have no allocation
  // capacity as NotFree.  Capture the modified state of the freeset into var arguments:
  //
  // young_cset_regions is the number of regions currently in the young cset if we are starting to evacuate, or zero
  //   old_cset_regions is the number of regions currently in the old cset if we are starting a mixed evacuation, or zero
  //   first_old_region is the index of the first region that is part of the OldCollector set
  //    last_old_region is the index of the last region that is part of the OldCollector set
  //   old_region_count is the number of regions in the OldCollector set that have memory available to be allocated
  //
  // Returns allocatable memory within Mutator partition, in words.
  size_t find_regions_with_alloc_capacity(size_t &young_cset_regions, size_t &old_cset_regions,
                                          size_t &first_old_region, size_t &last_old_region, size_t &old_region_count);

  // Ensure that Collector has at least to_reserve bytes of available memory, and OldCollector has at least old_reserve
  // bytes of available memory.  On input, old_region_count holds the number of regions already present in the
  // OldCollector partition.  Upon return, old_region_count holds the updated number of regions in the OldCollector partition.
  //
  // Returns allocatable memory within Mutator partition, in words.
  size_t reserve_regions(size_t to_reserve, size_t old_reserve, size_t &old_region_count);

  // Reserve space for evacuations, with regions reserved for old evacuations placed to the right
  // of regions reserved of young evacuations.
  void compute_young_and_old_reserves(size_t young_cset_regions, size_t old_cset_regions,
                                      size_t &young_reserve_result, size_t &old_reserve_result) const;

  size_t early_recycled_tlab_used() const {
    return _early_recycled_tlab_used;
  }

  size_t early_recycled_tlab_capacity() const {
    return _early_recycled_tlab_regions_count * ShenandoahHeapRegion::region_size_bytes();
  }

  size_t early_recycled_shared_alloc_used() const {
    return _early_recycled_shared_alloc_used;
  }

  size_t early_recycled_shared_alloc_capacity() const {
    return _early_recycled_shared_alloc_regions_count * ShenandoahHeapRegion::region_size_bytes();
  }

  size_t early_recycled_retired_used() const {
    return _early_recycled_retired_used;
  }

  size_t early_recycled_retired_capacity() const {
    return _early_recycled_retired_regions_count * ShenandoahHeapRegion::region_size_bytes();
  }

  size_t early_recycled_no_table_capacity() const {
    return _early_recycled_no_table_regions_count * ShenandoahHeapRegion::region_size_bytes();
  }

  size_t early_recycled_no_table_used() const {
    return _early_recycled_no_table_used;
  }

  size_t early_recycled_no_table_retired_capacity() const {
    return _early_recycled_no_table_retired_regions_count * ShenandoahHeapRegion::region_size_bytes();
  }

  size_t early_recycled_no_table_retired_used() const {
    return _early_recycled_no_table_retired_used;
  }

  bool allocating_from_early_recycled_regions() const {
    return _allocating_from_early_recycled_regions;
  }
};

#endif // SHARE_GC_SHENANDOAH_SHENANDOAHFREESET_HPP
