#include <malloc.h>
#include <pthread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <latch>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "source/extensions/dynamic_modules/abi/abi.h"
#include "source/extensions/dynamic_modules/sdk/cpp/memory_tracking_test_hooks.h"
#include "source/extensions/dynamic_modules/sdk/cpp/sdk_internal_common.h"

#include "gtest/gtest.h"

namespace {

// The last messages logged by a refused allocation and by the barrier.
char refusal_message[256];
char barrier_message[1024];

} // namespace

extern "C" void
envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level,
                                     envoy_dynamic_module_type_module_buffer message,
                                     envoy_dynamic_module_type_module_buffer, uint32_t) {
  const bool refusal = std::strncmp(message.ptr, "dynamic module", 14) == 0;
  char* const logged = refusal ? refusal_message : barrier_message;
  const size_t length =
      std::min(message.length, (refusal ? sizeof(refusal_message) : sizeof(barrier_message)) - 1);
  std::memcpy(logged, message.ptr, length);
  logged[length] = '\0';
}

namespace Envoy {
namespace DynamicModules {
namespace {

// Runs at each race point of the library while a race test sets it.
std::atomic<void (*)(MemoryTrackingTestHookPoint)> race_handler{nullptr};

} // namespace

void memoryTrackingTestHook(MemoryTrackingTestHookPoint point) {
  if (void (*handler)(MemoryTrackingTestHookPoint) = race_handler.load(); handler != nullptr) {
    handler(point);
  }
}

namespace {

constexpr uint64_t MaxLimitBytes = uint64_t{1} << 62;
// The credit that a thread reserves at once without a limit.
constexpr uint64_t CreditBatch = 64 << 10;

// Keeps the compiler from eliding an allocation that the test only measures.
std::atomic<void*> sink;

envoy_dynamic_module_type_memory_usage memoryUsage() {
  envoy_dynamic_module_type_memory_usage usage{};
  EXPECT_TRUE(envoy_dynamic_module_on_program_get_memory_usage(&usage));
  return usage;
}

uint64_t reservedBytes() { return memoryUsage().reserved_bytes; }

uint64_t refusedAllocations() { return memoryUsage().refused_allocations; }

bool setMemoryLimit(uint64_t limit_bytes) {
  return envoy_dynamic_module_on_program_set_memory_limit(limit_bytes);
}

// Lifts the limit, which returns the idle credit of this thread to the pool,
// so that the reserved bytes are the bytes allocated while no other thread is running.
uint64_t allocatedBytes() {
  EXPECT_TRUE(setMemoryLimit(MaxLimitBytes));
  return reservedBytes();
}

// The whole test binary allocates through the tracking, so every test lifts the limit again.
class MemoryTrackingTest : public testing::Test {
protected:
  void TearDown() override { EXPECT_TRUE(setMemoryLimit(MaxLimitBytes)); }
};

// Spins without allocating, since the race points run inside operator new.
void spinUntil(const std::atomic<bool>& flag) {
  while (!flag.load()) {
    std::this_thread::yield();
  }
}

constexpr int NoPause = -1;

// The thread that a race test pauses and the thread that sets the limit in it.
std::atomic<pthread_t> racing_thread;
std::atomic<pthread_t> setting_thread;
// The point where the racing thread pauses next, and the pauses so far and those the test ended.
std::atomic<int> pause_point{NoPause};
std::atomic<int> pauses{0};
std::atomic<int> resumes{0};
// The racing thread allocates once racing_start is set, and sets racing_waiting when its refused
// reservation waits for the setter and racing_done when it has its result.
std::atomic<bool> racing_start{false};
std::atomic<bool> racing_waiting{false};
std::atomic<bool> racing_done{false};
std::atomic<void*> racing_result{nullptr};

// Pauses the racing thread once at pause_point until the test resumes it.
void pauseRacingThread(MemoryTrackingTestHookPoint point) {
  if (!pthread_equal(pthread_self(), racing_thread.load()) ||
      static_cast<int>(point) != pause_point.load()) {
    return;
  }
  pause_point.store(NoPause);
  const int pause = pauses.fetch_add(1) + 1;
  while (resumes.load() < pause) {
    std::this_thread::yield();
  }
}

// Returns whether the racing thread reached the given pause within a deadline, so that a race the
// library no longer takes fails the test instead of hanging it.
[[nodiscard]] bool waitForPause(int pause) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (pauses.load() < pause) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

// Ends the given pause, after which the racing thread pauses at next_point.
void resume(int pause, int next_point = NoPause) {
  pause_point.store(next_point);
  resumes.store(pause);
}

// Lets the racing thread allocate while the setting thread holds a stricter limit that it has not
// checked yet, until the allocation waits for the setter or has its result.
void allocateWhileLimitIsUnchecked(MemoryTrackingTestHookPoint point) {
  if (point == MemoryTrackingTestHookPoint::LimitStored &&
      pthread_equal(pthread_self(), setting_thread.load())) {
    racing_start.store(true);
    while (!racing_waiting.load() && !racing_done.load()) {
      std::this_thread::yield();
    }
  } else if (point == MemoryTrackingTestHookPoint::BeforeLockedRetry &&
             pthread_equal(pthread_self(), racing_thread.load())) {
    racing_waiting.store(true);
  }
}

// Orders the threads of a race through the race points of the library.
class MemoryTrackingRaceTest : public MemoryTrackingTest {
protected:
  void SetUp() override {
    setting_thread.store(pthread_self());
    pause_point.store(NoPause);
    pauses.store(0);
    resumes.store(0);
    racing_start.store(false);
    racing_waiting.store(false);
    racing_done.store(false);
    racing_result.store(nullptr);
  }

