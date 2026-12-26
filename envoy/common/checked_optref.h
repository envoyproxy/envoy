#pragma once

#include <cstddef>

namespace Envoy {

// In Clang's terms (-Wconsumed) a value that was tested and is there is "unconsumed".
#if __has_cpp_attribute(clang::consumable)
#define CHECKED_OPTREF_CLASS [[clang::consumable(unknown)]]
#define CHECKED_OPTREF_STARTS_UNTESTED [[clang::return_typestate(unknown)]]
#define CHECKED_OPTREF_NEEDS_TEST [[clang::callable_when("unconsumed")]]
#define CHECKED_OPTREF_TRUE_IF_PRESENT [[clang::test_typestate(unconsumed)]]
#define CHECKED_OPTREF_TRUE_IF_MISSING [[clang::test_typestate(consumed)]]
#else
#define CHECKED_OPTREF_CLASS
#define CHECKED_OPTREF_STARTS_UNTESTED
#define CHECKED_OPTREF_NEEDS_TEST
#define CHECKED_OPTREF_TRUE_IF_PRESENT
#define CHECKED_OPTREF_TRUE_IF_MISSING
#endif

/**
 * An optional reference, like OptRef, that has to be tested before it is used. With -Wconsumed
 * (bazel/envoy_internal.bzl has the list of packages) a use without a test doesn't compile:
 *
 *   headers.Path()->value(); // Error.
 *
 *   const auto path = headers.Path();
 *   if (path != nullptr) {
 *     path->value(); // Fine.
 *   }
 *
 * Test and use the same variable, because each call is a new lookup. An ASSERT only counts as a
 * test in debug builds, and `?:` isn't understood. Class members, `const auto&` and lambda captures
 * aren't checked.
 */
template <class T> class CHECKED_OPTREF_CLASS CheckedOptRef {
public:
  CHECKED_OPTREF_STARTS_UNTESTED CheckedOptRef(T* ptr) : ptr_(ptr) {}

  CHECKED_OPTREF_TRUE_IF_PRESENT bool has_value() const { return ptr_ != nullptr; }
  CHECKED_OPTREF_TRUE_IF_PRESENT explicit operator bool() const { return ptr_ != nullptr; }
  CHECKED_OPTREF_TRUE_IF_PRESENT bool operator!=(std::nullptr_t) const { return ptr_ != nullptr; }
  CHECKED_OPTREF_TRUE_IF_MISSING bool operator==(std::nullptr_t) const { return ptr_ == nullptr; }

  CHECKED_OPTREF_NEEDS_TEST T* operator->() const { return ptr_; }
  CHECKED_OPTREF_NEEDS_TEST T& operator*() const { return *ptr_; }
  // Keeps `const HeaderEntry* path = headers.Path();` compiling where the warning is off.
  CHECKED_OPTREF_NEEDS_TEST operator T*() const { return ptr_; }

private:
  T* ptr_;
};

#undef CHECKED_OPTREF_CLASS
#undef CHECKED_OPTREF_STARTS_UNTESTED
#undef CHECKED_OPTREF_NEEDS_TEST
#undef CHECKED_OPTREF_TRUE_IF_PRESENT
#undef CHECKED_OPTREF_TRUE_IF_MISSING

} // namespace Envoy
