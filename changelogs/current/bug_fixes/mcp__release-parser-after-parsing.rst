Fixed the :ref:`MCP filter <config_http_filters_mcp>` retaining its streaming JSON parser and
internal string buffers for the full lifetime of an HTTP stream. The filter now releases the parser
immediately after body parsing completes or before dispatching local error replies, and checks
completion state before allocating a parser on trailing chunks. This significantly reduces per-stream
heap retention while requests await upstream responses.
