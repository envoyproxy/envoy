Fixed the :ref:`composite <envoy_v3_api_msg_extensions.filters.http.composite.v3.Composite>` filter
skipping the rest of a delegated
:ref:`filter_chain <envoy_v3_api_field_extensions.filters.http.composite.v3.ExecuteFilterAction.filter_chain>`
or :ref:`filter_chain_name <envoy_v3_api_field_extensions.filters.http.composite.v3.ExecuteFilterAction.filter_chain_name>`
when a filter in the chain stopped iteration and later resumed it, as the fault filter does after a
delay. The filters after it in the chain never saw the headers, body or trailers it held back, and
the stream went straight on to the filter after the composite filter. Iteration now resumes at the
next filter in the chain, in both directions. This change can be temporarily reverted by setting the
runtime guard ``envoy.reloadable_features.composite_filter_chain_resume_iteration`` to ``false``.
