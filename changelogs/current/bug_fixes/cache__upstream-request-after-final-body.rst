Fixed a use-after-free in the cache filter. The upstream request used the filter after forwarding the final
response body or trailers, and forwarding could destroy the filter and the request.
