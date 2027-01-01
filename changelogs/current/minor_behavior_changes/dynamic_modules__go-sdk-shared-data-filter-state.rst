Changed the Go SDK of the dynamic modules HTTP filter to keep the data of ``SetData`` and
``GetData`` in the stream's filter state, for a module rebuilt against the SDK. ``SetData`` wrote
the address of each value as a decimal string into the stream's dynamic metadata under the
``composer.shared_data`` namespace, where access loggers and other filters read it, and ``GetData``
looked the value up by whatever address that metadata key named, which any filter on the stream
could write. The data no longer appears in the dynamic metadata, is found only by the Go module that
set it, and is released with the stream's filter state, so ``GetData`` still returns it after
``OnStreamComplete`` and a value that implements ``FilterStateObjectDestroyer`` has
``OnFilterStateObjectDestroy`` called.
