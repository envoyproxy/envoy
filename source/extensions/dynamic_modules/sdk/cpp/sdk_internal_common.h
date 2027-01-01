#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <type_traits>
#include <utility>

#include "source/extensions/dynamic_modules/abi/abi.h"

#include "sdk.h"

namespace Envoy {
namespace DynamicModules {

// HeaderView is cast to and from the ABI header structs in place, which avoids copying the headers
// into a second array, so it must keep the layout of those structs.
static_assert(std::is_standard_layout_v<HeaderView>);
static_assert(sizeof(HeaderView) == sizeof(envoy_dynamic_module_type_envoy_http_header));
static_assert(alignof(HeaderView) == alignof(envoy_dynamic_module_type_envoy_http_header));
static_assert(sizeof(HeaderView) == sizeof(envoy_dynamic_module_type_module_http_header));
static_assert(alignof(HeaderView) == alignof(envoy_dynamic_module_type_module_http_header));
// The member order is checked where the compiler can, since it does not change the size.
#if defined(__has_builtin)
#if __has_builtin(__is_layout_compatible)
static_assert(__is_layout_compatible(HeaderView, envoy_dynamic_module_type_envoy_http_header));
static_assert(__is_layout_compatible(HeaderView, envoy_dynamic_module_type_module_http_header));
#endif
#endif

// Logs an exception caught at the ABI boundary at error level so a failure inside a module hook
// stays visible. The exception can be a refused allocation, so the message is formatted on the
// stack, and a message too long for it in memory from malloc, which a memory limit does not count.
// The message is truncated only when malloc fails too.
inline void logAbiException(const char* function_name, const char* what) {
  const auto format = [function_name, what](char* buffer, size_t size) {
    return std::snprintf(buffer, size, "%s: caught exception at the ABI boundary: %s",
                         function_name, what);
  };
  char stack_message[512];
  const int length = format(stack_message, sizeof(stack_message));
  const char* message = stack_message;
  size_t message_length =
      static_cast<size_t>(std::clamp<int>(length, 0, sizeof(stack_message) - 1));
  std::unique_ptr<char, decltype(&std::free)> long_message(nullptr, &std::free);
  if (length >= static_cast<int>(sizeof(stack_message))) {
    long_message.reset(static_cast<char*>(std::malloc(static_cast<size_t>(length) + 1)));
    if (long_message != nullptr) {
      format(long_message.get(), static_cast<size_t>(length) + 1);
      message = long_message.get();
      message_length = static_cast<size_t>(length);
    }
  }
  envoy_dynamic_module_callback_log_v2(
      envoy_dynamic_module_type_log_level_Error,
      envoy_dynamic_module_type_module_buffer{message, message_length},
      envoy_dynamic_module_type_module_buffer{nullptr, 0}, 0);
}

// Whether to log the std::bad_alloc that a hook just threw, which is a refused allocation when the
// module is at its memory limit. Such a module can fail a hook on every request, so only the first,
// the second, the fourth and so on are logged, while the module's memory statistics count every
// refusal. A std::bad_array_new_length is a bug in the module, so the barriers log each one. The
// count is hidden, so that each module keeps its own rather than sharing the first copy that the
// dynamic linker finds.
[[gnu::visibility("hidden")]] inline bool shouldLogRefusedAllocation() {
  static std::atomic<uint64_t> refused{0};
  const uint64_t count = refused.fetch_add(1, std::memory_order_relaxed) + 1;
  return (count & (count - 1)) == 0;
}

// Runs a module hook body and returns fail_closed if it throws, so a module exception never crosses
// the C ABI boundary and aborts the process. This mirrors the Rust SDK panic barrier. The return
// type is taken from the body, so fail_closed only needs to be convertible to it.
template <class Fail, class Body>
auto failClosed(const char* function_name, Fail&& fail_closed, Body&& body) noexcept
    -> decltype(body()) {
  try {
    return body();
  } catch (const std::bad_array_new_length& e) {
    logAbiException(function_name, e.what());
  } catch (const std::bad_alloc& e) {
    if (shouldLogRefusedAllocation()) {
      logAbiException(function_name, e.what());
    }
  } catch (const std::exception& e) {
    logAbiException(function_name, e.what());
  } catch (...) {
    logAbiException(function_name, "unknown exception");
  }
  return static_cast<decltype(body())>(std::forward<Fail>(fail_closed));
}

// The void returning counterpart of failClosed.
template <class Body> void failClosedVoid(const char* function_name, Body&& body) noexcept {
  try {
    body();
  } catch (const std::bad_array_new_length& e) {
    logAbiException(function_name, e.what());
  } catch (const std::bad_alloc& e) {
    if (shouldLogRefusedAllocation()) {
      logAbiException(function_name, e.what());
    }
  } catch (const std::exception& e) {
    logAbiException(function_name, e.what());
  } catch (...) {
    logAbiException(function_name, "unknown exception");
  }
}

/**
 * Implements the CommonHandle process-wide callbacks against the C ABI, as a mixin over the
 * handle interface being implemented. Each concrete config handle derives from
 * CommonHandleImpl<ItsInterface> and so gains all of them without restating any.
 *
 * @tparam Base the config handle interface to implement, which must derive from CommonHandle.
 */
template <class Base> class CommonHandleImpl : public Base {
public:
  bool getRuntimeBool(std::string_view key, bool default_value) override {
    return envoy_dynamic_module_callback_get_runtime_bool(
        envoy_dynamic_module_type_module_buffer{key.data(), key.size()}, default_value);
  }

  uint64_t getRuntimeInt(std::string_view key, uint64_t default_value) override {
    return envoy_dynamic_module_callback_get_runtime_int(
        envoy_dynamic_module_type_module_buffer{key.data(), key.size()}, default_value);
  }

  double getRuntimeNumber(std::string_view key, double default_value) override {
    return envoy_dynamic_module_callback_get_runtime_number(
        envoy_dynamic_module_type_module_buffer{key.data(), key.size()}, default_value);
  }
};

/**
 * Generic Scheduler implementation backed by a host-managed event dispatcher.
 *
 * All host-side scheduler pointer types are typedef void*, so the three ABI functions are
 * passed as non-type template parameters and called with plain void* arguments.
 *
 * @tparam NewFn    ABI function that allocates the native scheduler: void*(void* host_ptr)
 * @tparam CommitFn ABI function that enqueues a task_id on the worker thread:
 *                  void(void* scheduler_ptr, uint64_t task_id)
 * @tparam DeleteFn ABI function that destroys the native scheduler: void(void* scheduler_ptr)
 */
template <void* (*NewFn)(void*), void (*CommitFn)(void*, uint64_t), void (*DeleteFn)(void*)>
class SchedulerImplBase
    : public Scheduler,
      public std::enable_shared_from_this<SchedulerImplBase<NewFn, CommitFn, DeleteFn>> {
public:
  explicit SchedulerImplBase(void* host_ptr) : scheduler_ptr_(NewFn(host_ptr)) {}

  void schedule(std::function<void()> func) override {
    // Once the task is stored, another thread can run or drop it before the commit below returns.
    // The task can hold the last reference to this scheduler, so keep one until then.
    const auto self = this->weak_from_this().lock();
    uint64_t task_id = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_) {
        return;
      }
      task_id = next_task_id_++;
      tasks_[task_id] = std::move(func);
    }
    CommitFn(scheduler_ptr_, task_id);
  }

