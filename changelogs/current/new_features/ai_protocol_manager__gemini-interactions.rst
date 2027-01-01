Added ``GEMINI_INTERACTIONS`` to :ref:`LLMProtocol <envoy_v3_api_enum_type.ai.v3.LLMProtocol>` for the
Gemini Interactions API, with a request payload schema for the :ref:`schema validation AI filter
<config_http_ai_filters_schema_validation>` (alpha). The filter detects the API from a path that ends with
``/interactions``. The filter no longer detects a payload that has Gemini markers, no ``contents``, and an
Interactions-only key (``input``, ``agent``, ``agent_config``, ``previous_interaction_id``,
``continuation_token``) as ``GEMINI_GENERATE_CONTENT``, so such a payload is forwarded unvalidated.
The :ref:`route selector AI filter <config_http_ai_filters_route_selector>` sends a
``GEMINI_INTERACTIONS`` provider's API key in ``x-goog-api-key``, as it does for
``GEMINI_GENERATE_CONTENT``.
