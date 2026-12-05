// Copyright 2024 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "base/memory/protected_memory.h"

#include <stddef.h>
#include <stdint.h>

#include <climits>
#include <type_traits>

#include "base/containers/span.h"
#include "base/memory/protected_memory_buildflags.h"
#include "base/synchronization/lock.h"
#include "base/test/gtest_util.h"
#include "build/build_config.h"
#include "testing/gtest/include/gtest/gtest.h"

#if BASE_USE_MAPPED_PROTECTED_MEMORY
#include <cheri/cheric.h>
#endif

namespace base {
namespace {

struct Data {
  Data() = default;
  constexpr Data(int16_t f, int32_t b) : foo(f), bar(b) {}
  int16_t foo = 0;
  int32_t bar = -1;
};

struct DataWithNonTrivialConstructor {
  explicit DataWithNonTrivialConstructor(int f) : foo(f) {}
  int foo;
};

static_assert(
    !std::is_trivially_constructible_v<DataWithNonTrivialConstructor>);

#if BUILDFLAG(PROTECTED_MEMORY_ENABLED)
void VerifyByteSequenceIsNotWriteable(
    const base::span<unsigned char> byte_pattern,
    const size_t bit_increment) {
  const size_t number_of_bits = byte_pattern.size() * CHAR_BIT;
  const auto check_bit_not_writeable = [=](const size_t bit_index) {
    const size_t byte_index = bit_index / CHAR_BIT;
    const size_t local_bit_index = bit_index % CHAR_BIT;

    EXPECT_CHECK_DEATH_WITH(
        byte_pattern[byte_index] ^= (0x1 << local_bit_index), "")
        << " at bit " << bit_index << " of " << number_of_bits;
  };

  // Check the boundary bits explicitly to ensure we cover these.
  if (number_of_bits >= 1) {
    check_bit_not_writeable(0);
  }

  if (number_of_bits >= 2) {
    check_bit_not_writeable(number_of_bits - 1);
  }

  // Now check the bits in between at the requested increment.
  for (size_t bit_index = bit_increment; bit_index < (number_of_bits - 1);
       bit_index += bit_increment) {
    check_bit_not_writeable(bit_index);
  }
}

template <typename T>
void VerifyInstanceIsNotWriteable(T& instance, const size_t bit_increment = 3) {
  VerifyByteSequenceIsNotWriteable(
      base::byte_span_from_ref(base::allow_nonunique_obj, instance),
      bit_increment);
}
#endif  // BUILDFLAG(PROTECTED_MEMORY_ENABLED)

DEFINE_PROTECTED_DATA ProtectedMemory<int> g_explicit_initialization;

TEST(ProtectedMemoryTest, ExplicitInitializationWithExplicitValue) {
  static ProtectedMemoryInitializer initializer_explicit_value(
      g_explicit_initialization, 4);

  EXPECT_EQ(*g_explicit_initialization, 4);
}

DEFINE_PROTECTED_DATA ProtectedMemory<int>
    g_explicit_initialization_with_default_value;

TEST(ProtectedMemoryTest, VerifyExplicitInitializationWithDefaultValue) {
  static ProtectedMemoryInitializer initializer_explicit_value(
      g_explicit_initialization_with_default_value);

  EXPECT_EQ(*g_explicit_initialization_with_default_value, int());
}

DEFINE_PROTECTED_DATA
ProtectedMemory<DataWithNonTrivialConstructor>
    g_lazily_initialized_with_explicit_initialization;

TEST(ProtectedMemoryTest, ExplicitLazyInitializationWithExplicitValue) {
  static ProtectedMemoryInitializer initializer_explicit_value(
      g_lazily_initialized_with_explicit_initialization, 4);

  EXPECT_EQ(g_lazily_initialized_with_explicit_initialization->foo, 4);
}

DEFINE_PROTECTED_DATA
ProtectedMemory<DataWithNonTrivialConstructor> g_uninitialized;

TEST(ProtectedMemoryDeathTest, AccessWithoutInitialization) {
  EXPECT_CHECK_DEATH_WITH(g_uninitialized.operator*(), "");
  EXPECT_CHECK_DEATH_WITH(g_uninitialized.operator->(), "");
}

#if BUILDFLAG(PROTECTED_MEMORY_ENABLED)
DEFINE_PROTECTED_DATA ProtectedMemory<Data> g_initialized;

TEST(ProtectedMemoryTest, VerifySetValue) {
  static ProtectedMemoryInitializer initializer_explicit_value(g_initialized);
  ASSERT_NE(g_initialized->foo, 5);
  EXPECT_EQ(g_initialized->bar, -1);
  {
    base::AutoWritableMemory writer(g_initialized);
    writer.GetProtectedDataPtr()->foo = 5;
  }
  EXPECT_EQ(g_initialized->foo, 5);
  EXPECT_EQ(g_initialized->bar, -1);
}

DEFINE_PROTECTED_DATA ProtectedMemory<Data> g_not_writable;

TEST(ProtectedMemoryDeathTest, AccessWithoutWriteAccessCrashes) {
  static ProtectedMemoryInitializer initializer_explicit_value(g_not_writable);
  Data* saved;
  {
    AutoWritableMemory writer(g_not_writable);
    saved = writer.GetProtectedDataPtr();
  }
  VerifyInstanceIsNotWriteable(*saved);
#if !BASE_USE_MAPPED_PROTECTED_MEMORY
  VerifyInstanceIsNotWriteable(g_not_writable);
#endif
}

#if BASE_USE_MAPPED_PROTECTED_MEMORY
struct alignas(65536) AlignedData {
  const int* value;
};
DEFINE_PROTECTED_DATA ProtectedMemory<AlignedData> g_aligned_data;

TEST(ProtectedMemoryTest, MappingPreservesAlignmentAndCapabilityValues) {
  static const int value = 42;
  static ProtectedMemoryInitializer initializer(g_aligned_data,
                                                AlignedData{&value});
  EXPECT_EQ(g_aligned_data->value, &value);
  EXPECT_EQ(*g_aligned_data->value, 42);
  AutoWritableMemory writer(g_aligned_data);
  auto* ptr = writer.GetProtectedDataPtr();
  EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % alignof(AlignedData), 0u);
  EXPECT_EQ(cheri_perms_get(ptr) & CHERI_PERM_SW_VMEM, 0u);
}

DEFINE_PROTECTED_DATA ProtectedMemory<Data> g_other_object;

TEST(ProtectedMemoryDeathTest, MappingsHaveIndependentWriterLifetimes) {
  static ProtectedMemoryInitializer first(g_not_writable);
  static ProtectedMemoryInitializer second(g_other_object);
  AutoWritableMemory outer(g_not_writable);
  {
    AutoWritableMemory inner(g_not_writable);
    inner.GetProtectedData().bar = 7;
  }
  outer.GetProtectedData().bar = 8;
  Data* saved;
  {
    AutoWritableMemory writer(g_other_object);
    saved = writer.GetProtectedDataPtr();
  }
  EXPECT_CHECK_DEATH_WITH(saved->bar = 9, "");
  EXPECT_EQ(g_not_writable->bar, 8);
}
#endif

TEST(ProtectedMemoryDeathTest, FailsIfDefinedOutsideOfProtectMemoryRegion) {
  ProtectedMemory<Data> data;
  EXPECT_CHECK_DEATH({ AutoWritableMemory writer(data); });
}

#endif  // BUILDFLAG(PROTECTED_MEMORY_ENABLED)

}  // namespace
}  // namespace base
