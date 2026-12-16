// NOLINT(namespace-envoy)
#include <new>

// Allocates through operator new, so that the static C++ standard library puts every operator new
// and delete form into this object, as it does into a module that does not link the memory
// tracking library, which Envoy can unload.
extern "C" void allocateThroughEveryOperator() { delete new int(0); }
