// Copyright 2024 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/memory/protected_memory.h"

#include <sys/mman.h>

#if BASE_USE_MAPPED_PROTECTED_MEMORY
#include <cheri/cheric.h>

#include <algorithm>
#include <bit>

#include "base/numerics/checked_math.h"
#endif

#if BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_ANDROID) || BUILDFLAG(IS_BSD)
#include <sys/resource.h>
#endif  // BUILDFLAG(IS_LINUX)

#if BUILDFLAG(IS_MAC)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif  // BUILDFLAG(IS_MAC)

#include "base/bits.h"
#include "base/memory/page_size.h"

namespace base {

#if BASE_USE_MAPPED_PROTECTED_MEMORY
namespace internal {
namespace {

extern "C" {
extern const char __start_protected_memory_keys[];
extern const char __stop_protected_memory_keys[];
}

// Keep VM authority and writer counts on a separate page. Only the bounded
// payload capability, with VM authority removed, is handed to callers.
struct Mapping {
  const void* key;
  Mapping* next;
  void* vm_payload;
  void* payload;
  size_t length;
  size_t writers;
};

// ProtectedMemory keys have static lifetime. Keep their mappings for the
// lifetime of the process, including for CPU::GetInstanceNoAllocation().
struct Mappings {
  Lock lock;
  Mapping* head GUARDED_BY(lock) = nullptr;

  Mapping* Find(const void* key) EXCLUSIVE_LOCKS_REQUIRED(lock) {
    for (Mapping* entry = head; entry; entry = entry->next) {
      if (entry->key == key) {
        return entry;
      }
    }
    return nullptr;
  }
};

Mappings& GetMappings() {
  static NoDestructor<Mappings> mappings;
  return *mappings;
}

}  // namespace

void* AcquireProtectedMapping(const void* key,
                              size_t size,
                              size_t alignment,
                              void (*construct)(void*)) {
  CHECK_GE(reinterpret_cast<uintptr_t>(key),
           reinterpret_cast<uintptr_t>(__start_protected_memory_keys));
  CHECK_LT(reinterpret_cast<uintptr_t>(key),
           reinterpret_cast<uintptr_t>(__stop_protected_memory_keys));
  auto& mappings = GetMappings();
  AutoLock guard(mappings.lock);
  Mapping* mapping = mappings.Find(key);
  if (!mapping) {
    const size_t page = GetPageSize();
    // Align the payload for T, page protection, and CHERI compressed bounds.
    const size_t bounds_alignment =
        -__builtin_cheri_representable_alignment_mask(size);
    alignment = std::max({alignment, page, bounds_alignment});
    const size_t length =
        bits::AlignDown<size_t>(CheckAdd(size, page - 1).ValueOrDie(), page);
    const size_t total = CheckAdd(alignment, length).ValueOrDie();
    constexpr int kReadWrite = PROT_READ | PROT_WRITE;
    void* region =
        mmap(nullptr, total, kReadWrite | PROT_MAX(kReadWrite),
             MAP_PRIVATE | MAP_ANON | MAP_ALIGNED(std::countr_zero(alignment)),
             -1, 0);
    PCHECK(region != MAP_FAILED);
    void* vm_payload = UNSAFE_TODO(static_cast<char*>(region) + alignment);
    void* payload = cheri_perms_clear(cheri_bounds_set(vm_payload, size),
                                      CHERI_PERM_SW_VMEM);
    construct(payload);
    mapping = new (region)
        Mapping{key, mappings.head, vm_payload, payload, length, 1};
    mappings.head = mapping;
  } else {
    if (mapping->writers == 0) {
      PCHECK(mprotect(mapping->vm_payload, mapping->length,
                      PROT_READ | PROT_WRITE) == 0);
    }
    ++mapping->writers;
  }
  return mapping->payload;
}

void ReleaseProtectedMapping(const void* key) {
  auto& mappings = GetMappings();
  AutoLock guard(mappings.lock);
  Mapping* mapping = mappings.Find(key);
  CHECK(mapping && mapping->writers);
  if (--mapping->writers == 0) {
    PCHECK(mprotect(mapping->vm_payload, mapping->length, PROT_READ) == 0);
  }
}

const void* ReadProtectedMapping(const void* key) {
  auto& mappings = GetMappings();
  AutoLock guard(mappings.lock);
  Mapping* mapping = mappings.Find(key);
  CHECK(mapping);
  return mapping->payload;
}

}  // namespace internal
#elif BUILDFLAG(PROTECTED_MEMORY_ENABLED)
namespace {

bool SetMemory(void* start, void* end, int prot) {
  CHECK(end > start);
  const uintptr_t page_start =
      bits::AlignDown(reinterpret_cast<uintptr_t>(start), GetPageSize());
  return mprotect(reinterpret_cast<void*>(page_start),
                  reinterpret_cast<uintptr_t>(end) - page_start, prot) == 0;
}

}  // namespace

namespace internal {
#if BUILDFLAG(IS_LINUX) || BUILDFLAG(IS_ANDROID) || BUILDFLAG(IS_BSD)
void CheckMemoryReadOnly(const void* ptr) {
  const uintptr_t page_start =
      bits::AlignDown(reinterpret_cast<uintptr_t>(ptr), GetPageSize());

  // Note: We've casted away const here, which should not be meaningful since
  // if the memory is written to we will abort immediately.
  int result =
      getrlimit(RLIMIT_NPROC, reinterpret_cast<struct rlimit*>(page_start));
  CHECK(result == -1 && errno == EFAULT);
}
#elif BUILDFLAG(IS_MAC)
void CheckMemoryReadOnly(const void* ptr) {
  mach_port_t object_name;
  vm_region_basic_info_64 region_info;
  mach_vm_size_t size = 1;
  mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;

  kern_return_t kr = mach_vm_region(
      mach_task_self(), reinterpret_cast<mach_vm_address_t*>(&ptr), &size,
      VM_REGION_BASIC_INFO_64, reinterpret_cast<vm_region_info_t>(&region_info),
      &count, &object_name);
  CHECK(kr == KERN_SUCCESS && region_info.protection == VM_PROT_READ);
}
#endif
}  // namespace internal

bool AutoWritableMemoryBase::SetMemoryReadWrite(void* start, void* end) {
  return SetMemory(start, end, PROT_READ | PROT_WRITE);
}

bool AutoWritableMemoryBase::SetMemoryReadOnly(void* start, void* end) {
  return SetMemory(start, end, PROT_READ);
}
#endif  // BUILDFLAG(PROTECTED_MEMORY_ENABLED)
}  // namespace base
