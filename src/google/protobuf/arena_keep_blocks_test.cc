// Protocol Buffers - Google's data interchange format
// Copyright 2008 Google Inc.  All rights reserved.
//
// Use of this source code is governed by a BSD-style
// license that can be found in the LICENSE file or at
// https://developers.google.com/open-source/licenses/bsd

#include "google/protobuf/arena.h"

#include <atomic>
#include <cstddef>
#include <new>
#include <string>
#include <thread>

#include <gtest/gtest.h>
#include "absl/synchronization/barrier.h"

namespace google {
namespace protobuf {
namespace {

TEST(ArenaKeepBlocksTest, PartialReplayAndOrdinaryReset) {
  Arena arena;
  EXPECT_EQ(arena.ResetKeepBlocks(), 0);
  void* small = arena.AllocateAligned(128);
  void* large = arena.AllocateAligned(8192, 128);
  const auto bytes = arena.SpaceAllocated();
  EXPECT_EQ(arena.ResetKeepBlocks(), bytes);
  EXPECT_EQ(arena.SpaceUsed(), 0);
  EXPECT_EQ(arena.AllocateAligned(8192, 128), large);
  EXPECT_EQ(arena.ResetKeepBlocks(), bytes);
  EXPECT_EQ(arena.ResetKeepBlocks(), bytes);
  // Fill the large block again, then consume the still-unused smaller one.
  EXPECT_EQ(arena.AllocateAligned(8192, 128), large);
  EXPECT_EQ(arena.AllocateAligned(128), small);
  EXPECT_EQ(arena.SpaceAllocated(), bytes);
  EXPECT_EQ(arena.Reset(), bytes);
  EXPECT_EQ(arena.SpaceAllocated(), 0);
  EXPECT_EQ(arena.SpaceUsed(), 0);
}

TEST(ArenaKeepBlocksTest, CleansUpBeforeReusingStorage) {
  Arena arena;
  int cleanups = 0;
  struct Object {
    int* counter;
    const std::string* text;
    ~Object() {
      EXPECT_EQ(*text, std::string(1024, 'x'));
      ++*counter;
    }
  };
  for (int i = 0; i < 4; ++i) {
    auto* text = Arena::Create<std::string>(&arena, 1024, 'x');
    arena.Own(new Object{&cleanups, text});
    arena.ResetKeepBlocks();
    EXPECT_EQ(cleanups, i + 1);
  }
}

TEST(ArenaKeepBlocksTest, ResettingThreadReusesInitialAndOverflowBlocks) {
  alignas(8) char initial[256];
  Arena arena(initial, sizeof(initial));
  void* first = arena.AllocateAligned(64);
  void* overflow = arena.AllocateAligned(1024);
  const auto bytes = arena.SpaceAllocated();
  std::thread next_owner([&] {
    EXPECT_EQ(arena.ResetKeepBlocks(), bytes);
    EXPECT_EQ(arena.AllocateAligned(64), first);
    EXPECT_EQ(arena.AllocateAligned(1024), overflow);
    EXPECT_EQ(arena.SpaceAllocated(), bytes);
  });
  next_owner.join();
  EXPECT_EQ(arena.Reset(), bytes);
  EXPECT_EQ(arena.SpaceAllocated(), sizeof(initial));
}

TEST(ArenaKeepBlocksTest, BindPreservesAllocationsAndInvalidatesPreviousOwnerCache) {
  alignas(8) char initial[256];
  Arena arena(initial, sizeof(initial));
  int cleanups = 0;
  arena.OwnCustomDestructor(&cleanups, [](void* p) { ++*static_cast<int*>(p); });
  auto* first = static_cast<char*>(arena.AllocateAligned(32));
  *first = 'x';

  std::thread next_owner([&] {
    // This thread already has a secondary serial arena before the transfer.
    auto* secondary = static_cast<char*>(arena.AllocateAligned(32));
    *secondary = 'y';
    const auto allocated = arena.SpaceAllocated();
    const auto used = arena.SpaceUsed();
    arena.BindToCurrentThread();
    arena.BindToCurrentThread();
    EXPECT_EQ(arena.SpaceAllocated(), allocated);
    EXPECT_EQ(arena.SpaceUsed(), used);
    EXPECT_EQ(cleanups, 0);
    EXPECT_EQ(*first, 'x');
    EXPECT_EQ(*secondary, 'y');
    EXPECT_EQ(arena.AllocateAligned(32), first + 32);
  });
  next_owner.join();

  // The previous owner still has first_arena_ in TLS under the old id.
  const auto allocated = arena.SpaceAllocated();
  EXPECT_NE(arena.AllocateAligned(32), first + 64);
  EXPECT_GT(arena.SpaceAllocated(), allocated);
  arena.BindToCurrentThread();
  EXPECT_EQ(arena.AllocateAligned(32), first + 64);
  arena.Reset();
  EXPECT_EQ(cleanups, 1);
}

TEST(ArenaKeepBlocksTest, ReusesSecondaryThreadBlocksAfterReset) {
  alignas(8) char initial[256];
  static std::atomic<int> allocated;
  static std::atomic<int> freed;
  allocated = 0;
  freed = 0;
  ArenaOptions options;
  options.initial_block = initial;
  options.initial_block_size = sizeof(initial);
  options.block_alloc = [](size_t n) {
    ++allocated;
    return ::operator new(n);
  };
  options.block_dealloc = [](void* p, size_t) {
    ++freed;
    ::operator delete(p);
  };
  {
    Arena arena(options);
    absl::Barrier filled(3), reset(3);
    auto use_arena = [&] {
      *static_cast<int*>(arena.AllocateAligned(4096)) = 42;
      filled.Block();
      reset.Block();
      *static_cast<int*>(arena.AllocateAligned(4096)) = 43;
    };
    std::thread a(use_arena), b(use_arena);
    filled.Block();
    const auto bytes = arena.SpaceAllocated();
    const auto calls = allocated.load();
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(arena.ResetKeepBlocks(), bytes);
    EXPECT_EQ(arena.SpaceAllocated(), bytes);
    EXPECT_EQ(arena.SpaceUsed(), 0);
    reset.Block();
    a.join();
    b.join();
    EXPECT_EQ(allocated.load(), calls);
    EXPECT_EQ(freed.load(), 0);
    arena.ResetKeepBlocks();
  }
  EXPECT_EQ(freed.load(), allocated.load());
}

}  // namespace
}  // namespace protobuf
}  // namespace google
