package shared

// CommonHandle exposes the host callbacks that are process-wide rather than tied to any single
// Envoy object. It is embedded into the per-extension config handles instead of being reached
// through a package-level global, so that these methods are only in scope where the host can
// actually service them, and so that a test can supply them through the same generated mock it
// already uses for the rest of the handle.
//
// The GetRuntime methods read from the Envoy runtime: the layered key/value configuration described by
// the layered_runtime bootstrap option, including RTDS layers and values set through the admin
// /runtime_modify endpoint.
//
// Acquire GetRuntime during configuration creation and retain the handle for live worker reads.
// The legacy GetRuntimeBool/Int/Number methods use a main-thread-only server context and return
// their defaults on workers.
type CommonHandle interface {
	// GetRuntime acquires a borrowed runtime during config creation on the main thread.
	// Retain it in the config for live worker reads. Returns nil without a server context.
	GetRuntime() Runtime

	// GetServerConcurrency returns the configured number of worker threads, excluding
	// the main thread. Call it on the main thread while the server context is available.
	GetServerConcurrency() uint32

	// GetRuntimeBool reads a runtime value as a boolean, returning defaultValue when the key does
	// not exist or the stored value is not a boolean.
	//
	// Deprecated: use GetRuntime and Runtime.GetBool; retained until at least Envoy 1.45.0.
	GetRuntimeBool(key string, defaultValue bool) bool

	// GetRuntimeInt reads a runtime value as an unsigned integer, returning defaultValue when the
	// key does not exist or the stored value is not an integer.
	//
	// Envoy stores every numeric runtime value as a double, so this conversion is lossy at both
	// ends: a value above 2^53 is rounded to the nearest representable value and a fractional value
	// is truncated toward zero, and in both cases the converted value is returned rather than
	// defaultValue. Only a negative value, or one beyond the range of a uint64, yields
	// defaultValue. Use GetRuntimeNumber to read the value without either conversion.
	//
	// Deprecated: use GetRuntime and Runtime.GetInt; retained until at least Envoy 1.45.0.
	GetRuntimeInt(key string, defaultValue uint64) uint64

	// GetRuntimeNumber reads a runtime value as a float64, returning defaultValue when the key does
	// not exist or the stored value is not a number.
	//
	// This is the lossless counterpart to GetRuntimeInt: it returns the value exactly as Envoy
	// stores it, so it neither rounds nor truncates, and it reads negative values, which
	// GetRuntimeInt answers with its default.
	//
	// Deprecated: use GetRuntime and Runtime.GetNumber; retained until at least Envoy 1.45.0.
	GetRuntimeNumber(key string, defaultValue float64) float64
}

// Runtime is a borrowed loader for the owning server's main and worker threads. Its values follow
// RTDS and admin updates as Envoy delivers new snapshots. Do not call it from a goroutine started
// by the module or after server shutdown. GetString returns an owned copy, or false for a missing key.
// Numeric conversions are the same as CommonHandle's legacy runtime getters.
type Runtime interface {
	GetBool(key string, defaultValue bool) bool
	GetInt(key string, defaultValue uint64) uint64
	GetNumber(key string, defaultValue float64) float64
	GetString(key string) (string, bool)
}
