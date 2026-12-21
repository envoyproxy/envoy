Added the :ref:`envoy.rate_limit_descriptors.ai_routes
<envoy_v3_api_msg_extensions.rate_limit_descriptors.ai_routes.v3.AiRoutesDescriptor>` descriptor
producer and :ref:`envoy.rate_limit_response_consumers.ai_routes
<envoy_v3_api_msg_extensions.rate_limit_response_consumers.ai_routes.v3.AiRoutesConsumer>`
response consumer extensions. Together they fan out descriptors across candidate AI targets and
publish :ref:`RouteQuotaStatus <envoy_v3_api_msg_data.ai.v3.RouteQuotaStatus>` metadata for
filters that support response consumers.
