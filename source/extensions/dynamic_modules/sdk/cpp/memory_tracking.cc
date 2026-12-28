#include <dlfcn.h>
#include <elf.h>
#include <malloc.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <new>
#include <optional>
#include <utility>

#include "source/extensions/dynamic_modules/abi/abi.h"

#ifdef ENVOY_DYNAMIC_MODULES_MEMORY_TRACKING_TEST_HOOKS
#include "source/extensions/dynamic_modules/sdk/cpp/memory_tracking_test_hooks.h"
#define MEMORY_TRACKING_TEST_HOOK(point) memoryTrackingTestHook(MemoryTrackingTestHookPoint::point)
#else
#define MEMORY_TRACKING_TEST_HOOK(point)
#endif

// Replaces the global operator new and delete of a module to count the heap memory that the module
// allocates, report it to Envoy, and enforce the memory limit that Envoy sets. A module that links
// this library exports envoy_dynamic_module_on_program_get_memory_usage and
// envoy_dynamic_module_on_program_set_memory_limit. A module that does not link it exports neither,
// so Envoy reports no memory for it and fails every load whose configuration requests a limit.
// Envoy looks the hooks up through the handle of the module, which also finds them in a shared
// object that the module depends on, so link the library into the module itself and into no shared
// object that a module depends on.
//
// The module must reach this operator new and its own virtual tables, and Envoy may export its own.
// The library therefore links the module with -Wl,-Bsymbolic, and a module that lacks it, or that
// resolves operator new or the C++ standard library elsewhere, reports no memory and rejects every
// limit, since nothing would enforce it. The module must therefore link the C++ standard library
// and every C++ library that the module uses statically, so that exactly its own allocations go
// through this operator new. Every module that links this library rejects a stricter limit while
// one such module is loaded globally, since the modules loaded after it bind its operators and
// template instantiations and so allocate against its limit, and the library cannot tell which
// module the global scope holds beyond the first. A module that does not export
// envoy_dynamic_module_cpp_memory_tracking, which a version script can hide, tracks nothing and
// rejects every limit, since the global scope would not show it. The checks see only the calls of
// the module itself, so they cannot tell when a C++ library that the module uses is shared, and the
// count then misses or miscounts that library's allocations without an error. The library works
// only on Linux, and it keeps the module loaded as if do_not_close were set, since exiting threads
// run its code, which also keeps one pthread key of the process for each module.
//
// Every thread reserves credit for its allocations from a shared pool in batches and spends it in a
// slot that only it writes, with a plain load and store, so counting costs no atomic
// read-modify-write in the common case. A batch is 1/8192 of the limit, between 1 KiB and 64 KiB. A
// slot holds at most two batches of credit once its thread frees memory under the current batch
// size, which keeps the credit idle in the slots small when memory is freed by another thread than
// the one that allocated it. Credit is only reserved within the limit, so the bytes allocated never
// exceed it, but the credit that other threads hold can make an allocation be refused before the
// limit, by up to two batches per slot. A thread that exits returns its credit to the pool and
// hands its slot over to the next thread, and a thread that finds every slot taken counts every
// allocation in the pool.
//
// The get hook reports as reserved_bytes the usable size of the live allocations made through
// operator new plus the idle credit of the slots, which is the number that the limit is checked
// against, and as refused_allocations the allocations that a limit refused since the module was
// loaded. It returns false until the module first allocates through this operator new. Envoy calls
// it only after program init succeeded, from any thread, while it holds the process-wide lock that
// the set hook also runs under. It answers with three atomic loads, without blocking, allocating or
// calling back into Envoy.
//
// The module enforces the strictest limit that the configurations Envoy keeps request. Envoy calls
// the set hook only after program init succeeded, when that limit changes. It passes a stricter
// limit when it loads a configuration that requests one, before it creates any extension
// configuration of that load, a looser limit when it releases the configuration that requested the
// strictest one, and 0 when it releases the last configuration that requests a limit. It calls the
// hook from the thread that loads or releases a configuration, which can be any thread, while the
// threads of the module allocate, and while it holds a process-wide lock that loading and unloading
// any module waits on, so the hook never calls back into Envoy. A limit at or above the current one
// is accepted, and 0 removes the limit. A stricter limit is rejected when the module reserves more
// than it once the idle credit of the calling thread returns to the pool, and the module then keeps
// its previous limit and Envoy fails the load. While a stricter limit lands, a reservation made
// under the previous limit can hold the reserved bytes above it for a moment, which can refuse an
// allocation that fits.
//
// A refused allocation runs the new handler as the default operator new does, and then throws
// std::bad_alloc, or returns nullptr from a `std::nothrow` form. An event hook that lets the
// exception escape fails as it does on any other exception, and the SDK logs the 1st, 2nd, 4th, 8th
// and later power of two std::bad_alloc that its hooks catch, and every std::bad_array_new_length.
// A refused allocation in a destructor, in a `noexcept` function or on a thread that the module
// owns terminates the process, so such code does not allocate, or allocates only with a
// `std::nothrow` form and checks for null, which the standard containers do not do. The first
// refusal under each accepted limit is logged, and an allocation that the new handler satisfies is
// not counted as refused.
//
// The usable size of every allocation is counted, since a delete is not always given the size.
// Memory that C libraries allocate with malloc, memory mapped with mmap, and memory that Envoy
// holds for the module are not counted.

