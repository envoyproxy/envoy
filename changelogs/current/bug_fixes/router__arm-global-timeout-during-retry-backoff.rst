Fixed the router not arming the route timeout when the request completed while a retry was waiting
for its backoff timer, after the previous attempt failed before the end of the request. Without a
per try timeout, the retried request could then hang, with its buffered body, for primary requests
until a downstream timeout, and for mirrored requests indefinitely, ignoring the mirror policy
``timeout``. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.router_arm_global_timeout_during_retry_backoff`` to ``false``.
