Fixed ``RetryStateImpl::shouldHedgeRetryPerTryTimeout()`` triggering a hedged retry with an
unbuffered body when ``retriable_request_headers`` did not match and retries were disabled, and
disabled ``retry_timer_`` in ``RetryStateImpl::resetRetry()`` when clearing ``backoff_callback_``.
