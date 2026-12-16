Changed the Rust SDK's ``CatchUnwind`` wrapper of a dynamic modules HTTP filter to reset the stream
after a panic in the filter's HTTP callout stream complete or reset hook, or in a downstream
watermark hook. It used to only mark the filter failed there and rely on a later hook that returns
a status, such as the request body or response headers hook, to fail the stream, and a stream that
runs no such hook, such as one whose filter waits for a callout stream after the whole request
arrived, stayed open until a timeout. The reset runs from the next scheduled event of the filter,
so it does not run from inside the hook that panicked. A hook that returns a status and runs a
nested hook that panics and resets the stream or schedules a reset now sends the 500 response or
resets the stream itself, rather than returning the filter's own status. The reset needs the
wrapper's own scheduled event, so the wrapper must be the filter that Envoy calls rather than a
part of another filter.
