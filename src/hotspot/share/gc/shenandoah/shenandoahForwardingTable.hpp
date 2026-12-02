/*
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
 */

#ifndef SHARE_GC_SHENANDOAH_SHENANDOAHFORWARDINGTABLE_HPP
#define SHARE_GC_SHENANDOAH_SHENANDOAHFORWARDINGTABLE_HPP

#include "gc/shared/fullGCForwarding.hpp"
#include "utilities/globalDefinitions.hpp"

class BitMap;
class ShenandoahHeapRegion;
class ShenandoahMarkingContext;

enum ShenandoahEarlyRecycleSubsets {
  TLAB_ALLOCATABLES,
  SHARED_ALLOCATABLES,
  NO_TBL_ALLOCATABLES,
  NUM_EARLY_RECYCLE_SUBSETS
};

class FwdTableEntry {
  static const uint64_t ENTRY_MARKER = uint64_t(1) << 63;
  HeapWord* _original;
  HeapWord* _forwardee;
public:
  // Default-constructed entries read as unused.
  FwdTableEntry() : _original(nullptr), _forwardee(nullptr) {}
  FwdTableEntry(HeapWord* region_base, HeapWord* original, HeapWord* forwardee) :
      _original((HeapWord*) (((uint64_t) original) | ENTRY_MARKER)), _forwardee(forwardee) {}

  HeapWord* original(HeapWord* region_base) const { return (HeapWord*) (((uint64_t) _original) & ~ENTRY_MARKER); }

  // OrderAccess::loadload() is only needed if we prune collisions chains concurrently during the start of update refs.
  HeapWord* forwardee_from_entry_with_barrier() const { OrderAccess::loadload(); return _forwardee; }
  HeapWord* forwardee_from_entry_without_barrier() const { return _forwardee; }

  void overwrite_forwardee(HeapWord* new_value) {
    _forwardee = new_value;
  }

  void overwrite_original(HeapWord* new_value) {
    _original = (HeapWord*) (((uint64_t) new_value) | ENTRY_MARKER);
  }

  bool is_marked(ShenandoahMarkingContext* ctx) const;
  bool is_entry() const { return ((uint64_t) _original) & ENTRY_MARKER; }
  // Used on the forwardee lookup path. At construction time the scratch BitMap is used instead.
  bool is_used() const { return _original != nullptr || _forwardee != nullptr; }
  bool is_original(HeapWord* region_base, HeapWord* original);
  void reset() { _forwardee = nullptr; _original = nullptr; };
};

// Use CompactFwdTableEntry if the region size is <= 32M and the total heap size is less than 2^(41+3) = 16 GB
class CompactFwdTableEntry {
  static const uint64_t ENTRY_MARKER = uint64_t(1) << 63;
  static const uint64_t ORIGINAL_BITS = 22; // Enough to encode 32M regions.
  static const uint64_t FORWARDEE_BITS = 63 - ORIGINAL_BITS; // Spare the uppermost bit to identify an entry

  static const int FORWARDEE_SHIFT = 0;
  static const int ORIGINAL_SHIFT = FORWARDEE_SHIFT + FORWARDEE_BITS;

  static const uint64_t ORIGINAL_MASK = right_n_bits(ORIGINAL_BITS) << ORIGINAL_SHIFT;
  static const uint64_t FORWARDEE_MASK = right_n_bits(FORWARDEE_BITS) << FORWARDEE_SHIFT;

  static HeapWord* _heap_base;
  uint64_t _encoded;

  static uint64_t encode(HeapWord* region_base, HeapWord* original, HeapWord* forwardee);

  static HeapWord* decode_original(HeapWord* region_base, uint64_t encoded);
  static HeapWord* decode_forwardee(uint64_t encoded);

public:
  // Default-constructed entries read as unused.
  CompactFwdTableEntry() : _encoded(0) {}
  CompactFwdTableEntry(HeapWord* region_base, HeapWord* original, HeapWord* forwardee) :
      _encoded(encode(region_base, original, forwardee)) {}

