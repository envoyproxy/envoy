Added ``probeRoute(const RequestHeaderMap&)`` to ``Http::DownstreamStreamFilterCallbacks`` so HTTP
filters can evaluate hypothetical request headers against the stream's snapped route configuration
without mutating cached route state, stream info, tracing, or timeouts.
