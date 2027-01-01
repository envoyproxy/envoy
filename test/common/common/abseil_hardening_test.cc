#include "absl/base/macros.h"
#include "gtest/gtest.h"

namespace Envoy {
namespace {

// A debug build evaluates both expressions even without the hardened configuration.
TEST(AbseilHardeningTest, ReleaseChecksAreEnabled) {
#ifndef NDEBUG
  FAIL() << "Run this test with -c opt";
#else
  bool checked = false;
  bool slow_checked = false;
  ABSL_HARDENING_ASSERT([&checked]() {
    checked = true;
    return true;
  }());
  ABSL_HARDENING_ASSERT_SLOW([&slow_checked]() {
    slow_checked = true;
    return true;
  }());
  EXPECT_TRUE(checked);
  EXPECT_TRUE(slow_checked);
#endif
}

} // namespace
} // namespace Envoy