  static constexpr size_t max_region_size_words() {
    return size_t(1) << ORIGINAL_BITS;
  }

  static constexpr size_t max_heap_size_words() {
    // We can't encode the last word, because of the way we setup heap-base. See below.
    return (size_t(1) << FORWARDEE_BITS) - 1;
  }

  static void set_heap_base(HeapWord* heap_base) {
    // Intentionally assume heap-base is one word lower. This way we
    // can never get a valid encoding of 0. We want to use 0 as 'unused'.
    _heap_base = heap_base - 1;
  }

  HeapWord* original(HeapWord* region_base) const { return decode_original(region_base, _encoded); }
  // CompactFwdTableEntry::forwardee never uses a fence

  // No barrier required for CompactFwdTableEntry
  HeapWord* forwardee_from_entry_with_barrier() const { return decode_forwardee(_encoded); }
  HeapWord* forwardee_from_entry_without_barrier() const { return decode_forwardee(_encoded); }

  bool is_marked(ShenandoahMarkingContext* ctx) const;
  // Used on the forwardee lookup path. At construction time the scratch BitMap is used instead.
  bool is_entry() const { return _encoded & ENTRY_MARKER; }
  bool is_used() const { return _encoded != 0; }
  bool is_original(HeapWord* region_base, HeapWord* original);
  void reset() { _encoded = 0; }
};

#define CACHE_LINE_SIZE_IN_BYTES 64

// Align each subset coordinator on a different cache line
class alignas(CACHE_LINE_SIZE_IN_BYTES) ShenandoahEarlyRecycleSubsetCoordinator {
  // High-order 32 bits represent the number of requests made since last prioritization of allocation regions.
  // Low-order 32 bits represent the number of requests made since last prioritization of allocation regions have been completed.
  volatile uint64_t _requests_and_completions;
  uint32_t _size;

public:

  static const uint64_t LOCK_SUBSET_SENTINEL = 0xffffffffffffffffUL;
  static const uint32_t NO_REGION_FOUND = 0xffffffffUL;

  ShenandoahEarlyRecycleSubsetCoordinator(): 
    _requests_and_completions(0),
    _size(0) {
  }

  // Busy wait for all region locks to be individually released; then locks the entire subset.
  // the 
  void lock_entire_subset() {
    // first raise _requests to _size to prevent new mutator requests,
    // then wait for in-process requests to finish
    // Then set L

  }

  // This unlocks the entire subset lock, setting size to the value of num_regions argument.
  void reset_lock(uint32_t num_regions) {
    _size = num_regions;
  }

  // Returns the index of the locked region within its respective subset, or NO_REGION_FOUND if we cannot lock a region.
  uint32_t lock_one_region() {

    return NO_REGION_FOUND;
  }

  // Assumes we hold the lock.  
  void unlock_one_region() {

  }

};

#ifdef KELVIN_DEPRECATE
// Seems we're no longer using this.
extern ShenandoahEarlyRecycleSubsetCoordinator _early_recycle_locks[];
#endif

/*
      bool _abandoned;                   // Set abandon if unable to build fwt due to constraint violations
      bool _filled;                      // Set after the fwt table has been constructed
*/
enum class ShenandoahEarlyRecycleStatus: uint8_t {
  Planned_NO_FWT,               // We plan to maybe recycle this region without a forward table
  Prepared_NO_FWT,              // We have prepared this region for recycling without a forward table (no publication necessary)
  Claimed_NO_FWT,               // The N0-FWT region has been claimed by a GC worker or is an allocation subset
  Retired_NO_FWT,               // The NO-FWT region has been retired because available memory is < PLAB::min_size (or density?)
  Planned_FWT,                  // We plan to recycle this region early using a forward table
  Prepared_FWT,                 // The forward table has been constructed
  Publishing_FWT,               // We are starting a handshake to publish this forward table
  Published_FWT,                // The forward table has been published by handshake
  Claimed_FWT,                  // The forward table has been claimed by a GC worker or is in an allocation subset
  Retired_FWT,                  // The forward table has been retired because aailable memory is < PLAB:min_size()
  Abandoned                     // The forward has been abandoned before preparation due to some "problem" (may deprecate)
};

