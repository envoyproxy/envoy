Hardened request validation in the ``mcp_json_rest_bridge`` HTTP filter to enforce MCP Streamable
HTTP ``POST`` ``Content-Type`` (``application/json``) and ``Accept`` (``application/json`` and
``text/event-stream``, or ``*/*``) headers using shared validation logic with the :ref:`MCP filter
<config_http_filters_mcp>`, reject duplicate JSON object keys with HTTP ``400 Bad Request``
(JSON-RPC ``-32700``), and require ``"jsonrpc": "2.0"`` in JSON-RPC request bodies.
