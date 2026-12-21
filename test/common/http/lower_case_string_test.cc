#include <sstream>
#include <string>
#include <utility>

#include "envoy/http/lower_case_string.h"

#include "gtest/gtest.h"

namespace Envoy {
namespace Http {
namespace {

TEST(ValidHeaderStringTest, RejectsIllegalCharacters) {
  EXPECT_TRUE(validHeaderString(""));
  EXPECT_TRUE(validHeaderString("content-type"));
  EXPECT_FALSE(validHeaderString(absl::string_view("a\0b", 3)));
  EXPECT_FALSE(validHeaderString("a\rb"));
  EXPECT_FALSE(validHeaderString("a\nb"));
}

TEST(LowerCaseStringTest, BasicOperations) {
  LowerCaseString mixed("Content-Type");
  EXPECT_EQ("content-type", mixed.get());

  absl::string_view view = mixed;
  EXPECT_EQ("content-type", view);

  LowerCaseString copied(mixed);
  EXPECT_EQ(copied, mixed);

  LowerCaseString assigned("OTHER");
  assigned = mixed;
  EXPECT_EQ(assigned, mixed);

  LowerCaseString moved(std::move(copied));
  EXPECT_EQ("content-type", moved.get());

  LowerCaseString move_assigned("ANOTHER");
  move_assigned = std::move(moved);
  EXPECT_EQ("content-type", move_assigned.get());

  LowerCaseString alpha("alpha");
  LowerCaseString beta("beta");
  EXPECT_TRUE(alpha < beta);
  EXPECT_TRUE(alpha != beta);
  EXPECT_FALSE(alpha == beta);

  std::ostringstream os;
  os << alpha;
  EXPECT_EQ("alpha", os.str());
}

} // namespace
} // namespace Http
} // namespace Envoy
