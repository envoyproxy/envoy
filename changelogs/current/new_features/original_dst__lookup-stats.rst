Added :ref:`statistics <config_listener_filters_original_dst_stats>` to the original destination
listener filter that count how it found the original destination of each connection, and split a
failed ``SO_ORIGINAL_DST`` lookup on a socket that is not transparent by its error, so that a flow
with no connection tracking entry can be told from a host with no connection tracking.
