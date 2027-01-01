Added default tag extraction for the HTTP connection manager stats of filter chains discovered
through the Filter Chain Discovery Service (FCDS). For stats under
``filter_chain.<filter_chain_name>.http.<stat_prefix>.``, the filter chain name is extracted to the
new ``envoy.filter_chain_name`` tag and the ``stat_prefix`` to ``envoy.http_conn_manager_prefix``,
so ``filter_chain.<filter_chain_name>.http.<stat_prefix>.downstream_rq_2xx`` has the tag-extracted
name ``filter_chain.http.downstream_rq_xx``.
