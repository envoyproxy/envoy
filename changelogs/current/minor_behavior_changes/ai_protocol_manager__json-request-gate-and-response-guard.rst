Request processing now only holds unframed HTTP JSON payloads (``application/json`` or a
``+json`` suffix, excluding gRPC, gRPC-Web, Connect streaming, upgrades, and CONNECT, matched
case-insensitively); non-JSON, full-duplex, and tunnel requests pass through untouched on every
route, including declared routes. An unnamed per-route :ref:`request
<envoy_v3_api_field_extensions.filters.http.ai_protocol_manager.v3.AiProtocolManagerPerRoute.request>`
(``LLM_PROTOCOL_UNSPECIFIED`` with no API in filter state) now parses JSON best-effort and
forwards malformed payloads unchanged instead of returning ``400``. Additionally, response
filtering now engages only when at least one AI filter in the chain handles responses
(``AiFilter::handlesResponse()``, overridden to ``false`` on request-only ``SyncAiFilter``
subclasses and request-only ``transcoder`` instances), leaving responses untouched for
request-only AI filter chains while preserving built-in ``response_handling.token_usage``
extraction.
