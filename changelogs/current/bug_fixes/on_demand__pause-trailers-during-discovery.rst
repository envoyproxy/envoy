Fixed an issue where ``envoy.filters.http.on_demand`` returned ``Continue`` from ``decodeTrailers`` while
paused waiting for route or cluster discovery, prematurely resuming filter chain iteration.
