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

#include "gc/shenandoah/shenandoahMapper.hpp"
#include "logging/log.hpp"
#include "nmt/memoryFileTracker.hpp"
#include "nmt/memTag.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/globals.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/debug.hpp"
#include "utilities/globalDefinitions.hpp"
#include "utilities/nativeCallStack.hpp"

#ifdef LINUX
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/memfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

size_t ShenandoahMapper::_shadow_offset = 0;
char*  ShenandoahMapper::_shadow_base = (char*) UINTPTR_MAX;

static void dm_initialize(char* real_base, size_t heap_bytes);
static void dm_commit_heap(char* addr, size_t size, const char* mesg);
static void dm_uncommit_heap(char* addr, size_t size);

size_t ShenandoahMapper::reserve_bytes(size_t heap_bytes) {
  if (!ShenandoahDoubleMap) {
    return heap_bytes;
  }
  _shadow_offset = heap_bytes;
  return _shadow_offset + heap_bytes;
}

void ShenandoahMapper::initialize(char* real_base, size_t heap_bytes) {
  if (ShenandoahDoubleMap) {
    _shadow_base = real_base + _shadow_offset;
    dm_initialize(real_base, heap_bytes);
  }
}

void ShenandoahMapper::commit_heap(char* addr, size_t size, const char* mesg) {
  // If /sys/kernel/mm/transparent_hugepage/enabled was [always] on the SUT,
  // set /sys/kernel/mm/transparent_hugepage/shmem_enabled to [always] for comparable results.
  if (ShenandoahDoubleMap) {
    dm_commit_heap(addr, size, mesg);
  } else {
    os::commit_memory_or_exit(addr, size, false, mesg);
  }
}

void ShenandoahMapper::commit_heap(char* addr, size_t size, size_t alignment_hint, const char* mesg) {
  if (ShenandoahDoubleMap) {
    dm_commit_heap(addr, size, mesg);
  } else {
    os::commit_memory_or_exit(addr, size, alignment_hint, false, mesg);
  }
}

void ShenandoahMapper::uncommit_heap(char* addr, size_t size) {
  if (ShenandoahDoubleMap) {
    dm_uncommit_heap(addr, size);
  } else {
    os::uncommit_memory(addr, size);
  }
}

#ifdef LINUX

static int   _dm_fd          = -1;
static char* _dm_real_base   = nullptr;
static char* _dm_shadow_base = nullptr;
static MemoryFileTracker::MemoryFile* _dm_nmt_file = nullptr;

static int memfd_create_fd(const char* name, unsigned flags) {
  return (int) syscall(SYS_memfd_create, name, flags);
}

static void dm_map_view(char* addr, size_t size, off_t off, const char* mesg) {
  void* res = mmap(addr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, _dm_fd, off);
  if (res == MAP_FAILED) {
    int err = errno;
    warning("ShenandoahDoubleMap: mmap(" PTR_FORMAT ", %zu) failed; error='%s' (errno=%d)",
            p2i(addr), size, os::strerror(err), err);
    vm_exit_out_of_memory(size, OOM_MMAP_ERROR, "%s", mesg);
  }
  if (UseTransparentHugePages) {
    madvise(addr, size, MADV_HUGEPAGE);
  }
}

static void dm_unmap_view(char* addr, size_t size) {
  void* res = mmap(addr, size, PROT_NONE,
                   MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (res == MAP_FAILED) {
    fatal("Failed to unmap " RANGEFMT, RANGEFMTARGS(addr, size));
  }
}

static void dm_initialize(char* real_base, size_t heap_bytes) {
  _dm_real_base   = real_base;
  _dm_shadow_base = real_base + ShenandoahMapper::shadow_offset();
  _dm_fd = memfd_create_fd("shenandoah-heap", MFD_CLOEXEC);
  if (_dm_fd < 0) {
    vm_exit_during_initialization("ShenandoahDoubleMap: memfd_create failed");
  }
  if (ftruncate(_dm_fd, (off_t) heap_bytes) != 0) {
    vm_exit_during_initialization("ShenandoahDoubleMap: ftruncate failed");
  }
  _dm_nmt_file = MemTracker::register_file("Shenandoah heap backing file");
  log_info(gc, init)("ShenandoahDoubleMap: memfd backing fd=%d real=" PTR_FORMAT " shadow=" PTR_FORMAT " size=%zu",
                     _dm_fd, p2i(_dm_real_base), p2i(_dm_shadow_base), heap_bytes);
}

static off_t dm_offset(char* addr) {
  return (off_t)((addr >= _dm_shadow_base) ? (addr - _dm_shadow_base) : (addr - _dm_real_base));
}

static void dm_commit_heap(char* addr, size_t size, const char* mesg) {
  off_t off = dm_offset(addr);
  dm_map_view(_dm_real_base + off, size, off, mesg);
  dm_map_view(_dm_shadow_base + off, size, off, mesg);
  MemTracker::allocate_memory_in(_dm_nmt_file, (size_t) off, size, CALLER_PC, mtJavaHeap);
}

static void dm_uncommit_heap(char* addr, size_t size) {
  off_t off = dm_offset(addr);
  dm_unmap_view(_dm_real_base + off, size);
  dm_unmap_view(_dm_shadow_base + off, size);
  fallocate(_dm_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, (off_t) size);
  MemTracker::free_memory_in(_dm_nmt_file, (size_t) off, size);
}

#else // LINUX

static void dm_initialize(char*, size_t)             { ShouldNotReachHere(); }
static void dm_commit_heap(char*, size_t, const char*) { ShouldNotReachHere(); }
static void dm_uncommit_heap(char*, size_t)            { ShouldNotReachHere(); }

#endif // LINUX
