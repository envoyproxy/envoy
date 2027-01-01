Fixed a use-after-free in the cache filter and the simple HTTP cache. Inserting a response that has a ``Vary`` header
could read request headers that had already been released. Insert contexts now keep their own copies of the request
headers and of the allowed ``Vary`` header list. Cache keys, stored entries and lookup results are unchanged.
