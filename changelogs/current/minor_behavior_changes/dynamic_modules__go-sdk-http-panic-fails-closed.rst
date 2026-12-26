Changed the Go SDK of the dynamic modules HTTP filter to stop the filter and end the stream after
one of its request, response or asynchronous hooks panics, as the Rust and C++ SDKs do. The SDK used
to log the panic and keep calling the filter, and a request or response hook that panicked also
returned a stop status. So a later body hook that returned the default ``Continue`` released the
headers that the panicking hook had stopped, and a request with no body waited for the stream idle
timeout. A panic in a request hook now sends a 500 response with the response code details
``dynamic_module_filter_panic``, or resets the stream if the response headers have already gone out,
unless the filter sent its own local reply. A panic in a response hook or an asynchronous hook
resets the stream. The filter is not called again after that, apart from ``OnDestroy``, so a module
that continued to serve a stream after a recovered panic in one of those hooks no longer does. A
failed filter can also no longer continue or recreate the stream, or send a response. A panic in a
notification hook, such as a watermark or the local reply hook, is only logged, as before. A panic
in ``OnDestroy`` no longer leaks the filter. The change takes effect when a module is rebuilt
against this SDK.
