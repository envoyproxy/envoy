#include "source/common/http/http1/header_formatter.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Http {
namespace Http1 {
TEST(ProperCaseHeaderKeyFormatterTest, Formatting) {
  ProperCaseHeaderKeyFormatter formatter;

  const std::string downcased = "content-type";
  EXPECT_EQ(formatter.format(downcased), "Content-Type");

  const std::string special_characters = "a!d#sa-lo";
  EXPECT_EQ(formatter.format(special_characters), "A!D#Sa-Lo");

  const std::string empty;
  EXPECT_EQ(formatter.format(empty), "");

  const std::string single_character = "a";
  EXPECT_EQ(formatter.format(single_character), "A");

  // Bytes >= 0x80 are never letters or digits, regardless of the platform's ctype tables
  // for negative char values: they are passed through and they reset capitalization.
  const std::string high_bytes = "x\x85y-z";
  EXPECT_EQ(formatter.format(high_bytes), "X\x85Y-Z");
}
} // namespace Http1
} // namespace Http
} // namespace Envoy
