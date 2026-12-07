Fixed the :ref:`MCP filter <config_http_filters_mcp>` JSON field extractor path tracking so
literal ``.`` characters in JSON key names (such as a top-level ``"params.name"`` key) cannot
collide with nested target paths (such as ``params.name``) or trigger premature early termination
when ``early_terminate_when_routable`` is enabled.
