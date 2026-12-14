.. _config_http_ai_filters_request_info:

Request info
============

The request info AI filter publishes the requested model, streaming preference,
output token cap, and message and tool counts as :ref:`envoy.data.ai.v3.RequestInfo
<envoy_v3_api_msg_data.ai.v3.RequestInfo>` typed dynamic metadata, under
``envoy.ai.request_info`` by default. It never modifies or rejects the request.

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

The table shows each API's built-in layouts. For any API, ``model`` and ``stream`` are read from
the path where the request's :ref:`binding <config_http_ai_filters_transcoder_instructions>`
carries them there: the path's value wins for a field the binding removes from the body, and
otherwise only fills in what the body leaves out. A route binding such as
``/gateway/{model}/{chat|chat-stream}`` does this for OpenAI Chat Completions too.

Without an API, only ``model`` and ``stream`` are read. Every value is
client-declared and optional. A value Envoy cannot use (wrong type, out of
range, or a string over 256 bytes) is ignored and counted by
``partial``.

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

Only typed metadata is published unless :ref:`extraction
<envoy_v3_api_field_extensions.http.ai_filters.request_info.v3.RequestInfo.extraction>` is
configured. If the namespace already holds a record for the stream, the new one is skipped and
counted by ``duplicate``.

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

.. _config_http_ai_filters_request_info_extraction:

Policy extraction
-----------------

A client may send a routing or policy block alongside the prompt that the typed
record has no field for, and that a consumer which never sees the body — an
external processor running on request headers, or a CEL matcher in a later
filter — still needs. :ref:`extraction
<envoy_v3_api_field_extensions.http.ai_filters.request_info.v3.RequestInfo.extraction>`
copies such values, arrays and objects included, out of the parsed body into
**untyped** dynamic metadata. The filter copies; it does not interpret.

.. code-block:: yaml

  - name: envoy.http.ai_filters.request_info
    typed_config:
      "@type": type.googleapis.com/envoy.extensions.http.ai_filters.request_info.v3.RequestInfo
      extraction:
        rules:
        - path: [settings]
        - path: [model_list]
        - path: [generationConfig, thinkingConfig, thinkingBudget]
          key: thinking_budget
        - path: [generation_config, thinking_config, thinking_budget]
          key: thinking_budget

For a body of ``{"model": "auto", "contents": [...], "settings": [{"cost": "low",
"quality": "high"}], "model_list": ["model_a", "model_b"]}`` this writes

.. code-block:: json

  {"settings": [{"cost": "low", "quality": "high"}], "model_list": ["model_a", "model_b"]}

to the untyped ``envoy.ai.request_info`` namespace, next to the typed record
under the same name, where the :ref:`untyped forwarding namespaces
<envoy_v3_api_field_extensions.filters.http.ext_proc.v3.MetadataOptions.MetadataNamespaces.untyped>`
of an ext_proc filter, ``metadata.filter_metadata["envoy.ai.request_info"]``
in CEL, or ``%DYNAMIC_METADATA(envoy.ai.request_info:model_list)%`` in an
access log read it. :ref:`metadata_namespace
<envoy_v3_api_field_extensions.http.ai_filters.request_info.v3.RequestInfo.Extraction.metadata_namespace>`
moves it elsewhere.

A rule's :ref:`path
<envoy_v3_api_field_extensions.http.ai_filters.request_info.v3.RequestInfo.ExtractionRule.path>`
is a list of object keys from the payload root; arrays are not indexed. The
value found there is written whole under the rule's :ref:`key
<envoy_v3_api_field_extensions.http.ai_filters.request_info.v3.RequestInfo.ExtractionRule.key>`,
which defaults to the path joined with ``.``. Several rules may name one key:
the first to find a value wins, so a camelCase rule falls back to a snake_case
one as above. An absent or ``null`` path writes the rule's :ref:`on_missing
<envoy_v3_api_field_extensions.http.ai_filters.request_info.v3.RequestInfo.ExtractionRule.on_missing>`,
if set, and only when no rule found a value for the key. A value that was found
but dropped under the limits below is not replaced by another rule or a default,
so a consumer never sees a policy the client did not send. Defaults are operator
set and not charged per request, but must fit ``max_value_bytes``. A key a filter ahead
already wrote to the namespace is left alone. Rules are literal paths, so they
work on any wire API, declared or not.

The body is client controlled, and a copied value is held for the stream,
forwarded to every external processor that receives the namespace, and written
to access logs, so what one request may copy is bounded by :ref:`limits
<envoy_v3_api_field_extensions.http.ai_filters.request_info.v3.RequestInfo.Extraction.limits>`:

.. csv-table::
  :header: Limit, Default, Bounds
  :widths: 2, 1, 1

  ``max_value_bytes`` per rule, 4KiB, 64B to 1MiB
  ``max_total_bytes`` per request, 16KiB, 64B to 4MiB
  ``max_depth`` below the path, 8, 1 to 32
  ``max_string_bytes`` per string or key, 256, 1 to 64KiB

Bytes are charged as the value is walked — string and key bytes plus 8 bytes
per JSON node — so an oversized value costs no more than the limit before it is
abandoned, and a bare string needs a cap 8 bytes above its length.
``max_total_bytes`` bounds every value as well as their sum, so
``max_value_bytes`` may not exceed it; a config that does is rejected. A value
over any limit is dropped whole rather than truncated,
so a consumer never acts on half a policy; it is counted by
``extraction_dropped``. A value Envoy cannot represent as
metadata — a string the manager offloaded past :ref:`inline_string_threshold_bytes
<envoy_v3_api_field_extensions.filters.http.ai_protocol_manager.v3.RequestParsingLimits.inline_string_threshold_bytes>`,
a non-finite number, or an integer past 2\ :sup:`53` that would not survive the
``protobuf.Value`` double — is dropped likewise and counted by
``extraction_unusable``. Either also counts the record as
``partial``. Raise the limits only as far as the largest value a
deployment legitimately sends; the counters show when a default is too low.
Extraction runs only when the typed record is published, so a duplicate
installation of the filter extracts nothing.

Statistics
----------

The filter outputs statistics in the ``ai_protocol_manager.request_info.`` namespace:

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  published, Counter, The request info AI filter published an ``envoy.data.ai.v3.RequestInfo`` record.
  partial, Counter, A published request info record ignored at least one value Envoy could not use.
  duplicate, Counter, Request info publication skipped because another installation of the filter had already published the namespace for this stream.
  extraction_dropped, Counter, A configured extraction value exceeded a :ref:`limit <config_http_ai_filters_request_info_extraction>` and was dropped whole.
  extraction_unusable, Counter, A configured extraction value could not be represented as metadata (an offloaded string or an unrepresentable number) and was dropped whole.
