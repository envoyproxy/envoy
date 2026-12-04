Fixed the :ref:`MCP filter <config_http_filters_mcp>` keeping its streaming JSON parser, and the
buffers it grew while parsing the request body, until the stream ended. The parser is now released
as soon as body parsing completes or the request is rejected.
