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

#ifndef SHARE_GC_SHENANDOAH_SHENANDOAHMAPPER_HPP
#define SHARE_GC_SHENANDOAH_SHENANDOAHMAPPER_HPP

#include "memory/allStatic.hpp"
#include "utilities/globalDefinitions.hpp"

class ShenandoahMapper : public AllStatic {
 private:
  static size_t _shadow_offset;
  static char*  _shadow_base;

 public:
  static size_t reserve_bytes(size_t heap_bytes);
  static void   initialize(char* real_base, size_t heap_bytes);

  static void   commit_heap(char* addr, size_t size, const char* mesg);
  static void   commit_heap(char* addr, size_t size, size_t alignment_hint, const char* mesg);
  static void   uncommit_heap(char* addr, size_t size);

  static size_t shadow_offset() { return _shadow_offset; }
  static constexpr size_t real_offset() { return 0; }
  static HeapWord* to_shadow(HeapWord* real_addr) { return real_addr + (_shadow_offset / HeapWordSize); }
  static inline HeapWord* view_base(const void* canonical_base, size_t range_offset);

  // Current color info lets flip both top and bottom.
  static inline HeapWord* flip(HeapWord* addr, size_t cur_range_offset);

#ifdef ASSERT
  // For inclusive addreses the range offset can be calculated.
  static inline HeapWord* canonicalize(const void* addr);
  static inline bool      in_build_color(const void* addr, const void* region_base, size_t region_size_bytes);
#endif
};

#endif // SHARE_GC_SHENANDOAH_SHENANDOAHMAPPER_HPP