// Marks a module that links this library, so that a lookup in the global scope tells whether such a
// module is there. A module that does not export it tracks nothing.
extern "C" void envoy_dynamic_module_cpp_memory_tracking();

// The dynamic section of the object that this library is linked into, which the linker defines.
extern "C" [[gnu::weak, gnu::visibility("hidden")]] Elf64_Dyn _DYNAMIC[];

namespace Envoy {
namespace DynamicModules {
namespace {

// The largest memory limit, which keeps the arithmetic of the counters within int64_t.
constexpr int64_t MaxLimitBytes = int64_t{1} << 62;

// The number of threads that count their allocations in a slot of their own.
constexpr size_t ThreadSlots = 256;
constexpr size_t UnassignedSlot = SIZE_MAX;
constexpr size_t NoSlot = SIZE_MAX - 1;

// The largest credit that a slot reserves from the pool at once.
constexpr int64_t CreditBatch = 64 << 10;

// A counter on a cache line of its own, so that threads counting in different slots never contend.
struct alignas(128) Counter {
  std::atomic<int64_t> value{0};
};

// The bytes allocated plus the credit held by the slots, which reservations keep within the limit.
constinit Counter reserved;
// Written only under limit_update_mutex.
constinit std::atomic<int64_t> limit{MaxLimitBytes};
constinit std::atomic<int64_t> batch{CreditBatch};
// The credit of each slot, reserved but not yet allocated.
constinit Counter credits[ThreadSlots];
constinit std::atomic<bool> slot_in_use[ThreadSlots];
constinit std::atomic<bool> limit_reached{false};
// Set by the first reservation, so that the module reports no memory before it counted any.
constinit std::atomic<bool> counted_allocation{false};
// On a cache line of its own, so that a flood of refusals does not slow down counting.
constinit Counter refused_allocations;
// Serializes the changes of the limit, which a refusal waits for. It is on a cache line of its own,
// so that the refusals that take it do not slow down counting.
struct alignas(128) LimitUpdateMutex {
  std::mutex value;
};
constinit LimitUpdateMutex limit_update_mutex;

// Has no destructor, so that reading it needs no initialization.
constinit thread_local size_t thread_slot = UnassignedSlot;

// The key whose destructor hands the slot of an exiting thread over to the next thread. A
// thread-local destructor would take the lock of the dynamic loader when it is registered, which a
// thread that loads a module holds while the module waits for another thread. Threads that exit
// after the module is closed still run the destructor, so a thread takes a slot only once the
// module has made itself impossible to unload, which module_pinned says. A module that failed to
// pin itself sets pin_failed, so that threads stop looking for a slot.
constinit std::atomic<bool> module_pinned{false};
constinit std::atomic<bool> pin_failed{false};
pthread_key_t slot_releaser_key;
bool slot_releaser_key_created = false;
constinit pthread_once_t slot_releaser_key_once = PTHREAD_ONCE_INIT;

// The credit of the slot goes back to the pool, so that an exited thread holds none against the
// limit. Only the owner writes the credit of its slot, and the slot stays in use until it is free,
// so nothing else touches it meanwhile. Later frees on the exiting thread count in the pool.
void releaseThreadSlot(void* slot_plus_one) {
  thread_slot = NoSlot;
  const size_t slot = reinterpret_cast<uintptr_t>(slot_plus_one) - 1;
  reserved.value.fetch_sub(credits[slot].value.exchange(0, std::memory_order_relaxed),
                           std::memory_order_relaxed);
  slot_in_use[slot].store(false, std::memory_order_release);
}

[[gnu::cold, gnu::noinline]] size_t acquireThreadSlot() {
  // A thread that allocates before the module is pinned counts in the pool and looks again at its
  // next allocation, while a thread that finds every slot taken does not look again.
  if (!module_pinned.load(std::memory_order_acquire)) {
    if (pin_failed.load(std::memory_order_relaxed)) {
      thread_slot = NoSlot;
    }
    return NoSlot;
  }
  thread_slot = NoSlot;
  pthread_once(&slot_releaser_key_once, [] {
    slot_releaser_key_created = pthread_key_create(&slot_releaser_key, releaseThreadSlot) == 0;
  });
  if (!slot_releaser_key_created) {
    return NoSlot;
  }
  for (size_t slot = 0; slot < ThreadSlots; ++slot) {
    bool in_use = false;
    if (!slot_in_use[slot].load(std::memory_order_relaxed) &&
        slot_in_use[slot].compare_exchange_strong(in_use, true, std::memory_order_acquire,
                                                  std::memory_order_relaxed)) {
      if (pthread_setspecific(slot_releaser_key, reinterpret_cast<void*>(slot + 1)) != 0) {
        slot_in_use[slot].store(false, std::memory_order_release);
        return NoSlot;
      }
      thread_slot = slot;
      return slot;
    }
  }
  return NoSlot;
}

// Returns the slot owned by the calling thread, or NoSlot.
inline size_t threadSlot() {
  const size_t slot = thread_slot;
  return slot != UnassignedSlot ? slot : acquireThreadSlot();
}

// The credit that a slot reserves at once under the given limit, a small fraction of the limit so
// that the credit idle in the slots matters little.
int64_t creditBatch(int64_t limit_bytes) {
  return std::clamp<int64_t>(limit_bytes / 8192, 1 << 10, CreditBatch);
}

// Writes the bytes that the limit is checked against and the refused allocations to usage, or
// returns false if no allocation was counted yet.
bool readMemoryUsage(envoy_dynamic_module_type_memory_usage& usage);

// Whether the module keeps itself loaded, reaches the operator new of this library and its own C++
// standard library and, as a shared object, is linked with -Wl,-Bsymbolic and exports the marker.
// Written once while the module loads, before Envoy calls any hook.
bool linkage_is_sound = false;

// Logs at load why the module tracks nothing.
void logTrackingOff(const char* message, size_t length) {
  envoy_dynamic_module_callback_log_v2(envoy_dynamic_module_type_log_level_Error,
                                       envoy_dynamic_module_type_module_buffer{message, length},
                                       envoy_dynamic_module_type_module_buffer{nullptr, 0}, 0);
}

#ifndef DF_1_PIE
#define DF_1_PIE 0x08000000
#endif

// Whether the library is linked into a shared object rather than an executable, which binds its own
// symbols first and is never unloaded. A position independent executable has the type of a shared
// object and is told apart by its flags.
bool inSharedObject(const Dl_info& own) {
  if (static_cast<const Elf64_Ehdr*>(own.dli_fbase)->e_type != ET_DYN) {
    return false;
  }
  for (const Elf64_Dyn* entry = &_DYNAMIC[0]; entry != nullptr && entry->d_tag != DT_NULL;
       ++entry) {
    if (entry->d_tag == DT_FLAGS_1 && (entry->d_un.d_val & DF_1_PIE) != 0) {
      return false;
    }
  }
  return true;
}

// Whether a shared object that the library is linked into lacks -Wl,-Bsymbolic. A shared object
// without a dynamic section lacks it.
bool lacksSymbolicBinding(const Dl_info& own) {
  if (!inSharedObject(own)) {
    return false;
  }
  for (const Elf64_Dyn* entry = &_DYNAMIC[0]; entry != nullptr && entry->d_tag != DT_NULL;
       ++entry) {
    if (entry->d_tag == DT_SYMBOLIC ||
        (entry->d_tag == DT_FLAGS && (entry->d_un.d_val & DF_SYMBOLIC) != 0)) {
      return false;
    }
  }
  return true;
}

// Keeps the shared object that own describes loaded for as long as the process runs, as
// -Wl,-z,nodelete would, so that a thread that exits after Envoy closes the module never runs
// unmapped code. Returns whether the object stays loaded.
bool pinModule(const Dl_info& own) {
  if (!inSharedObject(own)) {
    return true;
  }
  void* self = dlopen(own.dli_fname, RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE);
  if (self == nullptr) {
    return false;
  }
  dlclose(self);
  return true;
}

// Whether the shared object that own describes exports the marker, looked up by name through a
// handle to the object itself, which a module loaded by path finds while it loads.
bool exportsMarker(const Dl_info& own) {
  void* self = dlopen(own.dli_fname, RTLD_NOW | RTLD_NOLOAD);
  if (self == nullptr) {
    return false;
  }
  const bool exported = dlsym(self, "envoy_dynamic_module_cpp_memory_tracking") ==
                        reinterpret_cast<void*>(&envoy_dynamic_module_cpp_memory_tracking);
  dlclose(self);
  return exported;
}

[[gnu::constructor]] void checkLinkage() {
  Dl_info own;
  if (dladdr(reinterpret_cast<void*>(&readMemoryUsage), &own) == 0) {
    static constexpr char Message[] =
        "dynamic module memory tracking is off: the module could not find its own object, so it "
        "reports no memory usage and rejects every memory limit.";
    logTrackingOff(Message, sizeof(Message) - 1);
    pin_failed.store(true, std::memory_order_relaxed);
    return;
  }
  // First, so that a module that tracks nothing is safe to close as well.
  if (!pinModule(own)) {
    static constexpr char Message[] =
        "dynamic module memory tracking is off: the module could not keep itself loaded, so it "
        "reports no memory usage and rejects every memory limit.";
    logTrackingOff(Message, sizeof(Message) - 1);
    pin_failed.store(true, std::memory_order_relaxed);
    return;
  }
  module_pinned.store(true, std::memory_order_release);
  const auto in_module = [&own](void* function) {
    Dl_info used;
    return dladdr(function, &used) != 0 && used.dli_fbase == own.dli_fbase;
  };
  if (!in_module(reinterpret_cast<void*>(static_cast<void* (*)(size_t)>(&::operator new)))) {
    static constexpr char Message[] =
        "dynamic module memory tracking is off: the module reaches an operator new outside the "
        "memory tracking library, so it reports no memory usage and rejects every memory limit. "
        "Link the module with -Wl,-Bsymbolic.";
    logTrackingOff(Message, sizeof(Message) - 1);
    return;
  }
  // Code inside a C++ standard library outside the module, such as a shared one, allocates through
  // whichever operator new it binds to first, which can be Envoy's or another module's, so the
  // count would drift or cover the allocations of other modules.
  if (!in_module(reinterpret_cast<void*>(&std::get_new_handler))) {
    static constexpr char Message[] =
        "dynamic module memory tracking is off: the module reaches a C++ standard library outside "
        "itself, so it reports no memory usage and rejects every memory limit. Link the module "
        "with the C++ standard library statically.";
    logTrackingOff(Message, sizeof(Message) - 1);
    return;
  }
  // Without -Bsymbolic the virtual functions of the module can bind to the same instantiation in
  // Envoy or another module, and free through its operator delete.
  if (lacksSymbolicBinding(own)) {
    static constexpr char Message[] =
        "dynamic module memory tracking is off: the module is not linked with -Wl,-Bsymbolic, so "
        "it reports no memory usage and rejects every memory limit. Link the module with "
        "-Wl,-Bsymbolic.";
    logTrackingOff(Message, sizeof(Message) - 1);
    return;
  }
  // A version script can hide the marker, which the probe of a stricter limit then could not see
  // in the global scope. The marker is looked up by name in the module's own scope, since the
  // linker can fold the empty function into another exported one at the same address. An
  // executable, which this library is not meant for, is not checked.
  if (inSharedObject(own) && !exportsMarker(own)) {
    static constexpr char Message[] =
        "dynamic module memory tracking is off: the module does not export "
        "envoy_dynamic_module_cpp_memory_tracking, so it reports no memory usage and rejects every "
        "memory limit. Export the symbol from the module's version script.";
    logTrackingOff(Message, sizeof(Message) - 1);
    return;
  }
  linkage_is_sound = true;
}

bool readMemoryUsage(envoy_dynamic_module_type_memory_usage& usage) {
  if (!linkage_is_sound || !counted_allocation.load(std::memory_order_relaxed)) {
    return false;
  }
  usage.reserved_bytes =
      static_cast<uint64_t>(std::max<int64_t>(reserved.value.load(std::memory_order_relaxed), 0));
  usage.refused_allocations =
      static_cast<uint64_t>(refused_allocations.value.load(std::memory_order_relaxed));
  return true;
}

// Returns the credit of the calling thread to the pool, so that it does not count against a new
// limit. A free slot holds no credit, since a thread that exits returns its own.
void reclaimIdleCredit() {
  if (const size_t own_slot = thread_slot; own_slot < ThreadSlots) {
    reserved.value.fetch_sub(credits[own_slot].value.exchange(0, std::memory_order_relaxed),
                             std::memory_order_relaxed);
  }
}

// Applies an accepted limit. Called under limit_update_mutex.
void acceptLimit(int64_t new_limit) {
  batch.store(creditBatch(new_limit), std::memory_order_relaxed);
  // The first refusal under the new limit is logged.
  limit_reached.store(false, std::memory_order_relaxed);
}

// Whether a new limit could hold the allocations of other modules: the global scope holds a module
// that links this library, this one or another, whose operators and template instantiations the
// modules loaded after it bind. Every shared object that tracks its memory exports the marker, as
// checkLinkage requires. The library keeps every module that links it loaded, so such a module
// stays in the global scope for as long as the process runs. The global scope takes a module in
// only after its constructors ran, so this is checked when a limit is set rather than at load.
bool limitCouldHoldOtherModules() {
  void* program = dlopen(nullptr, RTLD_NOW | RTLD_NOLOAD);
  if (program == nullptr) {
    return true;
  }
  const bool global = dlsym(program, "envoy_dynamic_module_cpp_memory_tracking") != nullptr;
  dlclose(program);
  return global;
}

// Sets the limit, or removes it when limit_bytes is 0.
bool setLimit(uint64_t limit_bytes) {
  if (limit_bytes > static_cast<uint64_t>(MaxLimitBytes)) {
    return false;
  }
  const int64_t new_limit = limit_bytes == 0 ? MaxLimitBytes : static_cast<int64_t>(limit_bytes);
  // A stricter limit than the current one is rejected when it could hold the allocations of other
  // modules. A looser limit or a removal holds less, so it needs no probe. A module loaded globally
  // that depends on this one moves it into the global scope, and a limit it accepted before stays
  // in force then. The probe takes the loader lock, so it runs before limit_update_mutex, which a
  // thread that loads another module can wait on while it holds the loader lock.
  const bool probed = new_limit < limit.load(std::memory_order_seq_cst);
  if (probed && limitCouldHoldOtherModules()) {
    return false;
  }
  MEMORY_TRACKING_TEST_HOOK(AfterProbe);
  std::lock_guard<std::mutex> lock(limit_update_mutex.value);
  if (!linkage_is_sound) {
    return false;
  }
  // Envoy calls the hook under a lock of its own, so the limit does not change between the read
  // above and this lock. A limit that became stricter than the current one meanwhile skipped the
  // probe, so it is rejected.
  if (!probed && new_limit < limit.load(std::memory_order_relaxed)) {
    return false;
  }
  reclaimIdleCredit();
  // The reserved bytes stay within the current limit, apart from reservations that are given back,
  // so a limit at least as high needs no check.
  if (new_limit >= limit.load(std::memory_order_relaxed)) {
    limit.store(new_limit, std::memory_order_seq_cst);
    acceptLimit(new_limit);
    return true;
  }
  // The limit is stored before the reserved bytes are checked, so that a reservation made meanwhile
  // either sees the new limit or is seen by the check.
  const int64_t previous_limit = limit.exchange(new_limit, std::memory_order_seq_cst);
  MEMORY_TRACKING_TEST_HOOK(LimitStored);
  if (reserved.value.load(std::memory_order_seq_cst) > new_limit) {
    limit.store(previous_limit, std::memory_order_seq_cst);
    return false;
  }
  acceptLimit(new_limit);
  return true;
}

// Counts an allocation of the given bytes that the given limit refused and logs the first one under
// that limit, without allocating.
[[gnu::cold, gnu::noinline]] void recordRefusal(size_t bytes, int64_t limit_bytes) {
  // Without a limit, only an allocation larger than any limit is refused.
  if (limit_bytes == MaxLimitBytes) {
    return;
  }
  refused_allocations.value.fetch_add(1, std::memory_order_relaxed);
  if (limit_reached.load(std::memory_order_relaxed) ||
      limit_reached.exchange(true, std::memory_order_relaxed)) {
    return;
  }
  char message[160];
  const int length = std::snprintf(message, sizeof(message),
                                   "dynamic module reached its memory limit of %" PRId64
                                   " bytes and refused to allocate %zu bytes",
                                   limit_bytes, bytes);
  envoy_dynamic_module_callback_log_v2(
      envoy_dynamic_module_type_log_level_Error,
      envoy_dynamic_module_type_module_buffer{
          message, static_cast<size_t>(std::clamp<int>(length, 0, sizeof(message) - 1))},
      envoy_dynamic_module_type_module_buffer{nullptr, 0}, 0);
}

// Reserves the needed bytes and up to extra more within the limit and returns the bytes reserved,
// or returns nullopt and sets refusing_limit to the limit that refused them.
std::optional<int64_t> tryReserve(int64_t needed, int64_t extra, int64_t& refusing_limit) {
  int64_t current = reserved.value.load(std::memory_order_relaxed);
  while (true) {
    const int64_t limit_bytes = limit.load(std::memory_order_relaxed);
    const int64_t room = limit_bytes - current;
    if (room < needed) {
      refusing_limit = limit_bytes;
      return std::nullopt;
    }
    const int64_t take = std::min(needed + extra, room);
    MEMORY_TRACKING_TEST_HOOK(BeforeReservation);
    if (!reserved.value.compare_exchange_weak(current, current + take, std::memory_order_seq_cst,
                                              std::memory_order_relaxed)) {
      continue;
    }
    MEMORY_TRACKING_TEST_HOOK(AfterReservation);
    // A limit lowered while the reservation was made applies to it as well.
    if (current + take > limit.load(std::memory_order_seq_cst)) {
      current = reserved.value.fetch_sub(take, std::memory_order_relaxed) - take;
      continue;
    }
    return take;
  }
}

// Reserves the needed bytes and up to extra more within the limit and returns the bytes reserved,
// or returns nullopt and sets refusing_limit to the accepted limit that refused them.
[[gnu::cold, gnu::noinline]] std::optional<int64_t> reserve(int64_t needed, int64_t extra,
                                                            int64_t& refusing_limit) {
  std::optional<int64_t> take = tryReserve(needed, extra, refusing_limit);
  if (!take.has_value()) {
    MEMORY_TRACKING_TEST_HOOK(BeforeLockedRetry);
    // A limit being set is stored before it is checked and can still be rejected, so a refusal is
    // only final once no limit is being set.
    std::lock_guard<std::mutex> lock(limit_update_mutex.value);
    take = tryReserve(needed, extra, refusing_limit);
  }
  if (take.has_value() && !counted_allocation.load(std::memory_order_relaxed)) {
    counted_allocation.store(true, std::memory_order_relaxed);
  }
  return take;
}

inline bool charge(size_t slot, int64_t bytes, int64_t& refusing_limit) {
  if (slot >= ThreadSlots) {
    return reserve(bytes, 0, refusing_limit).has_value();
  }
  // Only the owning thread writes its credit, so the load and the store cannot lose an update.
  std::atomic<int64_t>& credit = credits[slot].value;
  const int64_t available = credit.load(std::memory_order_relaxed);
  if (available >= bytes) {
    credit.store(available - bytes, std::memory_order_relaxed);
    return true;
  }
  const std::optional<int64_t> reserved_bytes =
      reserve(bytes - available, batch.load(std::memory_order_relaxed), refusing_limit);
  if (!reserved_bytes.has_value()) {
    return false;
  }
  credit.store(available + *reserved_bytes - bytes, std::memory_order_relaxed);
  return true;
}

inline void uncharge(size_t slot, int64_t bytes) {
  if (slot >= ThreadSlots) {
    reserved.value.fetch_sub(bytes, std::memory_order_relaxed);
    return;
  }
  std::atomic<int64_t>& credit = credits[slot].value;
  const int64_t available = credit.load(std::memory_order_relaxed) + bytes;
  const int64_t batch_bytes = batch.load(std::memory_order_relaxed);
  if (available > 2 * batch_bytes) {
    // Return the credit beyond what the slot keeps to the pool, so that idle slots hold little of
    // it. The slot keeps a batch, so that small frees return credit about once per batch, or the
    // size just freed up to two batches, so that an allocation of that size can be made again from
    // it.
    const int64_t kept = std::clamp(bytes, batch_bytes, 2 * batch_bytes);
    credit.store(kept, std::memory_order_relaxed);
    reserved.value.fetch_sub(available - kept, std::memory_order_relaxed);
  } else {
    credit.store(available, std::memory_order_relaxed);
  }
}

// Allocates the given bytes if they fit within the limit, or returns nullptr and sets
// refusing_limit to the limit that refused them, or to 0 when malloc failed.
inline void* allocate(size_t size, size_t alignment, int64_t& refusing_limit) {
  refusing_limit = 0;
  if (size > static_cast<size_t>(MaxLimitBytes)) {
    refusing_limit = MaxLimitBytes;
    return nullptr;
  }
  const size_t slot = threadSlot();
  if (!charge(slot, static_cast<int64_t>(size), refusing_limit)) {
    return nullptr;
  }
  const size_t allocation_size = std::max<size_t>(size, 1);
  void* memory = nullptr;
  if (alignment > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
    if (posix_memalign(&memory, alignment, allocation_size) != 0) {
      memory = nullptr;
    }
  } else {
    memory = std::malloc(allocation_size);
  }
  if (memory == nullptr) {
    uncharge(slot, static_cast<int64_t>(size));
    refusing_limit = 0;
    return nullptr;
  }
  // The allocator rounds the size up, and the rounded size is what the module holds.
  const auto rounding = static_cast<int64_t>(malloc_usable_size(memory) - size);
  if (rounding > 0 && !charge(slot, rounding, refusing_limit)) {
    std::free(memory);
    uncharge(slot, static_cast<int64_t>(size));
    return nullptr;
  }
  return memory;
}

inline void deallocate(void* memory) {
  if (memory == nullptr) {
    return;
  }
  const auto usable_size = static_cast<int64_t>(malloc_usable_size(memory));
  std::free(memory);
  uncharge(threadSlot(), usable_size);
}

// Counts a final refusal by a limit, which refusing_limit names, or nothing when malloc failed.
inline void recordFinalRefusal(size_t size, int64_t refusing_limit) {
  if (refusing_limit != 0) {
    recordRefusal(size, refusing_limit);
  }
}

// Runs the new handler until the allocation succeeds, as the default operator new does, and counts
// the refusal when there is no handler left to run.
[[gnu::cold, gnu::noinline]] void* allocateWithNewHandler(size_t size, size_t alignment,
                                                          int64_t refusing_limit) {
  while (true) {
    const std::new_handler handler = std::get_new_handler();
    if (handler == nullptr) {
      recordFinalRefusal(size, refusing_limit);
      throw std::bad_alloc();
    }
    try {
      handler();
    } catch (...) {
      // A handler that throws ends the allocation, which is then refused.
      recordFinalRefusal(size, refusing_limit);
      throw;
    }
    if (void* memory = allocate(size, alignment, refusing_limit); memory != nullptr) {
      return memory;
    }
  }
}

inline void* allocateOrThrow(size_t size, size_t alignment) {
  int64_t refusing_limit = 0;
  void* memory = allocate(size, alignment, refusing_limit);
  return memory != nullptr ? memory : allocateWithNewHandler(size, alignment, refusing_limit);
}

void* allocateOrNull(size_t size, size_t alignment) noexcept {
  int64_t refusing_limit = 0;
  void* memory = allocate(size, alignment, refusing_limit);
  if (memory != nullptr) {
    return memory;
  }
  // Without a new handler a refusal is final, so it returns null without throwing.
  if (std::get_new_handler() == nullptr) {
    recordFinalRefusal(size, refusing_limit);
    return nullptr;
  }
  try {
    return allocateWithNewHandler(size, alignment, refusing_limit);
  } catch (...) {
    return nullptr;
  }
}

} // namespace
} // namespace DynamicModules
} // namespace Envoy

