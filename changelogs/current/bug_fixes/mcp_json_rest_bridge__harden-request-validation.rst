Hardened request validation in the ``mcp_json_rest_bridge`` HTTP filter to enforce MCP Streamable
HTTP ``POST`` ``Content-Type`` (``application/json``) and ``Accept`` (``application/json`` and
``text/event-stream``, or ``*/*``) headers using shared validation logic with the :ref:`MCP filter
<config_http_filters_mcp>`, require ``"jsonrpc": "2.0"`` in JSON-RPC request bodies, and added
:ref:`reject_duplicate_keys
<envoy_v3_api_field_extensions.filters.http.mcp_json_rest_bridge.v3.McpJsonRestBridge.reject_duplicate_keys>`
(with per-route override :ref:`reject_duplicate_keys
<envoy_v3_api_field_extensions.filters.http.mcp_json_rest_bridge.v3.McpJsonRestBridgePerRoute.reject_duplicate_keys>`,
defaulting to ``false``) to reject duplicate JSON object keys with HTTP ``400 Bad Request``
(JSON-RPC ``-32700``).
