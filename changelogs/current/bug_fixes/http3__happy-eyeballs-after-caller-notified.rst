Fixed HTTP/3 happy eyeballs (``envoy.reloadable_features.http3_happy_eyeballs``) to skip starting
an alternate-family HTTP/3 attempt once the caller has already been notified (for example, after a
concurrent TCP attempt succeeds while the primary HTTP/3 attempt is still pending). Previously, if
the request completed and destroyed its ``ResponseDecoder`` before the failover timer fired or the
primary HTTP/3 attempt failed, ``ConnectivityGrid`` triggered an ``IS_ENVOY_BUG`` in debug builds
and leaked the wrapper callback until grid teardown in release builds.
