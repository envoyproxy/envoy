// NOLINT(namespace-envoy)
#include <cstdint>
#include <memory>
#include <string>

// Makes and releases shared strings, whose control blocks the module frees through their virtual
// functions, so that the counts of the module show which vtable those calls reached.
extern "C" void churnSharedStrings(uint64_t count) {
  for (uint64_t i = 0; i < count; ++i) {
    auto value = std::make_shared<std::string>(64, 'x');
    value.reset();
  }
}
