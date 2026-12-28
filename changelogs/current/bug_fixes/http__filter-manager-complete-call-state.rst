Fixed HTTP filter manager abort and local-reply handling inside ``decodeComplete()`` and
``encodeComplete()``. Calling ``sendLocalReply()`` from ``decodeComplete()`` on header-only
requests is now deferred until ``decodeComplete()`` returns instead of executing re-entrantly,
and aborts triggered from ``decodeComplete()`` or ``encodeComplete()`` (via ``sendLocalReply()``,
``resetStream()``, or ``sendGoAwayAndClose()``) now stop further filter chain iteration.
