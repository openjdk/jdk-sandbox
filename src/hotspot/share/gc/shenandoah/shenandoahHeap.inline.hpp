/*
 * Copyright (c) 2015, 2020, Red Hat, Inc. All rights reserved.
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

#ifndef SHARE_GC_SHENANDOAH_SHENANDOAHHEAP_INLINE_HPP
#define SHARE_GC_SHENANDOAH_SHENANDOAHHEAP_INLINE_HPP

#include "gc/shenandoah/shenandoahHeap.hpp"

#include "classfile/javaClasses.inline.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/gcCause.hpp"
#include "gc/shared/markBitMap.inline.hpp"
#include "gc/shared/suspendibleThreadSet.hpp"
#include "gc/shared/threadLocalAllocBuffer.inline.hpp"
#include "gc/shared/tlab_globals.hpp"
#include "gc/shenandoah/mode/shenandoahMode.hpp"
#include "gc/shenandoah/shenandoahAffiliation.hpp"
#include "gc/shenandoah/shenandoahAsserts.hpp"
#include "gc/shenandoah/shenandoahBarrierSet.inline.hpp"
#include "gc/shenandoah/shenandoahCollectionSet.inline.hpp"
#include "gc/shenandoah/shenandoahForwarding.inline.hpp"
#include "gc/shenandoah/shenandoahGeneration.hpp"
#include "gc/shenandoah/shenandoahHeapRegion.inline.hpp"
#include "gc/shenandoah/shenandoahHeapRegionSet.inline.hpp"
#include "gc/shenandoah/shenandoahMarkingContext.inline.hpp"
#include "gc/shenandoah/shenandoahPrefetch.inline.hpp"
#include "gc/shenandoah/shenandoahThreadLocalData.hpp"
#include "gc/shenandoah/shenandoahWorkGroup.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomic.hpp"
#include "runtime/javaThread.hpp"
#include "runtime/objectMonitor.inline.hpp"
#include "runtime/prefetch.inline.hpp"
#include "utilities/copy.hpp"
#include "utilities/globalDefinitions.hpp"

inline ShenandoahHeap* ShenandoahHeap::heap() {
  return named_heap<ShenandoahHeap>(CollectedHeap::Shenandoah);
}

inline ShenandoahHeapRegion* ShenandoahRegionIterator::next() {
  size_t new_index = _index.add_then_fetch((size_t) 1, memory_order_relaxed);
  // get_region() provides the bounds-check and returns null on OOB.
  return _heap->get_region(new_index - 1);
}

inline WorkerThreads* ShenandoahHeap::workers() const {
  return _workers;
}

inline WorkerThreads* ShenandoahHeap::safepoint_workers() {
  return _safepoint_workers;
}

inline void ShenandoahHeap::notify_gc_progress() {
  _gc_no_progress_count.store_relaxed((size_t) 0);

}
inline void ShenandoahHeap::notify_gc_no_progress() {
  _gc_no_progress_count.add_then_fetch((size_t) 1);
}

inline size_t ShenandoahHeap::get_gc_no_progress_count() const {
  return _gc_no_progress_count.load_relaxed();
}

inline size_t ShenandoahHeap::heap_region_index_containing(const void* addr) const {
  uintptr_t region_start = ((uintptr_t) addr);
  uintptr_t index = (region_start - (uintptr_t) base()) >> ShenandoahHeapRegion::region_size_bytes_shift();
  assert(index < num_regions(), "Region index is in bounds: " PTR_FORMAT, p2i(addr));
  return index;
}

inline ShenandoahHeapRegion* ShenandoahHeap::heap_region_containing(const void* addr) const {
  size_t index = heap_region_index_containing(addr);
  ShenandoahHeapRegion* const result = get_region(index);
  assert(addr >= result->bottom() && addr < result->end(), "Heap region contains the address: " PTR_FORMAT, p2i(addr));
  return result;
}

template <class T>
inline void ShenandoahHeap::non_conc_update_with_forwarded(T* p, ShenandoahCSetMap cset_map) {
  T o = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(o)) {
    oop obj = CompressedOops::decode_not_null(o);
    CSetState cset_state = cset_map.cset_state(obj);
    oop fwd;
    switch (cset_state) {
      case CSetState::NOT_IN_CSET:
        return;
      case CSetState::IN_CSET:
        fwd = ShenandoahForwarding::get_forwardee(obj);
        // Corner case: when evacuation fails, there are objects in collection set that are not really forwarded.
        // We still update them (uselessly) to simplify the common path.

        // This assert is not valid within forwarded regions.
        shenandoah_assert_marked_except(p, obj, cancelled_gc());
        break;
      case CSetState::REUSABLE_MARKWORD:
        fwd = ShenandoahForwarding::get_forwardee(obj);
        break;
      case CSetState::REUSABLE_FWDTABLE_COMPACT:
        fwd = heap_region_containing(obj)->forwardee_compact(obj);
        break;
      case CSetState::REUSABLE_FWDTABLE_WIDE:
        fwd = heap_region_containing(obj)->forwardee_wide(obj);
        break;
      default: ShouldNotReachHere();
    }
    // Unconditionally store the update: no concurrent updates expected.
    RawAccess<IS_NOT_NULL>::oop_store(p, fwd);
  }
}

template <class T>
inline void ShenandoahHeap::conc_update_with_forwarded(T* p, ShenandoahCSetMap cset_map) {
  T o = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(o)) {
    oop obj = CompressedOops::decode_not_null(o);
    CSetState cset_state = cset_map.cset_state(obj);
    if (cset_map.is_in(cset_state)) {
      // Corner case: when evacuation fails, there are objects in collection
      // set that are not really forwarded. We can still go and try CAS-update them
      // (uselessly) to simplify the common path.
      shenandoah_assert_forwarded_except(p, obj, cancelled_gc());
      oop fwd = ShenandoahBarrierSet::resolve_forwarded_not_null(obj, this, cset_state);
      shenandoah_assert_not_in_cset_except(p, fwd, cancelled_gc());

      // Sanity check: we should not be updating the cset regions themselves,
      // unless we are recovering from the evacuation failure.
      shenandoah_assert_not_in_cset_loc_except(p, !is_in(p) || cancelled_gc());

      // Either we succeed in updating the reference, or something else gets in our way.
      // We don't care if that is another concurrent GC update, or another mutator update.
      atomic_update_oop(fwd, p, o);
    }
  }
}

// Atomic updates of heap location. This is only expected to work with updating the same
// logical object with its forwardee. The reason why we need stronger-than-relaxed memory
// ordering has to do with coordination with GC barriers and mutator accesses.
//
// In essence, stronger CAS access is required to maintain the transitive chains that mutator
// accesses build by themselves. To illustrate this point, consider the following example.
//
// Suppose "o" is the object that has a field "x" and the reference to "o" is stored
// to field at "addr", which happens to be Java volatile field. Normally, the accesses to volatile
// field at "addr" would be matched with release/acquire barriers. This changes when GC moves
// the object under mutator feet.
//
// Thread 1 (Java)
//         // --- previous access starts here
//         ...
//   T1.1: store(&o.x, 1, mo_relaxed)
//   T1.2: store(&addr, o, mo_release) // volatile store
//
//         // --- new access starts here
//         // LRB: copy and install the new copy to fwdptr
//   T1.3: var copy = copy(o)
//   T1.4: cas(&fwd, t, copy, mo_release) // pointer-mediated publication
//         <access continues>
//
// Thread 2 (GC updater)
//   T2.1: var f = load(&fwd, mo_{consume|acquire}) // pointer-mediated acquisition
//   T2.2: cas(&addr, o, f, mo_release) // this method
//
// Thread 3 (Java)
//   T3.1: var o = load(&addr, mo_acquire) // volatile read
//   T3.2: if (o != null)
//   T3.3:   var r = load(&o.x, mo_relaxed)
//
// r is guaranteed to contain "1".
//
// Without GC involvement, there is synchronizes-with edge from T1.2 to T3.1,
// which guarantees this. With GC involvement, when LRB copies the object and
// another thread updates the reference to it, we need to have the transitive edge
// from T1.4 to T2.1 (that one is guaranteed by forwarding accesses), plus the edge
// from T2.2 to T3.1 (which is brought by this CAS).
//
// Note that we do not need to "acquire" in these methods, because we do not read the
// failure witnesses contents on any path, and "release" is enough.
//

inline void ShenandoahHeap::atomic_update_oop(oop update, oop* addr, oop compare) {
  assert(is_aligned(addr, HeapWordSize), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  AtomicAccess::cmpxchg(addr, compare, update, memory_order_release);
}

inline void ShenandoahHeap::atomic_update_oop(oop update, narrowOop* addr, narrowOop compare) {
  assert(is_aligned(addr, sizeof(narrowOop)), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  narrowOop u = CompressedOops::encode_not_null(update);
  AtomicAccess::cmpxchg(addr, compare, u, memory_order_release);
}

inline void ShenandoahHeap::atomic_update_oop(oop update, narrowOop* addr, oop compare) {
  assert(is_aligned(addr, sizeof(narrowOop)), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  narrowOop c = CompressedOops::encode(compare);
  narrowOop u = CompressedOops::encode_not_null(update);
  AtomicAccess::cmpxchg(addr, c, u, memory_order_release);
}

inline bool ShenandoahHeap::atomic_update_oop_check(oop update, oop* addr, oop compare) {
  assert(is_aligned(addr, HeapWordSize), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  return (oop) AtomicAccess::cmpxchg(addr, compare, update, memory_order_release) == compare;
}

inline bool ShenandoahHeap::atomic_update_oop_check(oop update, narrowOop* addr, narrowOop compare) {
  assert(is_aligned(addr, sizeof(narrowOop)), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  narrowOop u = CompressedOops::encode_not_null(update);
  return (narrowOop) AtomicAccess::cmpxchg(addr, compare, u, memory_order_release) == compare;
}

inline bool ShenandoahHeap::atomic_update_oop_check(oop update, narrowOop* addr, oop compare) {
  assert(is_aligned(addr, sizeof(narrowOop)), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  narrowOop c = CompressedOops::encode(compare);
  narrowOop u = CompressedOops::encode_not_null(update);
  return CompressedOops::decode(AtomicAccess::cmpxchg(addr, c, u, memory_order_release)) == compare;
}

// The memory ordering discussion above does not apply for methods that store nulls:
// then, there is no transitive reads in mutator (as we see nulls), and we can do
// relaxed memory ordering there.

inline void ShenandoahHeap::atomic_clear_oop(oop* addr, oop compare) {
  assert(is_aligned(addr, HeapWordSize), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  AtomicAccess::cmpxchg(addr, compare, oop(), memory_order_relaxed);
}

inline void ShenandoahHeap::atomic_clear_oop(narrowOop* addr, oop compare) {
  assert(is_aligned(addr, sizeof(narrowOop)), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  narrowOop cmp = CompressedOops::encode_not_null(compare);
  AtomicAccess::cmpxchg(addr, cmp, narrowOop(), memory_order_relaxed);
}

inline void ShenandoahHeap::atomic_clear_oop(narrowOop* addr, narrowOop compare) {
  assert(is_aligned(addr, sizeof(narrowOop)), "Address should be aligned: " PTR_FORMAT, p2i(addr));
  AtomicAccess::cmpxchg(addr, compare, narrowOop(), memory_order_relaxed);
}

inline bool ShenandoahHeap::cancelled_gc() const {
  return _cancelled_gc.get() != GCCause::_no_gc;
}

inline bool ShenandoahHeap::check_cancelled_gc_and_yield(bool sts_active) {
  if (sts_active && !cancelled_gc()) {
    if (SuspendibleThreadSet::should_yield()) {
      SuspendibleThreadSet::yield();
    }
  }
  return cancelled_gc();
}

inline GCCause::Cause ShenandoahHeap::cancelled_cause() const {
  return _cancelled_gc.get();
}

inline void ShenandoahHeap::clear_cancelled_gc() {
  _cancelled_gc.set(GCCause::_no_gc);
  reset_cancellation_time();
}

inline GCCause::Cause ShenandoahHeap::clear_cancellation(const GCCause::Cause expected) {
  const GCCause::Cause cancellation_cause = _cancelled_gc.cmpxchg(GCCause::_no_gc, expected);
  if (cancellation_cause == expected) {
    reset_cancellation_time();
  }
  return cancellation_cause;
}

inline void ShenandoahHeap::reset_cancellation_time() {
  if (_cancel_requested_time > 0) {
    log_debug(gc)("GC cancellation took %.3fs", (os::elapsedTime() - _cancel_requested_time));
    _cancel_requested_time = 0;
  }
}

inline HeapWord* ShenandoahHeap::allocate_from_gclab(Thread* thread, size_t size) {
  assert(UseTLAB, "TLABs should be enabled");

  PLAB* gclab = ShenandoahThreadLocalData::gclab(thread);
  if (gclab == nullptr) {
    assert(!thread->is_Java_thread() && !thread->is_Worker_thread(),
           "Performance: thread should have GCLAB: %s", thread->name());
    // No GCLABs in this thread, fallback to shared allocation
    return nullptr;
  }
  HeapWord* obj = gclab->allocate(size);
  if (obj != nullptr) {
    return obj;
  }
  return allocate_from_gclab_slow(thread, size);
}

void ShenandoahHeap::increase_object_age(oop obj, uint additional_age) {
  // This operates on new copy of an object. This means that the object's mark-word
  // is thread-local and therefore safe to access.
  markWord w = obj->mark();
  // It is possible that we have copied the object after another thread has
  // already successfully completed evacuation. While harmless (we would never
  // publish our copy), don't even attempt to modify the age when that
  // happens.
  if (!w.is_marked()) {
    w = w.set_age(MIN2(markWord::max_age, w.age() + additional_age));
    obj->set_mark(w);
  }
}

uint ShenandoahHeap::get_object_age(oop obj) {
  markWord w = obj->mark();
  assert(!w.is_marked(), "must not be forwarded");
  assert(w.age() <= markWord::max_age, "Impossible!");
  return w.age();
}

inline bool ShenandoahHeap::is_in_active_generation(oop obj) const {
  if (!mode()->is_generational()) {
    // everything is the same single generation
    assert(is_in_reserved(obj), "Otherwise shouldn't return true below");
    return true;
  }

  ShenandoahGeneration* const gen = active_generation();

  if (gen == nullptr) {
    // no collection is happening: only expect this to be called
    // when concurrent processing is active, but that could change
    return false;
  }

  assert(is_in_reserved(obj), "only check if is in active generation for objects (" PTR_FORMAT ") in heap", p2i(obj));
  assert(gen->is_old() || gen->is_young() || gen->is_global(),
         "Active generation must be old, young, or global");

  size_t index = heap_region_containing(obj)->index();

  // No flickering!
  assert(gen == active_generation(), "Race?");

  switch (region_affiliation(index)) {
  case ShenandoahAffiliation::FREE:
    // Free regions are in old, young, and global collections
    return true;
  case ShenandoahAffiliation::YOUNG_GENERATION:
    // Young regions are in young and global collections, not in old collections
    return !gen->is_old();
  case ShenandoahAffiliation::OLD_GENERATION:
    // Old regions are in old and global collections, not in young collections
    return !gen->is_young();
  default:
    assert(false, "Bad affiliation (%d) for region %zu", region_affiliation(index), index);
    return false;
  }
}

inline bool ShenandoahHeap::is_in_young(const void* p) const {
  return has_affiliation(p, YOUNG_GENERATION);
}

inline bool ShenandoahHeap::is_in_old(const void* p) const {
  return has_affiliation(p, OLD_GENERATION);
}

inline bool ShenandoahHeap::is_old_to_young(const void* maybe_old, oop maybe_young) const {
  if (maybe_young == nullptr) {
    return false;
  }
  if (ShenandoahHeapRegion::is_in_same_region(maybe_old, maybe_young)) {
    return false;
  }
  return has_affiliation(maybe_old, OLD_GENERATION) && has_affiliation(maybe_young, YOUNG_GENERATION);
}

inline bool ShenandoahHeap::has_affiliation(const void* p, ShenandoahAffiliation affiliation) const {
  if (!is_in_reserved(p)) {
    return false;
  }

  const size_t index = p2u(p) >> ShenandoahHeapRegion::region_size_bytes_shift();
  return AtomicAccess::load(_biased_affiliations + index) == affiliation;
}

inline bool ShenandoahHeap::has_affiliation(oop obj, ShenandoahAffiliation affiliation) const {
  assert(is_in_reserved(obj), "Expected decoded oop (" PTR_FORMAT ") to be in the heap", p2i(obj));
  const size_t index = p2u(obj) >> ShenandoahHeapRegion::region_size_bytes_shift();
  return AtomicAccess::load(_biased_affiliations + index) == affiliation;
}

inline bool ShenandoahHeap::is_in_old_during_young_collection(oop obj) const {
  return active_generation()->is_young() && is_in_old(obj);
}

inline ShenandoahAffiliation ShenandoahHeap::original_region_affiliation(const ShenandoahHeapRegion *r) const {
  return original_region_affiliation(r->index());
}

inline ShenandoahAffiliation ShenandoahHeap::region_affiliation(const ShenandoahHeapRegion *r) const {
  return region_affiliation(r->index());
}

inline void ShenandoahHeap::assert_lock_for_affiliation(ShenandoahAffiliation orig_affiliation,
                                                        ShenandoahAffiliation new_affiliation) {
  // A lock is required when changing from FREE to NON-FREE.  Though it may be possible to elide the lock when
  // transitioning from in-use to FREE, the current implementation uses a lock for this transition.  A lock is
  // not required to change from YOUNG to OLD (i.e. when promoting humongous region).
  //
  //         new_affiliation is:     FREE   YOUNG   OLD
  //  orig_affiliation is:  FREE      X       L      L
  //                       YOUNG      L       X
  //                         OLD      L       X      X
  //  X means state transition won't happen (so don't care)
  //  L means lock should be held
  //  Blank means no lock required because affiliation visibility will not be required until subsequent safepoint
  //
  // Note: during full GC, all transitions between states are possible.  During Full GC, we should be in a safepoint.

  if (orig_affiliation == ShenandoahAffiliation::FREE) {
    shenandoah_assert_heaplocked_or_safepoint();
  }
}

inline void ShenandoahHeap::set_original_affiliation(ShenandoahHeapRegion* r, ShenandoahAffiliation new_affiliation) {
  AtomicAccess::store(_orig_affiliations + r->index(), (uint8_t) new_affiliation);
}

inline void ShenandoahHeap::set_affiliation(ShenandoahHeapRegion* r, ShenandoahAffiliation new_affiliation) {
#ifdef ASSERT
  assert_lock_for_affiliation(region_affiliation(r), new_affiliation);
#endif
  AtomicAccess::store(_affiliations + r->index(), (uint8_t) new_affiliation);
}

inline ShenandoahAffiliation ShenandoahHeap::region_affiliation(size_t index) const {
  return (ShenandoahAffiliation) AtomicAccess::load(_affiliations + index);
}

inline ShenandoahAffiliation ShenandoahHeap::original_region_affiliation(size_t index) const {
  return (ShenandoahAffiliation) AtomicAccess::load(_orig_affiliations + index);
}

inline bool ShenandoahHeap::is_region_young(size_t index) const {
  return region_affiliation(index) == YOUNG_GENERATION;
}

inline bool ShenandoahHeap::is_region_old(size_t index) const {
  return region_affiliation(index) == OLD_GENERATION;
}

inline bool ShenandoahHeap::is_region_free(size_t index) const {
  return region_affiliation(index) == FREE;
}

inline bool ShenandoahHeap::requires_marking(const void* entry) const {
  oop obj = cast_to_oop(entry);
  return !_marking_context->is_marked_strong(obj);
}

inline bool ShenandoahHeap::in_collection_set(oop p) const {
  assert(collection_set() != nullptr, "Sanity");
  return _cset_map.is_in(p);
}

inline bool ShenandoahHeap::in_collection_set_loc(void* p) const {
  assert(collection_set() != nullptr, "Sanity");
  return _cset_map.is_in_loc(p);
}

inline char ShenandoahHeap::gc_state() const {
  return integer_cast<char>(_gc_state.raw_value());
}

inline bool ShenandoahHeap::is_gc_state(GCState state) const {
  // If the global gc state has been changed, but hasn't yet been propagated to all threads, then
  // the global gc state is the correct value. Once the gc state has been synchronized with all threads,
  // _gc_state_changed will be toggled to false and we need to use the thread local state.
  return _gc_state_changed ? _gc_state.is_set(state) : ShenandoahThreadLocalData::is_gc_state(state);
}

inline bool ShenandoahHeap::is_idle() const {
  return _gc_state_changed ? _gc_state.is_clear() : ShenandoahThreadLocalData::gc_state(Thread::current()) == 0;
}

inline bool ShenandoahHeap::has_forwarded_objects() const {
  return is_gc_state(HAS_FORWARDED);
}

inline bool ShenandoahHeap::is_concurrent_mark_in_progress() const {
  return is_gc_state(MARKING);
}

inline bool ShenandoahHeap::is_concurrent_young_mark_in_progress() const {
  return is_gc_state(YOUNG_MARKING);
}

inline bool ShenandoahHeap::is_concurrent_old_mark_in_progress() const {
  return is_gc_state(OLD_MARKING);
}

inline bool ShenandoahHeap::is_evacuation_in_progress() const {
  return is_gc_state(EVACUATION);
}

inline bool ShenandoahHeap::is_update_refs_in_progress() const {
  return is_gc_state(UPDATE_REFS);
}

inline bool ShenandoahHeap::is_concurrent_weak_root_in_progress() const {
  return is_gc_state(WEAK_ROOTS);
}

inline bool ShenandoahHeap::is_degenerated_gc_in_progress() const {
  return _degenerated_gc_in_progress.is_set();
}

inline bool ShenandoahHeap::is_full_gc_in_progress() const {
  return _full_gc_in_progress.is_set();
}

inline bool ShenandoahHeap::is_full_gc_move_in_progress() const {
  return _full_gc_move_in_progress.is_set();
}

inline bool ShenandoahHeap::is_stw_gc_in_progress() const {
  return is_full_gc_in_progress() || is_degenerated_gc_in_progress();
}

inline bool ShenandoahHeap::is_concurrent_strong_root_in_progress() const {
  return _concurrent_strong_root_in_progress.is_set();
}

template<class T>
inline void ShenandoahHeap::marked_object_iterate_to_end(ShenandoahHeapRegion* region, T* cl) {
  assert(!region->is_humongous_continuation(), "no humongous continuation regions here");
  HeapWord* limit_bitmap = region->end();
  ShenandoahMarkingContext* const ctx = marking_context();
  HeapWord* cb = ctx->get_next_marked_addr_ignore_tams(region->bottom(), limit_bitmap);
  while (cb < limit_bitmap) {
    assert (cb < limit_bitmap, "only objects below limit here: " PTR_FORMAT " (" PTR_FORMAT ")", p2i(cb), p2i(limit_bitmap));
    oop obj = cast_to_oop(cb);
    //assert(oopDesc::is_oop(obj), "sanity");
    assert(ctx->is_marked(obj), "object expected to be marked");

    // Compute the next object address and initiate prefetches for it,
    // while we are processing current object.
    constexpr size_t skip_bitmap_delta = 1;
    cb += skip_bitmap_delta;
    if (cb < limit_bitmap) {
      cb = ctx->get_next_marked_addr_ignore_tams(cb, limit_bitmap);
    }
    ShenandoahPrefetch::prefetch(cast_to_oop(cb));
    cl->do_object(obj);
  }
}

template<class T>
inline void ShenandoahHeap::marked_object_iterate(ShenandoahHeapRegion* region, T* cl) {
  marked_object_iterate(region, cl, region->top());
}

template<class T>
inline void ShenandoahHeap::marked_object_iterate(ShenandoahHeapRegion* region, T* cl, HeapWord* limit) {
  assert(!region->is_humongous_continuation(), "no humongous continuation regions here");
  assert(limit <= region->top(), "sanity");

  // A reusable region has fillers instead of real marked originals.
  if (collection_set()->is_reusable(region)) return;

  ShenandoahMarkingContext* const ctx = marking_context();

  HeapWord* tams = ctx->top_at_mark_start(region);
  HeapWord* limit_bitmap = MIN2(limit, tams);

  // Step 1. Scan below the TAMS based on bitmap data.
  // Try to scan the initial candidate. If the candidate is above the TAMS, it would
  // fail the subsequent "< limit_bitmap" checks, and fall through to Step 2.
  HeapWord* cb = ctx->get_next_marked_addr(region->bottom(), limit_bitmap);
  while (cb < limit_bitmap) {
    assert (cb < tams,  "only objects below TAMS here: "  PTR_FORMAT " (" PTR_FORMAT ")", p2i(cb), p2i(tams));
    assert (cb < limit, "only objects below limit here: " PTR_FORMAT " (" PTR_FORMAT ")", p2i(cb), p2i(limit));
    oop obj = cast_to_oop(cb);
    //assert(oopDesc::is_oop(obj), "sanity");
    assert(ctx->is_marked(obj), "object expected to be marked");

    // Compute the next object address and initiate prefetches for it,
    // while we are processing current object.
    constexpr size_t skip_bitmap_delta = 1;
    cb += skip_bitmap_delta;
    if (cb < limit_bitmap) {
      cb = ctx->get_next_marked_addr(cb, limit_bitmap);
    }
    ShenandoahPrefetch::prefetch(cast_to_oop(cb));

    cl->do_object(obj);
  }

  // Step 2. Accurate size-based traversal, happens past the TAMS.
  // This restarts the scan at TAMS, which makes sure we traverse all objects,
  // regardless of what happened at Step 1.
  HeapWord* cs = tams;
  while (cs < limit) {
    assert (cs >= tams, "only objects past TAMS here: "   PTR_FORMAT " (" PTR_FORMAT ")", p2i(cs), p2i(tams));
    assert (cs < limit, "only objects below limit here: " PTR_FORMAT " (" PTR_FORMAT ")", p2i(cs), p2i(limit));
    oop obj = cast_to_oop(cs);
    //assert(oopDesc::is_oop(obj), "sanity");
    assert(ctx->is_marked(obj), "object expected to be marked");

    // Compute the next object address and initiate prefetches for it,
    // while we are processing current object.
    cs += ShenandoahForwarding::size(obj);
    ShenandoahPrefetch::prefetch(cast_to_oop(cs));

    cl->do_object(obj);
  }
}

template <class T>
class ShenandoahObjectToOopClosure : public ObjectClosure {
  T* _cl;
public:
  ShenandoahObjectToOopClosure(T* cl) : _cl(cl) {}

  void do_object(oop obj) {
    obj->oop_iterate(_cl);
  }
};

template <class T>
class ShenandoahObjectToOopBoundedClosure : public ObjectClosure {
  T* _cl;
  MemRegion _bounds;
public:
  ShenandoahObjectToOopBoundedClosure(T* cl, HeapWord* bottom, HeapWord* top) :
    _cl(cl), _bounds(bottom, top) {}

  void do_object(oop obj) {
    obj->oop_iterate(_cl, _bounds);
  }
};

template<class T>
inline void ShenandoahHeap::marked_object_oop_iterate(ShenandoahHeapRegion* region, T* cl, HeapWord* top) {
  if (region->is_humongous()) {
    HeapWord* bottom = region->bottom();
    if (top > bottom) {
      region = region->humongous_start_region();
      ShenandoahObjectToOopBoundedClosure<T> objs(cl, bottom, top);
      marked_object_iterate(region, &objs);
    }
  } else {
    ShenandoahObjectToOopClosure<T> objs(cl);
    marked_object_iterate(region, &objs, top);
  }
}

inline ShenandoahHeapRegion* ShenandoahHeap::get_region(size_t region_idx) const {
  if (region_idx < _num_regions) {
    return _regions[region_idx];
  } else {
    return nullptr;
  }
}

inline ShenandoahMarkingContext* ShenandoahHeap::marking_context() const {
  return _marking_context;
}

inline HeapWord* ShenandoahConcurrentEvacuateRegionObjectClosure::prepare_to_allocate_in_old(size_t size) {
  while (true) {
    if (_old_top < _old_next_conflict) {
      if (_old_top + size < _old_alloc_end) {
        return _old_top;
      } else {
        if (_old_top + PLAB::min_size() > _old_alloc_end) {
          // Retire this region
          _claimed_for_old->set_top(_old_top);
          ShenandoahFreeSet* free_set = _heap->free_set();
#undef KELVIN_CLAIM
#ifdef KELVIN_CLAIM
          log_info(gc)("ShenConcEvacRegionObjectClosure::prepare_to_alloc_in_old() is retiring old region %zu",
                       _claimed_for_survivors->index());
#endif
          {
            ShenandoahHeapLocker locker(_heap->lock());
            _claimed_for_old->set_affiliation(OLD_GENERATION);
          }
          free_set->gc_worker_retire_early_recycle_region(_claimed_for_old);
          _claimed_for_old = free_set->gc_worker_claim_early_recycle_old_region(_claimed_for_old_index);
#ifdef KELVIN_CLAIM
          log_info(gc)("ShenConcEvacRegionObjectClosure::prepare_to_alloc_in_old() is claiming old region %zu",
                       _claimed_for_old->index());
#endif
          if (_claimed_for_old != nullptr) {
            _old_top = _claimed_for_old->top();
            _old_alloc_end = _claimed_for_old->alloc_end<true>();
            _old_next_conflict = _claimed_for_old->get_next_conflict<true>();
          } else {
            _abandon_old_early_recycle_evacs = true;
            return nullptr;
          }
        } else {
          // We don't want to retire this _claimed_for_old because it still has lots of memory, but not enough
          // to satisfy the current request.  Return nullptr to force conventional evacuation to free-set reserves.
          return nullptr;
        }
      }
    } else {
      // KELVIN TODO: I think this code is not reached.  Maybe replace with assert(false)).
      // commit_allocate() is supposed to advance top to an unmarked word.

      // old_top = _old_next_conflict
      const size_t min_fill  = ShenandoahHeap::min_fill_size();
      // Leave sufficient fill-space following the previously allocated object.
      _old_top += min_fill;
      _old_next_conflict = _context->get_next_marked_addr_ignore_tams(_old_top, _old_alloc_end);
      if (_old_next_conflict == _old_top) {
        _old_top = _context->get_next_unmarked_addr_ignore_tams(_old_top, _old_alloc_end);
        // We've already reserved sufficient fill space.  No need for additional padding here.
        _old_next_conflict = _context->get_next_marked_addr_ignore_tams(_old_top, _old_alloc_end);
      }
      // _old_alloc_end is not changed.  Retry the allocation with updated _old_next_conflit.
    }
  }
}

inline void ShenandoahConcurrentEvacuateRegionObjectClosure::commit_allocate_in_old(HeapWord* addr, size_t size) {
  if (addr == _old_top) {
    _old_top += size;
    if (_old_top > _old_next_conflict) {
      _old_next_conflict = _context->get_next_marked_addr_ignore_tams(_old_top, _old_alloc_end);
      if (_old_next_conflict == _old_top) {
        const size_t min_fill  = ShenandoahHeap::min_fill_size();
        _old_top += min_fill;
        _old_top = _context->get_next_unmarked_addr_ignore_tams(_old_top, _old_alloc_end);
        _old_next_conflict = _context->get_next_marked_addr_ignore_tams(_old_top, _old_alloc_end);
      }
    }
  }
  // Else, the object was not allocated in early-recycled memory so no commit necessary.
}

HeapWord* ShenandoahConcurrentEvacuateRegionObjectClosure::prepare_to_allocate_in_survivor(size_t size) {
  while (true) {
    if (_survivor_top < _survivor_next_conflict) {
      if (_survivor_top + size < _survivor_alloc_end) {
        return _survivor_top;
      } else {
        if (_survivor_top + PLAB::min_size() > _survivor_alloc_end) {
          // Retire this region
          _claimed_for_survivors->set_top(_survivor_top);
          ShenandoahFreeSet* free_set = _heap->free_set();
#undef KELVIN_CLAIM
#ifdef KELVIN_CLAIM
          log_info(gc)("~ShenConcEvacRegionObjectClosure::prepare_to_alloc_in_survivor() is retiring survivor region %zu",
                       _claimed_for_survivors->index());
#endif
          _claimed_for_survivors->set_top(_survivor_top);
          _claimed_for_survivors->set_next_conflict<true>(_survivor_next_conflict);
          {
            ShenandoahHeapLocker locker(_heap->lock());
            _claimed_for_survivors->set_affiliation(YOUNG_GENERATION);
          }
          free_set->gc_worker_retire_early_recycle_region(_claimed_for_survivors);
          _claimed_for_survivors = free_set->gc_worker_claim_early_recycle_survivor_region(_claimed_for_survivors_index);
          if (_claimed_for_survivors != nullptr) {
#ifdef KELVIN_CLAIM
            log_info(gc)("~ShenConcEvacRegionObjectClosure::prepare_to_alloc_in_survivor() claims survivor region %zu",
                         _claimed_for_survivors->index());
#endif
            _survivor_top = _claimed_for_survivors->top();
            _survivor_alloc_end = _claimed_for_survivors->alloc_end<true>();
            _survivor_next_conflict = _claimed_for_survivors->get_next_conflict<true>();
          } else {
            _abandon_survivor_early_recycle_evacs = true;
            return nullptr;
          }
        } else {
          // We don't want to retire this _claimed_for_survivor because it still has lots of memory, but not enough
          // to satisfy the current request.  Return nullptr to force conventional evacuation to free-set reserves.
          return nullptr;
        }
      }
    } else {
      // KELVIN TODO: code should not be reached.  Advance top/next_conflict in commit_allocate_in_survivor()

      const size_t min_fill  = ShenandoahHeap::min_fill_size();
      // Leave sufficient fill-space following the previously allocated object.
      _survivor_top += min_fill;
      _survivor_next_conflict = _context->get_next_marked_addr_ignore_tams(_survivor_top, _survivor_alloc_end);
      if (_survivor_next_conflict == _survivor_top) {
        _survivor_top = _context->get_next_unmarked_addr_ignore_tams(_survivor_top, _survivor_alloc_end);
        // We've already reserved sufficient fill space.  No need for additional padding here.
        _survivor_next_conflict = _context->get_next_marked_addr_ignore_tams(_survivor_top, _survivor_alloc_end);
      }
      // _survivor_alloc_end is not changed.  Retry the allocation with updated _survivor_next_conflict.
    }
  }
}

inline void ShenandoahConcurrentEvacuateRegionObjectClosure::commit_allocate_in_survivor(HeapWord* addr, size_t size) {
  if (addr == _survivor_top) {
    _survivor_top += size;
    if (_survivor_top > _survivor_next_conflict) {
      _survivor_next_conflict = _context->get_next_marked_addr_ignore_tams(_survivor_top, _survivor_alloc_end);
      if (_survivor_next_conflict == _survivor_top) {
        const size_t min_fill  = ShenandoahHeap::min_fill_size();
        // Leave sufficient fill-space following the previously allocated object.
        _survivor_top += min_fill;
        _survivor_top = _context->get_next_unmarked_addr_ignore_tams(_survivor_top, _survivor_alloc_end);
        // We've already reserved sufficient fill space.  No need for additional padding here.
        _survivor_next_conflict = _context->get_next_marked_addr_ignore_tams(_survivor_top, _survivor_alloc_end);
      }
    }
  }
  // Else, the object was not allocated in early-recycled memory so no commit necessary.
}

inline void ShenandoahConcurrentEvacuateRegionObjectClosure::do_object(oop p) {
  shenandoah_assert_marked(nullptr, p);
  _num_forwardings++;
  oop fwd = nullptr;
  if (!p->is_forwarded()) {
    size_t size = ShenandoahForwarding::size(p);
    bool is_old_alloc = false;
    if (_mode_is_generational) {
      if (_all_evac_to_old) {
        is_old_alloc = true;
        if (!_abandon_old_early_recycle_evacs) {
          fwd = cast_to_oop(prepare_to_allocate_in_old(size));
        }
        // else, leave fwd as nullptr; this causes us to do traditional free-set reserve evacuations
      } else {
        ShenandoahGenerationalHeap* gen_heap = (ShenandoahGenerationalHeap*) _heap;
        markWord mark = p->mark();
        if (gen_heap->age_census()->is_tenurable(_source_region_age + mark.age())) {
          is_old_alloc = true;
          if (!_abandon_old_early_recycle_evacs) {
            fwd = cast_to_oop(prepare_to_allocate_in_old(size));
          }
        } else {
          if (!_abandon_survivor_early_recycle_evacs) {
            fwd = cast_to_oop(prepare_to_allocate_in_survivor(size));
          }
        }
      }
    } else {
      if (!_abandon_survivor_early_recycle_evacs) {
        fwd = cast_to_oop(prepare_to_allocate_in_survivor(size));
      }
    }

    // TODO: we need to borrow code for ShenandoahOOMDuringEvacALot from try_evacuate_object()

    if (fwd != nullptr) {
        // Copy the object:
      Copy::aligned_disjoint_words(cast_from_oop<HeapWord*>(p), cast_from_oop<HeapWord*>(fwd), size);
      oop copy_val = fwd;

      // Relativize stack chunks before publishing the copy. After the forwarding CAS,
      // mutators can see the copy and thaw it via the fast path if flags == 0. We must
      // relativize derived pointers and set gc_mode before that happens. Skip if the
      // copy's mark word is already a forwarding pointer (another thread won the race
      // and overwrote the original's header before we copied it).
      if (!ShenandoahForwarding::is_forwarded(copy_val)) {
        ContinuationGCSupport::relativize_stack_chunk(copy_val);
      }

      // Try to install the new forwarding pointer.
      oop winner = ShenandoahForwarding::try_update_forwardee(p, copy_val);
      if (winner == copy_val) {
        // Successfully evacuated. Our copy is now the public one!
        shenandoah_assert_correct(nullptr, copy_val);
        if (ShenandoahEvacTracking) {
          // This is a DIAGNOSTIC feature that is normally disabled. Take a performance hit if this is enabled.
          const ShenandoahHeapRegion* source_region = _heap->heap_region_containing(cast_from_oop<HeapWord*>(p));
          const ShenandoahAffiliation region_affiliation = source_region->affiliation();
          const ShenandoahAffiliation target_gen = (is_old_alloc)? OLD_GENERATION: YOUNG_GENERATION;
          _heap->evac_tracker()->end_evacuation(_thread, size * HeapWordSize, region_affiliation, target_gen);
        }
        // Advance top
        if (is_old_alloc) {
          commit_allocate_in_old(cast_from_oop<HeapWord*>(copy_val), size);
        } else {
          commit_allocate_in_survivor(cast_from_oop<HeapWord*>(copy_val), size);
        }
      }
      // Else, someone else's copy is the winner.  Abandon our copy and do not advance top.
    } else {
      // We failed to find early-recycled memory for copy so try conventional evacuation to free-set reserves.
      _heap->evacuate_object(p, _thread);
    }
  }

  if (ShenandoahCSetAllocationForwardingTable) {
    // Mark objects beyond TAMS here, so that we can find their headers quickly when we're building the forwarding table.
    bool upgraded = false;
    if (cast_from_oop<HeapWord*>(p) >= _tams) {
      _context->mark_strong_ignore_tams(p, upgraded);
      assert(!upgraded, "should be first mark");
    }
    assert(_context->is_marked(p), "must be marked");
  }
}

#endif // SHARE_GC_SHENANDOAH_SHENANDOAHHEAP_INLINE_HPP
