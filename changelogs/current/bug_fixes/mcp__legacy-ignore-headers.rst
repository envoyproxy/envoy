Fixed a bug where legacy MCP requests (protocol versions prior to ``2026-07-28`` or missing
``MCP-Protocol-Version``) could overwrite body-parsed dynamic metadata and filter state attributes
with ``Mcp-Method`` and ``Mcp-Name`` headers when ``attribute_source`` is set to ``HEADERS``. Also
fixed double-counting of the ``header_mismatch`` stat when body parsing is triggered in ``HEADERS``
mode for ``2026-07-28`` requests.
