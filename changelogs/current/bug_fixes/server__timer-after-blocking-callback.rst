Fixed timers that fire early when they are enabled after a long callback, for example an HTTP filter
that blocks the worker before the router or ext_authz arms its timeout. libevent counts a timer's
duration from the time it cached when the event loop woke up, so such a timer could be due as soon
as it was enabled. A timer with a non-zero duration now counts it from the time it is enabled. This
change can be temporarily reverted by setting the runtime guard
``envoy.reloadable_features.timer_refresh_cached_time`` to ``false``.
