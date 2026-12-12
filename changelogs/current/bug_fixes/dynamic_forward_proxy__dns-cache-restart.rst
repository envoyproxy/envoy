Added ``DnsCache::restart()`` to resume DNS refresh timers halted by ``DnsCache::stop()``, and
updated Envoy Mobile's ``InternalEngine::onDefaultNetworkAvailable()`` to call it so DNS cache
refreshing recovers after the default network becomes unavailable and returns without a network
change.
