Added :ref:`envoy.data.ai.v3.ModelRouting <envoy_v3_api_msg_data.ai.v3.ModelRouting>`,
:ref:`envoy.data.ai.v3.RouteQuotaStatus <envoy_v3_api_msg_data.ai.v3.RouteQuotaStatus>`, and
:ref:`envoy.data.ai.v3.SelectedRoute <envoy_v3_api_msg_data.ai.v3.SelectedRoute>` typed dynamic
metadata protos along with quota-aware candidate skipping in the
:ref:`Route Selector AI filter <config_http_ai_filters_route_selector>`, sanitized candidate
publication in the :ref:`Model Router AI filter <config_http_ai_filters_model_router>`, and
field-accessible filter state objects (``envoy.ai.request_info``, ``envoy.ai.token_usage``,
and ``envoy.ai.target.resolved``).
