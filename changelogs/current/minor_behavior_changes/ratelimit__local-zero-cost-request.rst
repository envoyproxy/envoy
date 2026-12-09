HTTP local rate limiting no longer rejects every request whose descriptor cost is zero. A
``hits_addend`` of ``number: 0`` now consumes no tokens from its descriptor bucket and passes while
the bucket holds the tokens a cost of one needs, so a request path that only checks a budget that
``apply_on_stream_done`` charges still rejects requests once the budget is spent. A formatted
request-path cost below one, such as ``%BYTES_RECEIVED%`` when the request starts or a request header
of ``0``, now charges one token instead of rejecting the request. This behavior can be temporarily
reverted by setting runtime guard ``envoy.reloadable_features.local_ratelimit_zero_cost_probe`` to
``false``.
