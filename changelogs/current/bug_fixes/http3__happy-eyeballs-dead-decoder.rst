Fixed HTTP/3 happy eyeballs (``envoy.reloadable_features.http3_happy_eyeballs``) to skip starting
an alternate-family HTTP/3 attempt when the caller's ``ResponseDecoder`` is no longer alive (falling
back to skipping once the caller has been notified when
``envoy.reloadable_features.use_response_decoder_handle`` is disabled). Previously, if a concurrent
TCP attempt succeeded and the request completed before the failover timer fired or the primary
HTTP/3 attempt failed, ``ConnectivityGrid`` triggered an ``IS_ENVOY_BUG`` in debug builds and leaked
the wrapper callback until grid teardown in release builds.
