#include "source/common/http/http1/header_formatter.h"

#include <string>

#include "absl/strings/ascii.h"

namespace Envoy {
namespace Http {
namespace Http1 {
std::string ProperCaseHeaderKeyFormatter::format(absl::string_view key) const {
  auto copy = std::string(key);

  bool should_capitalize = true;
  for (char& c : copy) {
    if (should_capitalize && absl::ascii_isalpha(c)) {
      c = static_cast<char>(absl::ascii_toupper(c));
    }

    should_capitalize = !absl::ascii_isalpha(c) && !absl::ascii_isdigit(c);
  }

  return copy;
}
} // namespace Http1
} // namespace Http
} // namespace Envoy
