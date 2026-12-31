.. _config_http_ai_filters_route_selector:

Route selector
==============

The route selector AI filter applies, on each upstream attempt, the candidate
the :ref:`model router <config_http_ai_filters_model_router>` AI filter resolved
for it: the first eligible candidate on the first attempt, the second on the
first retry, and so on. It sets the request's authority to the candidate's
provider and leaves the candidate's wire API, model and binding as the
``envoy.ai.llm_protocol.response``, ``envoy.ai.model.resolved`` and
``envoy.ai.binding.response`` :ref:`transcoding instructions
<config_http_ai_filters_transcoder_instructions>`. It also publishes an
:ref:`envoy.data.ai.v3.SelectedRoute <envoy_v3_api_msg_data.ai.v3.SelectedRoute>`
typed dynamic metadata record under :ref:`selected_route_metadata_namespace
<envoy_v3_api_field_extensions.http.ai_filters.route_selector.v3.RouteSelector.selected_route_metadata_namespace>`
(default ``envoy.ai.selected_route``), which formatters can read directly via
``%CEL(metadata.typed_filter_metadata['envoy.ai.selected_route'].target_name)%``.

The filter always removes the client's ``authorization``, ``x-api-key`` and
``x-goog-api-key`` headers, whether or not the candidate has a credential. It
then sends the candidate's credential, if it has one, in ``authorization``
(``x-goog-api-key`` for ``GEMINI_GENERATE_CONTENT`` and
``GEMINI_INTERACTIONS``). A candidate without an
:ref:`api_key <envoy_v3_api_field_extensions.http.ai_filters.model_router.v3.Model.api_key>`
is sent upstream unauthenticated.

* This AI filter should be configured with the type URL
  ``type.googleapis.com/envoy.extensions.http.ai_filters.route_selector.v3.RouteSelector``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.http.ai_filters.route_selector.v3.RouteSelector>`

Quota-aware skipping
--------------------

When a downstream filter (such as a rate limit consumer or
:ref:`ext_proc <config_http_filters_ext_proc>`) writes an
:ref:`envoy.data.ai.v3.RouteQuotaStatus
<envoy_v3_api_msg_data.ai.v3.RouteQuotaStatus>` typed dynamic metadata record
under :ref:`quota_metadata_namespace
<envoy_v3_api_field_extensions.http.ai_filters.route_selector.v3.RouteSelector.quota_metadata_namespace>`
(default ``envoy.ai.route_quota``) before routing, the route selector skips any
candidate whose ``target_name`` appears in ``over_quota_targets``. The filter
snapshots this quota decision on the first upstream attempt of each request and
reuses that snapshot across retries. Writers should lower
``x-envoy-max-retries`` to ``eligible_count - 1`` when ``eligible_count > 0`` so
retries do not overshoot the eligible list. If no candidates are eligible, a
writer can either send a local ``429`` reply immediately or set
``x-envoy-max-retries`` to ``0`` and let the route selector reject the request.
With ``envoy.reloadable_features.upstream_filter_local_reply_via_upstream_filter_chain``
enabled (the default), local ``429`` and ``503`` replies from the route selector
pass through the route's retry policy. If the policy retries those status codes
(such as ``retriable_status_codes: [429]`` or ``retry_on: 5xx`` in the example
below) and a writer leaves ``x-envoy-max-retries`` unreduced, Envoy performs
backoff retries against the same snapshot and increments ``over_quota_rejected``
or ``eligible_exhausted`` on each attempt.

To wire rate limiting with the route selector, align the descriptor key and metadata namespaces
across three extensions.
On the request path, use :ref:`envoy.rate_limit_descriptors.ai_routes
<envoy_v3_api_msg_extensions.rate_limit_descriptors.ai_routes.v3.AiRoutesDescriptor>` to fan out
one descriptor per candidate target.
Attach :ref:`envoy.rate_limit_response_consumers.ai_routes
<envoy_v3_api_msg_extensions.rate_limit_response_consumers.ai_routes.v3.AiRoutesConsumer>` to a
filter configured in a non-consuming mode (such as ``PEEK`` or ``CHECK``) so it publishes
:ref:`RouteQuotaStatus <envoy_v3_api_msg_data.ai.v3.RouteQuotaStatus>` and lowers
``x-envoy-max-retries``.
On stream completion, use :ref:`envoy.rate_limit_descriptors.expr
<envoy_v3_api_msg_extensions.rate_limit_descriptors.expr.v3.Descriptor>` to deduct usage only from
the selected target:

.. code-block:: yaml

  # Request-path action (non-consuming check for every candidate target)
  actions:
  - extension:
      name: envoy.rate_limit_descriptors.ai_routes
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.rate_limit_descriptors.ai_routes.v3.AiRoutesDescriptor
        target_key: ai_target

  # Response consumer attached to the non-consuming filter
  name: envoy.rate_limit_response_consumers.ai_routes
  typed_config:
    "@type": type.googleapis.com/envoy.extensions.rate_limit_response_consumers.ai_routes.v3.AiRoutesConsumer
    target_key: ai_target
    metadata_namespace: envoy.ai.route_quota

  # Stream-completion action (deducts usage only from the selected target)
  actions:
  - extension:
      name: envoy.rate_limit_descriptors.expr
      typed_config:
        "@type": type.googleapis.com/envoy.extensions.rate_limit_descriptors.expr.v3.Descriptor
        descriptor_key: ai_target
        text: "metadata.typed_filter_metadata['envoy.ai.selected_route'].target_name"

Configuration
-------------

The filter reads the attempt count, so it runs in an AI Protocol Manager placed
in the router's upstream HTTP filter chain, ahead of the
:ref:`transcoder <config_http_ai_filters_transcoder>` instances that apply its
instructions, while the :ref:`model router <config_http_ai_filters_model_router>`
and any quota-decision writer run in the downstream HTTP filter chain. This is
the upstream half of the configuration the
:ref:`model router <config_http_ai_filters_model_router>` page shows:

.. yamlinclude:: _include/model-routing.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.router]
    :emphasize:
       typed_config.upstream_http_filters[name=envoy.filters.http.ai_protocol_manager]
          typed_config.filters[name=envoy.http.ai_filters.route_selector]

If all candidates are marked over quota, the request is rejected locally with a
``429`` (``over_quota_rejected``). If some candidates were skipped due to quota
and retries overshoot the remaining eligible candidates, the attempt fails with
a ``503`` (``eligible_exhausted``). Otherwise, an attempt with no candidate
(because the model router did not run, no wire API was set, or retries outnumber
all candidates) fails with a ``500`` (``invalid_route_data``).

Statistics
----------

The filter outputs statistics in the ``ai_protocol_manager.route_selector.`` namespace:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  success, Counter, The attempt's candidate was applied to the request.
  invalid_route_data, Counter, "No candidate was resolved for the attempt, or it named no wire API; the request failed with a ``500``."
  over_quota_rejected, Counter, "All candidate targets were marked over quota in ``RouteQuotaStatus``; the request was rejected locally with a ``429``."
  eligible_exhausted, Counter, "Retries exceeded the number of eligible candidates after quota filtering; the attempt failed with a ``503``."
  invalid_quota_metadata, Counter, "The ``quota_metadata_namespace`` entry could not be unpacked as ``RouteQuotaStatus``; the filter failed open without skipping candidates."
