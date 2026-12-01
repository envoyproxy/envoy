Fixed the ``schema_validation`` AI filter not detecting Anthropic Messages requests that carry
``anthropic_version`` or ``anthropic_beta`` in the JSON body (as on Vertex AI and AWS Bedrock)
rather than in the ``anthropic-version`` request header. :ref:`API detection
<config_http_ai_filters_schema_validation_detection>` describes the rules.
