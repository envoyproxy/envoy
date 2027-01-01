Fixed a leak in the C++ SDK, which kept a header formatter configuration or an early header mutation
allocated when its ``onDestroy()`` threw. The SDK now frees it anyway.
