The Go and C++ dynamic module SDKs expose the ``ContinueAndDontEndStream`` headers status, as
``HeadersStatusContinueAndDontEndStream`` and ``HeadersStatus::ContinueAndDontEndStream``, so a
Go or C++ HTTP filter can give a header-only request or response a body that it injects later.