  void TearDown() override {
    // A test that failed early leaves the racing thread waiting, so release and join it here.
    pause_point.store(NoPause);
    resumes.store(std::numeric_limits<int>::max());
    racing_start.store(true);
    joinRacingThread();
    race_handler.store(nullptr);
    ::operator delete(racing_result.load());
    MemoryTrackingTest::TearDown();
  }

  // Starts a thread that allocates the given bytes once racing_start is set, and returns once the
  // thread is ready, so that creating it does not change the reserved bytes during the race.
  void startRacingAllocation(size_t bytes) {
    std::atomic<bool> ready{false};
    racing_allocation_thread_ = std::thread([&ready, bytes] {
      racing_thread.store(pthread_self());
      ready.store(true);
      spinUntil(racing_start);
      racing_result.store(::operator new(bytes, std::nothrow));
      racing_done.store(true);
    });
    spinUntil(ready);
  }

  void joinRacingThread() {
    if (racing_allocation_thread_.joinable()) {
      racing_allocation_thread_.join();
    }
  }

private:
  std::thread racing_allocation_thread_;
};

struct alignas(64) Aligned {
  std::array<char, 5000> bytes;
};

TEST_F(MemoryTrackingTest, CountsEveryOperator) {
  const uint64_t before = allocatedBytes();
  auto* single = new std::array<char, 1000>;
  sink = single;
  auto* array = new char[2000];
  sink = array;
  auto* nothrow_single = new (std::nothrow) std::array<char, 3000>;
  sink = nothrow_single;
  auto* nothrow_array = new (std::nothrow) char[4000];
  sink = nothrow_array;
  auto* aligned = new Aligned;
  sink = aligned;
  auto* aligned_array = new Aligned[2];
  sink = aligned_array;
  auto* nothrow_aligned = new (std::nothrow) Aligned;
  sink = nothrow_aligned;
  auto* nothrow_aligned_array = new (std::nothrow) Aligned[2];
  sink = nothrow_aligned_array;
  const uint64_t allocated = allocatedBytes();
  for (const void* memory :
       {static_cast<const void*>(aligned), static_cast<const void*>(aligned_array),
        static_cast<const void*>(nothrow_aligned),
        static_cast<const void*>(nothrow_aligned_array)}) {
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(memory) % alignof(Aligned));
  }

  delete single;
  delete[] array;
  delete nothrow_single;
  delete[] nothrow_array;
  delete aligned;
  delete[] aligned_array;
  delete nothrow_aligned;
  delete[] nothrow_aligned_array;
  const std::align_val_t alignment{64};
  ::operator delete(::operator new(100), std::nothrow);
  ::operator delete[](::operator new[](100), std::nothrow);
  ::operator delete(::operator new(100), 100);
  ::operator delete[](::operator new[](100), 100);
  ::operator delete(::operator new(100, alignment), alignment);
  ::operator delete[](::operator new[](100, alignment), alignment);
  ::operator delete(::operator new(100, alignment), alignment, std::nothrow);
  ::operator delete[](::operator new[](100, alignment), alignment, std::nothrow);
  ::operator delete(::operator new(100, alignment), 100, alignment);
  ::operator delete[](::operator new[](100, alignment), 100, alignment);
  const uint64_t freed = allocatedBytes();

