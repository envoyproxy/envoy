// NOLINT(namespace-envoy)
#include <new>

// Calls operator new and delete directly, which the compiler may not elide as it may a new
// expression, so that the static C++ standard library puts its operator new and delete into this
// object, as it does into a module that does not link the memory tracking library.
extern "C" void allocateThroughEveryOperator() { ::operator delete(::operator new(sizeof(int))); }
