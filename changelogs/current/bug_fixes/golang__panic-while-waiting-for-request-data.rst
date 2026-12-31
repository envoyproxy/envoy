Fixed the Go HTTP filter waiting for another callback before sending a ``500`` local reply when a
goroutine recovered a panic while the decoder was waiting for request body data. With no further
data, the stream could previously remain open until it timed out.