  EXPECT_GE(allocated - before, 1000 + 2000 + 3000 + 4000 + 6 * sizeof(Aligned));
  EXPECT_EQ(before, freed);
}

TEST_F(MemoryTrackingTest, AlignsOverAlignedForms) {
  constexpr size_t Alignment = 4096;
  const std::align_val_t alignment{Alignment};
  void* single = ::operator new(100, alignment);
  void* array = ::operator new[](100, alignment);
  void* nothrow_single = ::operator new(100, alignment, std::nothrow);
  void* nothrow_array = ::operator new[](100, alignment, std::nothrow);
  for (void* memory : {single, array, nothrow_single, nothrow_array}) {
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(memory) % Alignment);
  }
  ::operator delete(single, alignment);
  ::operator delete[](array, alignment);
  ::operator delete(nothrow_single, alignment);
  ::operator delete[](nothrow_array, alignment);
}

TEST_F(MemoryTrackingTest, ReportsIdleCreditAsReserved) {
  const uint64_t before = allocatedBytes();
  void* memory = ::operator new(16);
  sink = memory;
  // The thread reserves a batch beyond the allocation, which the rounding of the allocation spends
  // from, and the limit is checked against all of it.
  EXPECT_EQ(before + 16 + CreditBatch, reservedBytes());
  EXPECT_EQ(before + malloc_usable_size(memory), allocatedBytes());
  ::operator delete(memory);
}

TEST_F(MemoryTrackingTest, RefusesImpossibleAllocations) {
  const uint64_t before = allocatedBytes();
  const uint64_t refused_before = refusedAllocations();
  EXPECT_EQ(nullptr, ::operator new(SIZE_MAX, std::nothrow));
  EXPECT_EQ(nullptr, ::operator new(size_t{1} << 61, std::nothrow));
  EXPECT_EQ(nullptr, ::operator new(size_t{1} << 61, std::align_val_t{64}, std::nothrow));
  // Only an allocation larger than any limit can be refused without a limit, and it is not counted.
  EXPECT_EQ(nullptr, ::operator new(size_t{1} << 62, std::nothrow));
  EXPECT_EQ(before, allocatedBytes());
  EXPECT_EQ(refused_before, refusedAllocations());
}

TEST_F(MemoryTrackingTest, RejectsInvalidLimits) {
  EXPECT_FALSE(setMemoryLimit(MaxLimitBytes + 1));
  EXPECT_FALSE(setMemoryLimit(allocatedBytes() - 1));
  EXPECT_TRUE(setMemoryLimit(allocatedBytes()));
}

TEST_F(MemoryTrackingTest, RejectedLimitKeepsAcceptedLimit) {
  ASSERT_TRUE(setMemoryLimit(allocatedBytes() + (8 << 20)));
  EXPECT_FALSE(setMemoryLimit(1));
  // Neither the rejected limit nor no limit applies, only the accepted one.
  ::operator delete(::operator new(1 << 20));
  EXPECT_EQ(nullptr, ::operator new(16 << 20, std::nothrow));
}

TEST_F(MemoryTrackingTest, RemovedLimitRefusesNothing) {
  ASSERT_TRUE(setMemoryLimit(allocatedBytes() + (8 << 20)));
  EXPECT_EQ(nullptr, ::operator new(16 << 20, std::nothrow));
  EXPECT_TRUE(setMemoryLimit(0));
  void* memory = ::operator new(16 << 20, std::nothrow);
  EXPECT_NE(nullptr, memory);
  ::operator delete(memory);
}

TEST_F(MemoryTrackingTest, LooserLimitReplacesStricterLimit) {
  const uint64_t before = allocatedBytes();
  ASSERT_TRUE(setMemoryLimit(before + (8 << 20)));
  EXPECT_EQ(nullptr, ::operator new(16 << 20, std::nothrow));
  EXPECT_TRUE(setMemoryLimit(before + (32 << 20)));
  void* memory = ::operator new(16 << 20, std::nothrow);
  EXPECT_NE(nullptr, memory);
  ::operator delete(memory);
  // The looser limit applies, not no limit.
  EXPECT_EQ(nullptr, ::operator new(64 << 20, std::nothrow));
}

TEST_F(MemoryTrackingTest, RejectedLimitRefusesNothing) {
  std::unique_ptr<char[]> held(new char[16 << 20]);
  sink = held.get();
  const uint64_t refused_before = refusedAllocations();
  std::atomic<bool> stop{false};
  std::atomic<int64_t> refused{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&] {
      while (!stop.load()) {
        // Larger than two batches, so that every allocation reserves from the pool.
        void* memory = ::operator new(256 << 10, std::nothrow);
        if (memory == nullptr) {
          refused.fetch_add(1);
        }
        ::operator delete(memory);
      }
    });
  }
  // More memory than the limit is in use, so every limit is rejected.
  int accepted = 0;
  for (int i = 0; i < 5000; ++i) {
    accepted += setMemoryLimit(8 << 20);
  }
  stop.store(true);
  for (std::thread& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(0, accepted);
  EXPECT_EQ(0, refused.load());
  EXPECT_EQ(refused_before, refusedAllocations());
}

