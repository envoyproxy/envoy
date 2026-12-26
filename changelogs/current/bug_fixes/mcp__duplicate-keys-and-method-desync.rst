Fixed the :ref:`MCP filter <config_http_filters_mcp>` JSON parser so repeated top-level
``method`` keys do not drop ``params`` fields required by the final method, and updated
``reject_duplicate_keys`` to also flag duplicate keys involving arrays, objects nested inside
arrays, and repeated empty-string keys (``""``).
