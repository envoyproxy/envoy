Updated the :ref:`MCP filter <config_http_filters_mcp>` so that when ``reject_duplicate_keys`` is
enabled in ``PASS_THROUGH`` mode, requests with duplicate JSON keys withhold all body-derived
dynamic metadata, filter state, method group, header/version validation, and trace/baggage
propagation while setting ``passthrough_reason: mcp_duplicate_keys`` and incrementing the
``duplicate_keys_passthrough`` counter. Top-level MCP candidates (with ``jsonrpc`` or ``method``
keys) still publish ``is_mcp_request: true``, while non-MCP JSON payloads preserve
``is_mcp_request: false``.
