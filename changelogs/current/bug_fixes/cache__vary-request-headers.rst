Fixed a use-after-free in the simple HTTP cache of the ``cache`` filter that could crash Envoy when
it inserted a response with a ``vary`` header.