template <bool use_forward_table>
class alignas(CACHE_LINE_SIZE_IN_BYTES) ShenandoahEarlyRecycleInfo {

  static inline uint32_t _common_max_probes = 0;
  static inline uint32_t const _max_prime_32bit = 4294967291;

  // Depends on region size and heap size only. All forwarding tables in JVM use same encodin
  static inline bool _compact = false;

  // A Graviton-2 cache line is 64 bytes, representing 8 words.  All of the following instance fields should fit in a single
  // cache line.  The first 5 fields are accessed on the hot path through forwardee(original). If !use_forward_table, the
  // count resets each time completions equals requests.
  ShenandoahHeapRegion* const _region;
  ShenandoahMarkingContext* _ctx;

  // Two instance fields above consume 16 bytes
  // The no_fwt_info union member consumes 8 + 4*4 = 24 bytes
  // The _fwt_info union member consumes 8 + 5*4 + 2 = 30 bytes
  // The _status field below consumes 1 byte

  struct no_fwt_info {
    // No-fwt allocatable regions are sorted by mark-word density. We prefer to allocate in regions that have low mark-word
    // density as allocations are easier with fewer conflicts.  As allocations are made, mark words may be "consumed" (or
    // skipped over) by the allocations, changing the density of available memory above top.
    // Occasionally, we resift the allocatable no-fwt regions to reprioritize allocations from the no-fwt allocatable
    // regions.

    // What is the next marked word above current _region->top()?
    HeapWord* _next_marked_cursor;

    // _density_at_most_recent_sift initially holds the density computed at final mark. Its value is updated
    // each time we re-sort the no-fwt regions into allocation priority order.  _density is computed as
    // (evacuated_objects - _consumed_mark_words) / (_region->end() - _region->top())
    float _density_at_most_recent_sift;
    // _evacuated_objects is initialized at mark, based on how many total objects were marked. By the time we early recycle
    // this region, all of these objects will have been evacuaetd.
    uint32_t _evacuated_objects;
    // This is initialized to zero at final mark, is updated following each allocation to represent the number of mark word
    // spanned by the waste associated with the allocation.
    uint32_t _consumed_mark_words;
  };
  struct fwt_info {
    void* _table;
    // uint32_t _num_entries in forwarding table has max value 2^32 == 4M.  Since each entry consumes at least 8 bytes,
    // this is sufficient to consume an entire region of size 32M. This matches the Shenandoah definition of MAX_REGION_SIZE.
    // Note that G1 GC has a larger maximum region size, 512 MB. Even that can be supported with a uint32_t forward table size.
    // In that configuration, each entry in the forward table consumes 16 bytes, so the maximum forward table would by 64M,
    // representing 12.5% of the region size. Generally, we would not want to try to forward more than approximately 10% of
    // a heap region's content, especially for such large heap regions.
    uint32_t _num_entries;
    uint32_t _max_required_probes;
    uint32_t _num_expected_forwardings;
    bool _fullgc_fixup;
  };
#ifdef POSSIBLE_FUTURE
  // fwt_build is instantiated  locally during construction of fwt.  It is not stored in the heap region.
  struct fwt_build {
    fwt_info _desc;            // values to be copied into ShenandoahEarlyRecycleInfo after construction
    ShenandoahHeapRegion* _carrier;  // The carrier region holds the forward table for this region, I think
    HeapWord* _lo;
    HeapWord* _hi;
    uint32_t _num_expected;    // expected forewarded entries
    uint32_t _num_actual;      // actual number of forwarded entries
    uint32_t _num_live;        // num_live is mark-word conflicts in table
    bool _complete;            // true iff we have successfully constructed the forward table
  };
#endif
  union {
    no_fwt_info _no_fwt;
    fwt_info _fwt;
  } _u;
  Atomic<ShenandoahEarlyRecycleStatus> _status;