std::unique_ptr<char[]> memory_for_new_handler;

TEST_F(MemoryTrackingTest, RefusesAllocationsBeyondLimit) {
  const uint64_t limit_bytes = allocatedBytes() + (8 << 20);
  ASSERT_TRUE(setMemoryLimit(limit_bytes));
  const uint64_t refused_before = refusedAllocations();
  EXPECT_THROW(sink = new char[16 << 20], std::bad_alloc);
  EXPECT_THROW(sink = ::operator new(16 << 20, std::align_val_t{64}), std::bad_alloc);
  EXPECT_EQ(nullptr, new (std::nothrow) char[16 << 20]);
  EXPECT_EQ(nullptr, ::operator new(16 << 20, std::align_val_t{64}, std::nothrow));
  EXPECT_EQ(refused_before + 4, refusedAllocations());
  EXPECT_LE(reservedBytes(), limit_bytes);

  // A refused allocation runs the new handler, which can free memory for the allocation to retry.
  memory_for_new_handler.reset(new char[4 << 20]);
  std::set_new_handler([] {
    memory_for_new_handler.reset();
    std::set_new_handler(nullptr);
  });
  std::unique_ptr<char[]> retried(new char[6 << 20]);
  sink = retried.get();
  EXPECT_EQ(nullptr, memory_for_new_handler);
  EXPECT_EQ(nullptr, std::get_new_handler());

  // The forms that do not throw run the new handler too.
  retried.reset();
  memory_for_new_handler.reset(new char[4 << 20]);
  std::set_new_handler([] {
    memory_for_new_handler.reset();
    std::set_new_handler(nullptr);
  });
  std::unique_ptr<char[]> retried_without_throwing(new (std::nothrow) char[6 << 20]);
  sink = retried_without_throwing.get();
  EXPECT_NE(nullptr, retried_without_throwing);
  EXPECT_EQ(nullptr, memory_for_new_handler);
  // An allocation that the new handler satisfies is not refused.
  EXPECT_EQ(refused_before + 4, refusedAllocations());

  // The forms that do not throw return null when the new handler throws, which refuses the
  // allocation.
  std::set_new_handler([] { throw std::bad_alloc(); });
  EXPECT_EQ(nullptr, new (std::nothrow) char[16 << 20]);
  std::set_new_handler(nullptr);
  EXPECT_EQ(refused_before + 5, refusedAllocations());
}

std::string refusalMessage(uint64_t limit_bytes, size_t bytes) {
  return "dynamic module reached its memory limit of " + std::to_string(limit_bytes) +
         " bytes and refused to allocate " + std::to_string(bytes) + " bytes";
}

