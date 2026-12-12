Changed the Rust SDK's ``CatchUnwind`` wrapper of a dynamic modules HTTP filter to reset the stream
after a panic in the filter's HTTP callout stream complete or reset hook, or in a downstream
watermark hook. It used to only mark the filter failed there and rely on a later hook that returns
a status, such as the response headers, body or trailers hook, to fail the stream, which a
configuration that skips those hooks never runs. The reset runs from the next scheduled event of
the filter, so it does not run from inside the hook that panicked.
