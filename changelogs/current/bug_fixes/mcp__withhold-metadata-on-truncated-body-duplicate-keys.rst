Updated the :ref:`MCP filter <config_http_filters_mcp>` so that when ``reject_duplicate_keys`` is
enabled in ``PASS_THROUGH`` mode, a request body that ``max_request_body_size`` truncates before its
root JSON object closes withholds all body-derived dynamic metadata, filter state, method group,
header/version validation, and trace/baggage propagation. Keys after the limit are never parsed, so
duplicates there could not be detected and a last-key-wins upstream could act on a different
``method`` or ``params.name`` than the one published. ``passthrough_reason`` stays
``mcp_body_too_large``.