TEST_F(MemoryTrackingTest, LogsFirstRefusalUnderEachLimit) {
  const uint64_t limit_bytes = allocatedBytes() + (8 << 20);
  ASSERT_TRUE(setMemoryLimit(limit_bytes));
  refusal_message[0] = '\0';
  EXPECT_EQ(nullptr, ::operator new(16 << 20, std::nothrow));
  EXPECT_EQ(refusalMessage(limit_bytes, 16 << 20), refusal_message);

  refusal_message[0] = '\0';
  EXPECT_EQ(nullptr, ::operator new(32 << 20, std::nothrow));
  EXPECT_STREQ("", refusal_message);

  const uint64_t next_limit_bytes = limit_bytes + (1 << 20);
  ASSERT_TRUE(setMemoryLimit(next_limit_bytes));
  EXPECT_EQ(nullptr, ::operator new(32 << 20, std::nothrow));
  EXPECT_EQ(refusalMessage(next_limit_bytes, 32 << 20), refusal_message);
}

TEST_F(MemoryTrackingTest, BatchScalesWithLimit) {
  const uint64_t limit_bytes = allocatedBytes() + (16 << 20);
  ASSERT_TRUE(setMemoryLimit(limit_bytes));
  const uint64_t before = reservedBytes();
  void* memory = ::operator new(16);
  sink = memory;
  EXPECT_EQ(before + 16 + std::clamp<uint64_t>(limit_bytes / 8192, 1 << 10, CreditBatch),
            reservedBytes());
  ::operator delete(memory);
}

// A slot keeps up to two batches of credit when the thread frees, so an allocation of up to two
// batches that the thread makes and frees again and again reserves nothing more from the pool.
TEST_F(MemoryTrackingTest, RecurringAllocationOfUpToTwoBatchesStaysInItsSlot) {
  for (const uint64_t limit_bytes : {uint64_t{0}, allocatedBytes() + (16 << 20)}) {
    SCOPED_TRACE(limit_bytes);
    ASSERT_TRUE(setMemoryLimit(limit_bytes));
    const uint64_t batch = limit_bytes == 0
                               ? CreditBatch
                               : std::clamp<uint64_t>(limit_bytes / 8192, 1 << 10, CreditBatch);
    const size_t size = batch * 3 / 2;
    ::operator delete(::operator new(size));
    const uint64_t reserved = reservedBytes();
    for (int i = 0; i < 100; ++i) {
      void* memory = ::operator new(size);
      sink = memory;
      EXPECT_EQ(reserved, reservedBytes());
      ::operator delete(memory);
      EXPECT_EQ(reserved, reservedBytes());
    }
  }
}

// A free of at most a batch that trims a slot keeps a batch and hands more than a batch back to the
// pool, so a thread that frees many small allocations updates the shared reserved bytes about once
// per batch freed rather than on every free.
TEST_F(MemoryTrackingTest, SmallFreesReturnCreditToThePoolOncePerBatch) {
  for (const uint64_t limit_bytes : {uint64_t{0}, allocatedBytes() + (16 << 20)}) {
    SCOPED_TRACE(limit_bytes);
    ASSERT_TRUE(setMemoryLimit(limit_bytes));
    const uint64_t batch = limit_bytes == 0
                               ? CreditBatch
                               : std::clamp<uint64_t>(limit_bytes / 8192, 1 << 10, CreditBatch);
    std::vector<void*> blocks(16 * batch / 64);
    for (void*& block : blocks) {
      block = ::operator new(64);
    }
    const uint64_t before = reservedBytes();
    uint64_t reserved = before;
    uint64_t returns = 0;
    for (void* block : blocks) {
      ::operator delete(block);
      const uint64_t now = reservedBytes();
      returns += now != reserved;
      reserved = now;
    }
    EXPECT_GT(returns, 0u);
    EXPECT_LE(returns * batch, before - reserved + batch) << returns << " returns";
    // Each return hands back a batch and at most one block more, since the slot keeps a batch.
    EXPECT_LE(before - reserved, returns * (batch + 128)) << returns << " returns";
  }
}

// A free of more than two batches keeps two batches in the slot and returns the rest to the pool.
TEST_F(MemoryTrackingTest, LargeFreeKeepsAtMostTwoBatchesInItsSlot) {
  const uint64_t limit_bytes = allocatedBytes() + (16 << 20);
  ASSERT_TRUE(setMemoryLimit(limit_bytes));
  const uint64_t batch = std::clamp<uint64_t>(limit_bytes / 8192, 1 << 10, CreditBatch);
  const uint64_t before = reservedBytes();
  void* memory = ::operator new(4 * batch);
  sink = memory;
  ::operator delete(memory);
  EXPECT_LE(reservedBytes(), before + 2 * batch);
}

