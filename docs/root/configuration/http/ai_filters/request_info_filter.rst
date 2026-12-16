.. _config_http_ai_filters_request_info:

Request info
============

The request info AI filter publishes the requested model, streaming preference,
output token cap, message and tool counts, and requested output type as
:ref:`envoy.data.ai.v3.RequestInfo <envoy_v3_api_msg_data.ai.v3.RequestInfo>`
typed dynamic metadata, under ``envoy.ai.request_info`` by default. It never
modifies or rejects the request.

* This AI filter should be configured with the type URL
  ``type.googleapis.com/envoy.extensions.http.ai_filters.request_info.v3.RequestInfo``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.http.ai_filters.request_info.v3.RequestInfo>`

Configuration
-------------

.. yamlinclude:: _include/request-info.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.ai_protocol_manager]
    :emphasize:
       typed_config.filters[name=envoy.http.ai_filters.request_info]

Attributes are read according to the request's wire API: the one it declares,
or the one the :ref:`schema validation
<config_http_ai_filters_schema_validation>` filter resolved
when it runs first:

.. csv-table::
  :header: Attribute, OpenAI Chat Completions, OpenAI Responses, Anthropic Messages, Gemini
  :widths: 1, 1, 1, 1, 1

  ``model``, ``model``, ``model``, "``model``, or the model segment of the request path on Vertex AI", model segment of the request path
  ``stream``, ``stream``, ``stream``, "``stream``, or ``true`` for ``:streamRawPredict`` on Vertex AI when the body names none", "``:generateContent`` (``false``) or ``:streamGenerateContent`` (``true``) operation in the request path"
  ``max_output_tokens``, "``max_completion_tokens``, else ``max_tokens``", ``max_output_tokens``, ``max_tokens``, "``generationConfig.maxOutputTokens`` (camelCase or snake_case)"
  ``message_count``, ``messages``, "``input`` (a string counts as one message)", ``messages``, ``contents``
  ``tool_count``, ``tools``, ``tools``, ``tools``, ``tools``
  ``output_type``, "``modalities`` and ``response_format.type``", ``text.format.type``, "``output_config.format.type``, else ``output_format.type``", "``generationConfig.responseModalities`` and ``generationConfig.responseMimeType`` (camelCase or snake_case)"

The table shows each API's built-in layouts. For any API, ``model`` and ``stream`` are read from
the path where the request's :ref:`binding <config_http_ai_filters_transcoder_instructions>`
carries them there: the path's value wins for a field the binding removes from the body, and
otherwise only fills in what the body leaves out. A route binding such as
``/gateway/{model}/{chat|chat-stream}`` does this for OpenAI Chat Completions too.

Without an API, only ``model`` and ``stream`` are read. ``output_type`` is
normalized to OpenTelemetry GenAI semantic convention values (``text``,
``json``, ``image``, ``speech``) and left empty when absent or unrecognized;
when multiple modalities or both modalities and a format/MIME field are set,
precedence is ``image`` > ``speech`` > format/MIME > ``text``. Every value is
client-declared and optional. A value Envoy cannot use (wrong type, out of
range, or a string over 256 bytes) is ignored and counted by ``partial``.

The record is written before the held request headers are released, so later
decode filters see it from their first request-headers callback. An
:ref:`ext_proc <config_http_filters_ext_proc>` filter listed after this one
receives it through typed namespace forwarding:

.. yamlinclude:: _include/request-info.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.ext_proc]
    :emphasize: typed_config.metadata_options

Only typed metadata is published. If the namespace already holds a record for
the stream, the new one is skipped and counted by ``duplicate``.

The model is also stored as the ``envoy.ai.model.request`` :ref:`filter state
object <well_known_filter_state>`, a string, so filters, the router and access
logs can read it without unpacking the record, e.g. with
``%FILTER_STATE(envoy.ai.model.request:PLAIN)%``. Nothing is stored when the
request names no usable model, and an object a filter ahead already set is
kept.

Token estimation
----------------

Configuring :ref:`token_estimation
<envoy_v3_api_field_extensions.http.ai_filters.request_info.v3.RequestInfo.token_estimation>`
adds ``estimated_input_tokens`` to the record, for consumers that must budget
before the provider reports what it charged: a rate limit on tokens per minute,
or a load balancer weighing queued work. It is ``ceil(tokens_per_byte *
request payload bytes)`` over the body Envoy buffered, so it reads no JSON and
is published whatever the route declares:

.. yamlinclude:: _include/request-info.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.ai_protocol_manager]
       typed_config.filters[name=envoy.http.ai_filters.request_info]
    :emphasize: typed_config.token_estimation

The ratio is a property of the payloads a deployment sees, and a size heuristic
is not a tokenizer: an estimate does not replace the :ref:`token usage
<envoy_v3_api_msg_data.ai.v3.TokenUsage>` the response reports. Rounding up
keeps a sub-token payload from estimating zero.

Statistics
----------

The filter outputs statistics in the ``ai_protocol_manager.request_info.`` namespace:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  published, Counter, The request info AI filter published an ``envoy.data.ai.v3.RequestInfo`` record.
  partial, Counter, A published request info record ignored at least one value Envoy could not use.
  duplicate, Counter, Request info publication skipped because another installation of the filter had already published the namespace for this stream.
