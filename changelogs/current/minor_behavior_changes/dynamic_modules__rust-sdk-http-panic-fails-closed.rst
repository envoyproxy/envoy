Changed the Rust SDK of the dynamic modules HTTP filter to stop the filter and end the stream after
one of its request, response or asynchronous hooks panics. The SDK used to log the panic, return a
stop status and keep calling the filter, so a later body hook that returned the default
``Continue`` released the request headers that the panicking hook had stopped, and a request with no
body waited for the stream idle timeout. A panic in a request hook now sends a 500 response, unless
a local reply was already sent for the stream, and a panic in a response hook or an asynchronous
hook resets the stream. The filter is not called again after that, its cleanup hooks included, so a
module that continued to serve a stream after a caught panic in one of those hooks no longer does.
A panic in a notification hook, such as a watermark or the local reply hook, is only logged, as
before.
The 500 that ``CatchUnwind`` sends after a request hook panics now carries the response code details
``dynamic_module_filter_panic``, where it carried ``dynamic_module``.
