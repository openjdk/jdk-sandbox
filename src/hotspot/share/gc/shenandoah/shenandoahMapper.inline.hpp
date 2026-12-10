/*
 * Copyright (c) 2026, BELLSOFT. All rights reserved.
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

#ifndef SHARE_GC_SHENANDOAH_SHENANDOAHMAPPER_INLINE_HPP
#define SHARE_GC_SHENANDOAH_SHENANDOAHMAPPER_INLINE_HPP

#include "gc/shenandoah/shenandoahMapper.hpp"

inline HeapWord* ShenandoahMapper::view_base(const void* canonical_base, size_t range_offset) {
  return (HeapWord*) ((uintptr_t) canonical_base + range_offset);
}

inline HeapWord* ShenandoahMapper::flip(HeapWord* addr, size_t cur_range_offset) {
  const size_t shadow_words = _shadow_offset / HeapWordSize;
  return (cur_range_offset == 0) ? addr + shadow_words : addr - shadow_words;
}

#ifdef ASSERT
inline HeapWord* ShenandoahMapper::canonicalize(const void* addr) {
  return ((uintptr_t) addr >= (uintptr_t) _shadow_base)
             ? (HeapWord*) ((uintptr_t) addr - _shadow_offset)
             : (HeapWord*) addr;
}

inline bool ShenandoahMapper::in_build_color(const void* addr, const void* region_base, size_t region_size_bytes) {
  return (((uintptr_t) addr - (uintptr_t) region_base)) < region_size_bytes;
}
#endif

#endif // SHARE_GC_SHENANDOAH_SHENANDOAHMAPPER_INLINE_HPP
