Changed the C++ SDK of the dynamic modules HTTP filter to stop the filter and end the stream after
one of its request, response or asynchronous hooks throws. The SDK used to log the exception, return
a stop status and keep calling the filter, so a later body hook that returned ``Continue`` released
the request headers that the hook that threw had stopped, and a request with no body waited for the
stream idle timeout. An exception in a request hook now sends a 500 response with the response code
details ``dynamic_module_filter_exception``, or resets the stream if the response headers have
already gone out, unless the filter sent its own local reply. An exception in a response hook or an
asynchronous hook resets the stream. The filter is not called again after that, apart from
``onDestroy``, so a module that continued to serve a stream after a caught exception in one of those
hooks no longer does. A failed filter can also no longer continue or recreate the stream, or send a
response, so one that fails inside its own watermark hook cannot release the stream from the rest of
that hook. An exception in a notification hook, such as a watermark or the local reply hook, is only
logged, as before. A hook that throws inside a watermark hook of one of the module's own filters
ends the stream from a scheduled event, and one inside the local reply hook of another filter's
reply resets the stream.