TEST_F(MemoryTrackingTest, CreditStaysBoundedWhenAnotherThreadFrees) {
  std::vector<void*> blocks(256);
  std::atomic<bool> allocated{false};
  std::atomic<bool> freed{false};
  std::atomic<bool> measured{false};
  std::thread freeing_thread([&] {
    spinUntil(allocated);
    for (void* block : blocks) {
      ::operator delete(block);
    }
    freed.store(true);
    // Keeps the slot, whose credit lifting the limit cannot return to the pool.
    spinUntil(measured);
  });
  const uint64_t before = allocatedBytes();
  for (void*& block : blocks) {
    block = ::operator new(64 << 10);
  }
  allocated.store(true);
  spinUntil(freed);
  // The freeing thread freed 16 MiB but keeps at most two batches of it as credit.
  EXPECT_LE(allocatedBytes(), before + 2 * CreditBatch);
  measured.store(true);
  freeing_thread.join();
}

TEST_F(MemoryTrackingTest, RefusesRoundingBeyondLimit) {
  // The allocator rounds the size up, so the limit leaves room for the size but not the rounding.
  ASSERT_TRUE(setMemoryLimit(allocatedBytes() + 1001));
  EXPECT_EQ(nullptr, ::operator new(1001, std::nothrow));
}

TEST_F(MemoryTrackingTest, LimitIsNeverExceeded) {
  const uint64_t limit_bytes = allocatedBytes() + (4 << 20);
  ASSERT_TRUE(setMemoryLimit(limit_bytes));
  std::atomic<int64_t> outstanding{0};
  std::atomic<int64_t> most_outstanding{0};
  uint64_t most_reserved = 0;
  std::atomic<bool> refused{false};
  std::atomic<bool> stop{false};
  {
    std::thread monitor([&] {
      while (!stop.load()) {
        int64_t current_most = most_outstanding.load();
        const int64_t current = outstanding.load();
        while (current > current_most &&
               !most_outstanding.compare_exchange_weak(current_most, current)) {
        }
        envoy_dynamic_module_type_memory_usage usage{};
        if (envoy_dynamic_module_on_program_get_memory_usage(&usage)) {
          most_reserved = std::max(most_reserved, usage.reserved_bytes);
        }
      }
    });
    // The workers start together, since creating a thread allocates and could be refused.
    std::latch start(1);
    std::vector<std::thread> threads;
    for (uint32_t seed = 1; seed <= 16; ++seed) {
      threads.emplace_back([&, seed] {
        start.wait();
        std::minstd_rand random(seed);
        std::array<std::pair<void*, size_t>, 256> held;
        size_t held_count = 0;
        for (int i = 0; i < 50000; ++i) {
          if (held_count < held.size() && random() % 3 != 0) {
            const size_t size = random() % (256 << 10) + 1;
            void* memory = ::operator new(size, std::nothrow);
            if (memory == nullptr) {
              refused.store(true);
              continue;
            }
            // Published after the allocation succeeded, as any user of the memory would.
            outstanding.fetch_add(size);
            held[held_count++] = {memory, size};
          } else if (held_count > 0) {
            const auto [memory, size] = held[--held_count];
            outstanding.fetch_sub(size);
            ::operator delete(memory);
          }
        }
        while (held_count > 0) {
          const auto [memory, size] = held[--held_count];
          outstanding.fetch_sub(size);
          ::operator delete(memory);
        }
      });
    }
    start.count_down();
    for (std::thread& thread : threads) {
      thread.join();
    }
    stop.store(true);
    monitor.join();
  }
  EXPECT_LE(most_outstanding.load(), static_cast<int64_t>(limit_bytes));
  EXPECT_LE(most_reserved, limit_bytes);
  EXPECT_TRUE(refused.load());
}

