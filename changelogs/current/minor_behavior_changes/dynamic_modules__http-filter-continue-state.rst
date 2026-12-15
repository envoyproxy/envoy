Fixed how the HTTP dynamic module filter tracks a stopped stream for the continue calls, Rust
``continue_decoding`` and ``continue_encoding``, C++ ``continueRequest`` and ``continueResponse``,
and Go ``ContinueRequest`` and ``ContinueResponse``. A ``continue_encoding`` call before the
response headers reached the filter resumed response headers that did not exist yet. A body hook
that stopped again while a continue replayed the buffered body lost its stop, so the module's next
continue was dropped and the stream stalled. A ``ContinueAndDontEndStream`` status also left the
continue state out of step. A continue while its direction is iterating is now ignored and logged at
debug level by the ``dynamic_modules`` logger. A module that continues from inside its headers hook
and then returns a stop no longer resumes the stream with that call, so a stream that nothing
resumes later waits until the client or a stream timeout, such as the stream idle timeout, ends it.
Such a module should return a continue status from the hook instead.
