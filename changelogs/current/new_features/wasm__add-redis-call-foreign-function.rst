Added a ``redis_call`` foreign function for the WASM extension, letting a WASM plugin issue a
Redis command (RESP2) against an existing cluster -- directly, or via an ``envoy_internal`` address
naming an internal listener, e.g. a ``redis_proxy`` network filter -- and receive the result
asynchronously via a direct host-to-guest callback (``envoy_on_redis_call_result``), delivered to
the context that issued the call. See :ref:`Redis calls <arch_overview_wasm_redis_call>` for the
full request/result contract and the command denylist.
