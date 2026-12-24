Fixed the :ref:`MCP filter <config_http_filters_mcp>` skipping its end-of-body checks when a
request body ended with trailers instead of a data frame that ends the stream. Such a request
reached the upstream without the ``REJECT_NO_MCP``, ``reject_duplicate_keys`` and
``attribute_source: VERIFY`` checks and without MCP metadata. The body is now finished and checked
when the trailers arrive.
