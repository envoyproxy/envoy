Fixed an issue where HTTP encoder filters could still be invoked after a downstream reset, once
the filters had already received ``onDestroy()``. ``encode1xxHeaders()``, ``encodeHeaders()``,
``encodeData()``, ``encodeTrailers()``, and ``encodeMetadata()`` are now blocked after a
downstream reset, including when the reset happens while the encoder filter chain is iterating.