  void onScheduled(uint64_t task_id) {
    std::function<void()> func;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = tasks_.find(task_id);
      if (it != tasks_.end()) {
        func = std::move(it->second);
        tasks_.erase(it);
      }
    }
    if (func) {
      func();
    }
  }

  // Drops the tasks that have not run and makes schedule() drop later ones. A task can hold this
  // scheduler, which would then never be destroyed, so the handle that owns the scheduler must call
  // this once Envoy can no longer run a task.
  void close() {
    // Destroyed after the lock is released, since a destructor of the module can call schedule().
    std::map<uint64_t, std::function<void()>> dropped_tasks;
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    dropped_tasks.swap(tasks_);
  }

  ~SchedulerImplBase() override { DeleteFn(scheduler_ptr_); }

private:
  void* scheduler_ptr_{};
  std::mutex mutex_;
  bool closed_{false};
  uint64_t next_task_id_{1}; // 0 is reserved.
  std::map<uint64_t, std::function<void()>> tasks_;
};

/**
 * Owns the scheduler that a handle creates on first use, and closes it once Envoy can no longer run
 * its tasks.
 * @tparam Impl the SchedulerImplBase of the handle.
 */
template <class Impl> class LazyScheduler {
public:
  ~LazyScheduler() { close(); }

  std::shared_ptr<Scheduler> get(void* host_ptr) {
    if (scheduler_ == nullptr) {
      scheduler_ = std::make_shared<Impl>(host_ptr);
    }
    return scheduler_;
  }

  void onScheduled(uint64_t task_id) {
    if (scheduler_ != nullptr) {
      scheduler_->onScheduled(task_id);
    }
  }

  // Destroys the filter or factory that uses the scheduler. Its tasks are dropped first, since what
  // they captured can refer to it. Its destructor can still get the scheduler, or create it, and a
  // scheduler created there is closed when this object is destroyed.
  template <class User> void closeAndDestroy(std::unique_ptr<User>& user) {
    close();
    user.reset();
  }

private:
  void close() {
    if (scheduler_ != nullptr) {
      scheduler_->close();
    }
  }

  std::shared_ptr<Impl> scheduler_;
};

/**
 * Implements LoadShedPoint against the C ABI.
 */
class LoadShedPointImpl : public LoadShedPoint {
public:
  explicit LoadShedPointImpl(envoy_dynamic_module_type_load_shed_point_envoy_ptr load_shed_point)
      : load_shed_point_(load_shed_point) {}

  bool shouldShedLoad() override {
    return envoy_dynamic_module_callback_load_shed_point_should_shed_load(load_shed_point_);
  }

private:
  envoy_dynamic_module_type_load_shed_point_envoy_ptr load_shed_point_;
};

/**
 * Wraps a load shed point that a get_load_shed_point callback returned.
 * @param load_shed_point The load shed point, which is null when there is none.
 * @return The load shed point, or nullptr if there is none.
 */
inline std::unique_ptr<LoadShedPoint>
newLoadShedPoint(envoy_dynamic_module_type_load_shed_point_envoy_ptr load_shed_point) {
  if (load_shed_point == nullptr) {
    return nullptr;
  }
  return std::make_unique<LoadShedPointImpl>(load_shed_point);
}

} // namespace DynamicModules
} // namespace Envoy
