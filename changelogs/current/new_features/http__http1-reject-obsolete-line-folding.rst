Added :ref:`reject_obsolete_line_folding
<envoy_v3_api_field_config.core.v3.Http1ProtocolOptions.reject_obsolete_line_folding>` to reject an
HTTP/1 message whose headers or trailers use obsolete line folding. A downstream request with a
folded header gets a ``400`` with the ``http1.obsolete_line_folding`` response code detail, and an
upstream response with a folded header fails as a protocol error, which the router answers with a
``502`` unless a retry policy retries it. A folded trailer ends the stream. By default Envoy still
joins folded lines into one value. The new HTTP/1 codec :ref:`counter
<config_http_conn_man_stats_per_codec>` ``obsolete_line_folding`` counts each message in which the
parser finds folding, whether or not it is rejected.
