Routes that match on ``prefix``, ``path`` or ``path_separated_prefix`` now compare the path before
every other match condition of the route, so a route whose path does not match skips its header,
query parameter, cookie, gRPC, TLS context, runtime fraction, dynamic metadata and filter state
checks. A ``custom`` string matcher, such as the Lua string matcher, is no longer called for a route
whose path does not match, so route selection is unchanged unless such a matcher's answer depends on
how many times it is called.