using Envoy::DynamicModules::allocateOrNull;
using Envoy::DynamicModules::allocateOrThrow;
using Envoy::DynamicModules::deallocate;

void* operator new(size_t size) { return allocateOrThrow(size, 0); }
void* operator new[](size_t size) { return allocateOrThrow(size, 0); }
void* operator new(size_t size, const std::nothrow_t&) noexcept { return allocateOrNull(size, 0); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept {
  return allocateOrNull(size, 0);
}
void* operator new(size_t size, std::align_val_t alignment) {
  return allocateOrThrow(size, static_cast<size_t>(alignment));
}
void* operator new[](size_t size, std::align_val_t alignment) {
  return allocateOrThrow(size, static_cast<size_t>(alignment));
}
void* operator new(size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  return allocateOrNull(size, static_cast<size_t>(alignment));
}
void* operator new[](size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
  return allocateOrNull(size, static_cast<size_t>(alignment));
}

void operator delete(void* memory) noexcept { deallocate(memory); }
void operator delete[](void* memory) noexcept { deallocate(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { deallocate(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { deallocate(memory); }
void operator delete(void* memory, size_t) noexcept { deallocate(memory); }
void operator delete[](void* memory, size_t) noexcept { deallocate(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { deallocate(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { deallocate(memory); }
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
  deallocate(memory);
}
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept {
  deallocate(memory);
}
void operator delete(void* memory, size_t, std::align_val_t) noexcept { deallocate(memory); }
void operator delete[](void* memory, size_t, std::align_val_t) noexcept { deallocate(memory); }

extern "C" {

void envoy_dynamic_module_cpp_memory_tracking() {}

bool envoy_dynamic_module_on_program_get_memory_usage(
    envoy_dynamic_module_type_memory_usage* usage) {
  return Envoy::DynamicModules::readMemoryUsage(*usage);
}

bool envoy_dynamic_module_on_program_set_memory_limit(uint64_t limit_bytes) {
  return Envoy::DynamicModules::setLimit(limit_bytes);
}
}