TEST_F(MemoryTrackingTest, ThreadsBeyondSlotsCountExactly) {
  const uint64_t before = allocatedBytes();
  {
    // Keeping every thread alive at once leaves some of them without a slot of their own.
    constexpr int Threads = 256 + 64;
    std::barrier all_alive(Threads);
    std::vector<std::thread> threads;
    for (int i = 0; i < Threads; ++i) {
      threads.emplace_back([&all_alive] {
        std::unique_ptr<char[]> memory(new char[64]);
        sink = memory.get();
        all_alive.arrive_and_wait();
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
  }
  EXPECT_EQ(before, allocatedBytes());
}

TEST_F(MemoryTrackingTest, CountsMemoryLeftByExitedThreads) {
  std::vector<void*> blocks(4 * 256);
  const uint64_t before = allocatedBytes();
  uint64_t usable_bytes = 0;
  for (void*& block : blocks) {
    std::thread([&block] { block = ::operator new(16); }).join();
    usable_bytes += malloc_usable_size(block);
  }
  EXPECT_EQ(before + usable_bytes, allocatedBytes());
  for (void* block : blocks) {
    ::operator delete(block);
  }
}

// A thread that allocated and freed holds credit in its slot, which goes back to the pool when the
// thread exits, so exited threads hold nothing against the limit before the next limit is set.
TEST_F(MemoryTrackingTest, ReturnsTheCreditOfExitedThreads) {
  const uint64_t before = reservedBytes();
  // The threads run together, so each takes a slot of its own rather than the slot of the last.
  std::latch allocated(64);
  std::vector<std::thread> threads;
  for (int i = 0; i < 64; ++i) {
    threads.emplace_back([&allocated] {
      ::operator delete(::operator new(1024));
      allocated.arrive_and_wait();
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  // Each of those threads held a batch of 64 KiB, which would add 4 MiB if it stayed in the slots.
  EXPECT_LT(reservedBytes(), before + (1 << 20));
}

pthread_key_t delete_at_exit_key;

TEST_F(MemoryTrackingTest, ReleasesSlotsFirstUsedAtThreadExit) {
  // Each thread goes through the tracking for the first time when a pthread key destructor frees
  // memory. A slot that is not handed over keeps the credit of that free, which lifting the limit
  // then cannot return to the pool.
  ASSERT_EQ(
      0, pthread_key_create(&delete_at_exit_key, [](void* memory) { ::operator delete(memory); }));
  const uint64_t before = allocatedBytes();
  for (int i = 0; i < 300; ++i) {
    // A raw pthread, since std::thread already frees memory on the new thread.
    pthread_t thread;
    ASSERT_EQ(0, pthread_create(
                     &thread, nullptr,
                     [](void* memory) -> void* {
                       pthread_setspecific(delete_at_exit_key, memory);
                       return nullptr;
                     },
                     ::operator new(64)));
    ASSERT_EQ(0, pthread_join(thread, nullptr));
  }
  ASSERT_EQ(0, pthread_key_delete(delete_at_exit_key));
  EXPECT_EQ(before, allocatedBytes());
}

TEST_F(MemoryTrackingTest, BarrierLogsLongMessage) {
  const std::string what(600, 'x');
  failClosed("test", 0, [&]() -> int { throw std::runtime_error(what); });
  EXPECT_EQ("test: caught exception at the ABI boundary: " + what, barrier_message);
}

TEST_F(MemoryTrackingTest, BarrierLogsLongMessageAtTheLimitWithoutRefusals) {
  // Copying the exception shares its message, so throwing it allocates nothing.
  const std::runtime_error error(std::string(600, 'x'));
  ASSERT_TRUE(setMemoryLimit(allocatedBytes()));
  ASSERT_EQ(nullptr, ::operator new(1, std::nothrow));
  const uint64_t refused_before = refusedAllocations();
  failClosed("test", 0, [&]() -> int { throw error; });
  const uint64_t refused_after = refusedAllocations();
  // A failed expectation allocates.
  ASSERT_TRUE(setMemoryLimit(MaxLimitBytes));
  EXPECT_EQ(refused_before, refused_after);
  EXPECT_EQ("test: caught exception at the ABI boundary: " + std::string(600, 'x'),
            barrier_message);
}

TEST_F(MemoryTrackingRaceTest, ReservationRechecksLimitLoweredMeanwhile) {
  race_handler.store(pauseRacingThread);
  startRacingAllocation(16 << 20);
  const uint64_t before = allocatedBytes();
  pause_point.store(static_cast<int>(MemoryTrackingTestHookPoint::BeforeReservation));
  racing_start.store(true);
  // The racing thread computed its room without a limit.
  ASSERT_TRUE(waitForPause(1));
  ASSERT_TRUE(setMemoryLimit(before + (8 << 20)));
  resume(1);
  joinRacingThread();
  EXPECT_EQ(nullptr, racing_result.load());
  EXPECT_LE(reservedBytes(), before + (8 << 20));
}

TEST_F(MemoryTrackingRaceTest, SetterStoresLimitBeforeChecking) {
  race_handler.store(allocateWhileLimitIsUnchecked);
  startRacingAllocation(16 << 20);
  const uint64_t before = allocatedBytes();
  // The racing thread allocates while the stricter limit is stored and not yet checked.
  ASSERT_TRUE(setMemoryLimit(before + (8 << 20)));
  joinRacingThread();
  EXPECT_EQ(nullptr, racing_result.load());
  EXPECT_LE(reservedBytes(), before + (8 << 20));
}

// An allocation that fits the accepted limit and races a stricter limit that the setter then
// rejects retries under the setter's lock and succeeds, so a rejected limit refuses nothing.
TEST_F(MemoryTrackingRaceTest, RejectedLimitRefusesNoAllocationThatFits) {
  race_handler.store(allocateWhileLimitIsUnchecked);
  startRacingAllocation(64 << 10);
  std::unique_ptr<char[]> held(new char[16 << 20]);
  sink = held.get();
  EXPECT_FALSE(setMemoryLimit(8 << 20));
  joinRacingThread();
  EXPECT_NE(nullptr, racing_result.load());
}

// A looser limit skips the probe of the global scope. A setter that raises the limit further while
// the first one waits for the lock makes the first limit stricter than the current one, and since
// it skipped the probe, it is rejected.
TEST_F(MemoryTrackingRaceTest, LimitThatBecameStricterAfterSkippingTheProbeIsRejected) {
  const uint64_t base = allocatedBytes() + (64 << 20);
  ASSERT_TRUE(setMemoryLimit(base));
  race_handler.store(pauseRacingThread);
  pause_point.store(static_cast<int>(MemoryTrackingTestHookPoint::AfterProbe));
  std::atomic<int> raised{-1};
  std::thread setter([&raised, base] {
    racing_thread.store(pthread_self());
    raised.store(setMemoryLimit(base * 2) ? 1 : 0);
  });
  ASSERT_TRUE(waitForPause(1));
  ASSERT_TRUE(setMemoryLimit(base * 4));
  resumes.fetch_add(1);
  setter.join();
  race_handler.store(nullptr);
  EXPECT_EQ(0, raised.load());
}

TEST_F(MemoryTrackingRaceTest, LooserLimitIgnoresReservationBeingGivenBack) {
  race_handler.store(pauseRacingThread);
  startRacingAllocation(16 << 20);
  const uint64_t before = allocatedBytes();
  pause_point.store(static_cast<int>(MemoryTrackingTestHookPoint::BeforeReservation));
  racing_start.store(true);
  ASSERT_TRUE(waitForPause(1));
  ASSERT_TRUE(setMemoryLimit(before + (8 << 20)));
  resume(1, static_cast<int>(MemoryTrackingTestHookPoint::AfterReservation));
  // The racing thread claimed 16 MiB under no limit and has not given them back yet.
  ASSERT_TRUE(waitForPause(2));
  EXPECT_GT(reservedBytes(), before + (12 << 20));
  EXPECT_TRUE(setMemoryLimit(before + (12 << 20)));
  resume(2);
  joinRacingThread();
  EXPECT_EQ(nullptr, racing_result.load());
}

TEST_F(MemoryTrackingTest, BarrierSurvivesRefusedAllocation) {
  ASSERT_TRUE(setMemoryLimit(allocatedBytes()));
  ASSERT_EQ(nullptr, ::operator new(1, std::nothrow));
  const int result = failClosed("test", 42, []() -> int {
    sink = new char[64];
    return 0;
  });
  // A failed expectation allocates.
  ASSERT_TRUE(setMemoryLimit(MaxLimitBytes));
  EXPECT_EQ(42, result);
  EXPECT_STREQ("test: caught exception at the ABI boundary: std::bad_alloc", barrier_message);
}

} // namespace
} // namespace DynamicModules
} // namespace Envoy
