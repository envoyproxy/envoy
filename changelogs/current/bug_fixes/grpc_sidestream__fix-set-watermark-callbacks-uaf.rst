Fixed a use-after-free in ``Grpc::AsyncStreamImpl`` when watermark callbacks were registered via
``setWatermarkCallbacks()`` after stream creation and later unregistered via
``removeWatermarkCallbacks()``, ``waitForRemoteCloseAndDelete()``, or stream cleanup.
