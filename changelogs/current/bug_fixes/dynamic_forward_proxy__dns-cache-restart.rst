Added ``DnsCache::restart()`` to resume DNS refresh timers halted by ``DnsCache::stop()``, and
updated Envoy Mobile's ``InternalEngine::onDefaultNetworkAvailable()`` to call it so DNS cache
refreshing recovers after the default network becomes unavailable and returns without a network
change. The Envoy Mobile change can be reverted by setting the runtime guard
``envoy.reloadable_features.mobile_restart_dns_cache_on_network_available`` to ``false``.
