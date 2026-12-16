Fixed a leak in the C++ SDK, which kept an HTTP, network or listener filter, a network or listener
filter configuration, a header formatter configuration or an early header mutation allocated when
its ``onDestroy()`` threw. The SDK now frees it anyway.
