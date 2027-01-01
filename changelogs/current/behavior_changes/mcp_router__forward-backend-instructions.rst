The :ref:`MCP router <config_http_filters_mcp_router>` now includes backend instructions in its
``initialize`` response. It passes through nonempty instructions from a single backend as provided.
With multiple backends, it appends nonempty instructions to the gateway message in sections
labeled and sorted by backend name. The response includes only the gateway message when no
backend provides instructions or when ``lazy_initialization`` is enabled.