  static uint32_t compute_common_max_probes();

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  bool initialize();

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void set_marked_entries_used(BitMap& used);

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void clear_unused_slots(const BitMap& used);

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  static uint64_t hash(HeapWord* original, void* table);

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  inline void probe_of(void* table, uint32_t num_entries, HeapWord* original, uint32_t& index, uint32_t& stride) const;

  // Returns index of reserved location.  If a suitable index could not be found, returns _u._fwt._num_entries and sets
  // _status to Abandoned.
  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  inline uint32_t reserve_forwarding(BitMap& used, uint32_t index, uint32_t stride, uint32_t& num_actuals, Entry& replaced,
                                     uint32_t& replaced_index, uint32_t& replaced_stride, uint32_t& replaced_probes);

  // Returns index of reserved location.  If a suitable index could not be found, returns _u._fwt._num_entries and sets
  // _status to Abandoned.
  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  inline uint32_t reserve_new_forwarding(BitMap& used, uint32_t index, uint32_t stride, uint32_t probes,
                                         Entry& replaced, uint32_t& replaced_index, uint32_t& replaced_stride,
                                         uint32_t& replaced_probes);

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  inline void insert_forwarding(Entry* table, uint32_t index, const Entry& entry);

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  bool enter_forwarding(BitMap& used, HeapWord* original, HeapWord* forwardee, uint32_t& num_actual,
                        Entry& replaced, uint32_t& replaced_index, uint32_t& replaced_stride, uint32_t& replaced_probes);

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  bool reenter_forwarding(BitMap& used, HeapWord* original, HeapWord* forwardee,
                          uint32_t index, uint32_t stride, uint32_t probed_count,
                          Entry& replaced, uint32_t& replaced_index, uint32_t& replaced_stride, uint32_t& replaced_probes);

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  bool fill_forwardings(BitMap& used);

#ifdef KELVIN_NICE_TO_HAVE
  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void log_fwt_stats(const fwt_build& build) const;
#endif
  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == false>>
  void log_no_tbl_stats() const;

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void verify_forwardings() PRODUCT_RETURN;

#ifdef USE_SENTINELS
  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void write_at_originals(uintptr_t word, HeapWord* from, HeapWord* to);
#endif

public:
  ShenandoahEarlyRecycleInfo(ShenandoahHeapRegion* region) :
    _region(region),
    _ctx(ShenandoahHeap::heap()->marking_context()) {
    if (use_forward_table) {
      _u._fwt._table = nullptr;
      _u._fwt._num_entries = 0;
      _u._fwt._max_required_probes = 0;
      _u._fwt._fullgc_fixup = false;
      _status.store_relaxed(ShenandoahEarlyRecycleStatus::Planned_FWT);
    } else {
      _u._no_fwt._next_marked_cursor = nullptr;
      _u._no_fwt._density_at_most_recent_sift = 0.0;
      _u._no_fwt._evacuated_objects = 0;
      _u._no_fwt._consumed_mark_words = 0;
      _status.store_relaxed(ShenandoahEarlyRecycleStatus::Planned_NO_FWT);
    }
  }

