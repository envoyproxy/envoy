Fixed a use-after-free in the Go HTTP filter when a goroutine called back into Envoy, for example
to continue the filter chain, while the stream was being destroyed on the worker thread. The filter
looked up the dispatcher through the stream's filter callbacks, which could already be freed, and
nothing stopped the stream from being destroyed between the filter's destroy check and its post to
the worker thread.
