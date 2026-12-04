``previous_priorities`` retry priority configs are now validated when the route configuration is
loaded, so an invalid config (such as ``update_frequency: 0``) is rejected instead of failing on
the first matching request. This behavior can be temporarily reverted by setting the runtime guard
``envoy.reloadable_features.validate_retry_priority_config_at_load`` to ``false``.
This is a source-breaking change for out-of-tree ``Upstream::RetryPriorityFactory``
implementations: ``createRetryPriority`` has been replaced by ``createRetryPriorityFactoryCb``.
