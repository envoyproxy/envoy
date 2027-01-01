// Compiled with Clang's -verify: the build fails if an expected warning goes missing, or if code
// that tests the header gets one.

#include "envoy/http/header_map.h"

namespace Envoy {
namespace Http {

using Handle = CustomInlineHeaderRegistry::Handle<RequestHeaderMap::header_map_type>;

void use(const HeaderEntry&);

namespace {

[[maybe_unused]] void tested(const RequestHeaderMap& headers) {
  if (const auto host = headers.Host(); host != nullptr && !host->value().empty()) {
    use(*host);
  }
  const auto path = headers.Path();
  if (!path) {
    return;
  }
  use(*path);
}

[[maybe_unused]] void untested(const RequestHeaderMap& headers, Handle handle) {
  // expected-warning@+1 {{invalid invocation of method 'operator->' on a temporary object}}
  headers.Path()->value();
  // expected-warning@+1 {{invalid invocation of method 'operator*' on a temporary object}}
  use(*headers.getInline(handle));
  // expected-warning@+1 {{invalid invocation of method 'operator const}}
  [[maybe_unused]] const HeaderEntry* pointer = headers.Path();
}

[[maybe_unused]] void testedWrongly(const RequestHeaderMap& headers) {
  if (headers.Path() != nullptr) {
    // expected-warning@+1 {{invalid invocation of method 'operator*' on a temporary object}}
    use(*headers.Path());
  }
  const auto path = headers.Path();
  if (path == nullptr) {
    // expected-warning@+1 {{invalid invocation of method 'operator*' on object 'path'}}
    use(*path);
  }
}

} // namespace
} // namespace Http
} // namespace Envoy
