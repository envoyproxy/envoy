// NOLINT(namespace-envoy)
#include <cstddef>
#include <cstdlib>
#include <new>

// Exports operator new and operator new[] and none of the other forms, as a module linked with a
// static libstdc++ exports only the forms it uses, so that a module loaded globally after it is
// still the one that the other forms of later modules reach.
void* operator new(size_t size) {
  void* memory = std::malloc(size == 0 ? 1 : size);
  if (memory == nullptr) {
    std::abort();
  }
  return memory;
}

void* operator new[](size_t size) { return ::operator new(size); }