  static const char* status_name(ShenandoahEarlyRecycleStatus value) {
    switch (value) {
      case ShenandoahEarlyRecycleStatus::Planned_NO_FWT:   return "Planned_NO_FWT";
      case ShenandoahEarlyRecycleStatus::Prepared_NO_FWT:  return "Prepared_NO_FWT";
      case ShenandoahEarlyRecycleStatus::Claimed_NO_FWT:   return "Claimed_NO_FWT";
      case ShenandoahEarlyRecycleStatus::Retired_NO_FWT:   return "Retired_NO_FWT";
      case ShenandoahEarlyRecycleStatus::Planned_FWT:      return "Planned_FWT";
      case ShenandoahEarlyRecycleStatus::Prepared_FWT:     return "Prepared_FWT";
      case ShenandoahEarlyRecycleStatus::Publishing_FWT:   return "Publishing_FWT";
      case ShenandoahEarlyRecycleStatus::Published_FWT:    return "Published_FWT";
      case ShenandoahEarlyRecycleStatus::Claimed_FWT:      return "Claimed_FWT";
      case ShenandoahEarlyRecycleStatus::Retired_FWT:      return "Retired_FWT";
      case ShenandoahEarlyRecycleStatus::Abandoned:        return "Abandoned";
      default:               return "BadStatus";
    }
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == false>>
  void set_mark_words(uint32_t num_forwarded) {
    _u._no_fwt._evacuated_objects = num_forwarded;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == false>>
  void set_density_at_most_recent_sift(float density) {
    _u._no_fwt._density_at_most_recent_sift = density;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == false>>
  float get_density_at_most_recent_sift() {
    return _u._no_fwt._density_at_most_recent_sift;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == false>>
  void set_consumed_mark_words(uint32_t consumed_mark_words) {
    _u._no_fwt._consumed_mark_words = consumed_mark_words;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == false>>
  void set_next_conflict(HeapWord* conflict) {
    _u._no_fwt._next_marked_cursor = conflict;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void overwrite_max_required_probes(uint32_t new_max_probes) {
    // Make sure all overwrites of original/forwardee pairs have been updated before we announce an improved collision depth
    OrderAccess::storestore();
    _u._fwt._max_required_probes = new_max_probes;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  uint32_t max_required_probes() {
    return _u._fwt._max_required_probes;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  uint32_t expected_forwardings() {
    return _u._fwt._num_expected_forwardings;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void set_expected_forwardings(uint32_t forwardings) {
    _u._fwt._num_expected_forwardings = forwardings;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  uint32_t num_entries() {
    return _u._fwt._num_entries;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void set_num_entries(uint32_t entries) {
    _u._fwt._num_entries = entries;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void start_fullgc() {
    _u._fwt._fullgc_fixup = true;
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  static bool use_compact() { return _compact; }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
    static size_t entry_size_words() {
    if (use_compact()) {
      return sizeof(CompactFwdTableEntry) / HeapWordSize;
    } else {
      return sizeof(FwdTableEntry) / HeapWordSize;
    }
  }

  static void initialize_globals();

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  uint32_t compute_entries(uint32_t num_forwardings, bool avoid_markword_conflicts = true);

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  bool build();

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  bool build();    

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void reset() {
    _u._fwt._table = nullptr;
    _u._fwt._num_entries = 0;
    _u._fwt._fullgc_fixup = false;
    _status.store_relaxed(ShenandoahEarlyRecycleStatus::Planned_FWT);
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  bool compare_set_status(ShenandoahEarlyRecycleStatus original, ShenandoahEarlyRecycleStatus new_status) {
    return _status.compare_set(original, new_status, memory_order_relaxed);
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void set_status(ShenandoahEarlyRecycleStatus new_status) {
    _status.store_relaxed(new_status);
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  ShenandoahEarlyRecycleStatus get_status() const {
    return _status.load_relaxed();
  }

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  HeapWord* start() const {
    return reinterpret_cast<HeapWord*>(_u._fwt._table);
  }

  ShenandoahHeapRegion* region() const { return _region; }

  size_t estimate_reusable_words(size_t num_forwardings, size_t live_words) const;

#ifdef USE_SENTINELS
  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void install_sentinels();
#endif

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  inline uint32_t prune_collision_chain(HeapWord* original, HeapWord* forwardee);

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void prune_collision_chains();

  template <bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  void prune_collision_chains();

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  HeapWord* forwardee(HeapWord* orginal) const;

  template <class Entry, bool b = use_forward_table, typename = std::enable_if_t<b == true>>
  inline uint32_t probes(Entry* table, uint32_t num_entries, HeapWord* original, uint32_t& stride) const;
};

#endif // SHARE_GC_SHENANDOAH_SHENANDOAHFORWARDINGTABLE_HPP
