Fixed a use-after-free in ``Grpc::AsyncStreamImpl`` when watermark callbacks were registered via
``setWatermarkCallbacks()`` after stream creation or when the stream owner destroyed its
watermark callbacks during ``onRemoteClose()``.
