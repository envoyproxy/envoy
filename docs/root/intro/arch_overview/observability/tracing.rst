.. _arch_overview_tracing:

Tracing
=======

Overview
--------
Distributed tracing allows developers to obtain visualizations of call flows in large service
oriented architectures. It can be invaluable in understanding serialization, parallelism, and
sources of latency. Envoy supports three features related to system wide tracing:

* **Request ID generation**: Envoy will generate UUIDs when needed and populate the
  :ref:`config_http_conn_man_headers_x-request-id` HTTP header. Applications can forward the
  x-request-id header for unified logging as well as tracing. The behavior can be configured on a
  per :ref:`HTTP connection manager<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.request_id_extension>`
  basis using an extension.
* **Client trace ID joining**: The :ref:`config_http_conn_man_headers_x-client-trace-id` header can
  be used to join untrusted request IDs to the trusted internal
  :ref:`config_http_conn_man_headers_x-request-id`.
* **External trace service integration**: Envoy supports pluggable external trace visualization
  providers, that are divided into two subgroups:

  - External tracers which are part of the Envoy code base, like `Zipkin <https://zipkin.io/>`_,
    `Jaeger <https://github.com/jaegertracing/>`_,
    `Datadog <https://datadoghq.com>`_, `SkyWalking <http://skywalking.apache.org/>`_,
    `AWS X-Ray <https://docs.aws.amazon.com/xray/latest/devguide/xray-gettingstarted.html>`_, and `Fluentd <https://www.fluentd.org/>`_.
  - External tracers which come as a third party plugin, like `Instana <https://www.instana.com/blog/monitoring-envoy-proxy-microservices/>`_.

How to initiate a trace
-----------------------
The HTTP connection manager that handles the request must have the :ref:`tracing
<envoy_v3_api_msg_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.Tracing>` object set. There are several ways tracing can be
initiated:

* By an external client via the :ref:`config_http_conn_man_headers_x-client-trace-id`
  header.
* By an internal service via the :ref:`config_http_conn_man_headers_x-envoy-force-trace`
  header.
* By :ref:`random sampling <arch_overview_tracing_sampling>`.
* By a sampled parent span context, such as a ``traceparent`` header, when the OpenTelemetry tracer
  sets :ref:`honor_parent_sampling_decision
  <envoy_v3_api_field_config.trace.v3.OpenTelemetryConfig.honor_parent_sampling_decision>` and
  random sampling did not select the request.

.. _arch_overview_tracing_sampling:

Sampling precedence
-------------------
When Envoy uses the request ID for trace sampling, it starts with the sampling percentages
from the :ref:`HTTP connection manager <envoy_v3_api_msg_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.Tracing>`.
Each percentage defaults to 100%.

If the matched route has a :ref:`tracing configuration <envoy_v3_api_msg_config.route.v3.Tracing>`,
Envoy uses that configuration for all three percentages. Omitted fields default to 100%.
For example, if the route sets only ``overall_sampling``, its ``random_sampling`` is 100%
even if the HTTP connection manager sets it to 20%.

Each runtime setting overrides only its corresponding percentage across routes.

.. list-table::
   :header-rows: 1

   * - Sampling field
     - Runtime override
   * - ``client_sampling``
     - :ref:`config_http_conn_man_runtime_client_enabled`
   * - ``random_sampling``
     - :ref:`config_http_conn_man_runtime_random_sampling`
   * - ``overall_sampling``
     - :ref:`config_http_conn_man_runtime_global_enabled`

For example, if the HTTP connection manager sets ``random_sampling`` to 100% and the
route sets it to 50%, Envoy uses 50% for random sampling by default. Setting
``tracing.random_sampling`` to 10% at runtime changes that rate to 10%.
Envoy still applies the overall sampling limit after the random sampling decision.

.. _arch_overview_tracing_context_propagation:

Trace context propagation
-------------------------
Envoy provides the capability for reporting tracing information regarding communications between
services in the mesh. However, to be able to correlate the pieces of tracing information generated
by the various proxies within a call flow, the services must propagate certain trace context between
the inbound and outbound requests.

Whichever tracing provider is being used, the service should propagate the
:ref:`config_http_conn_man_headers_x-request-id` to enable logging across the invoked services
to be correlated.

.. attention::

  Envoy's request ID implementation is extensible and defaults to the
  :ref:`UuidRequestIdConfig <envoy_v3_api_msg_extensions.request_id.uuid.v3.UuidRequestIdConfig>`
  implementation. Configuration for this extension can be provided within the
  :ref:`HTTP connection manager<envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.request_id_extension>`
  field (see the documentation for that field for an example). The default implementation will
  modify the request ID UUID4 to pack the final trace reason into the UUID. This feature allows
  stable sampling across a fleet of Envoys as documented in the :ref:`x-request-id <config_http_conn_man_headers_x-request-id>`
  header documentation. However, trace reason packing my break externally generated request IDs
  that must be maintained. The :ref:`pack_trace_reason <envoy_v3_api_field_extensions.request_id.uuid.v3.UuidRequestIdConfig.pack_trace_reason>`
  field can be used to disable this behavior at the expense of also disabling stable trace reason
  propagation and associated features within a deployment.

.. attention::

  The sampling policy for Envoy is determined by the value of :ref:`x-request-id <config_http_conn_man_headers_x-request-id>` by default.
  The default UUID extension uses the first eight hexadecimal digits of the request ID for sampling.
  If the ID is shorter or any of those characters is not a hexadecimal digit, Envoy skips tracing.
  However, such a sampling policy is only valid for a fleet of Envoys. If a service proxy
  that is not Envoy is present in the fleet, sampling is performed without considering the policy of that proxy.
  For meshes consisting of multiple service proxies such as this, it is more effective to
  bypass Envoy's sampling policy and sample based on the trace provider's sampling policy. This can be achieved by setting
  :ref:`use_request_id_for_trace_sampling <envoy_v3_api_field_extensions.request_id.uuid.v3.UuidRequestIdConfig.use_request_id_for_trace_sampling>`
  to false.

The tracing providers also require additional context, to enable the parent/child relationships
between the spans (logical units of work) to be understood. This can be achieved by using the
LightStep (via OpenTelemetry API) or Zipkin tracer directly within the service itself, to extract the
trace context from the inbound request and inject it into any subsequent outbound requests. This
approach would also enable the service to create additional spans, describing work being done
internally within the service, that may be useful when examining the end-to-end trace.

Alternatively the trace context can be manually propagated by the service:

* When using the LightStep tracer, Envoy relies on the service to propagate the
  :ref:`config_http_conn_man_headers_x-ot-span-context` HTTP header
  while sending HTTP requests to other services.

* When using the Zipkin tracer, Envoy relies on the service to propagate the
  B3 HTTP headers (
  :ref:`config_http_conn_man_headers_x-b3-traceid`,
  :ref:`config_http_conn_man_headers_x-b3-spanid`,
  :ref:`config_http_conn_man_headers_x-b3-parentspanid`,
  :ref:`config_http_conn_man_headers_x-b3-sampled`, and
  :ref:`config_http_conn_man_headers_x-b3-flags`). The :ref:`config_http_conn_man_headers_x-b3-sampled`
  header can also be supplied by an external client to either enable or disable tracing for a particular
  request. In addition, the single :ref:`config_http_conn_man_headers_b3` header propagation format is
  supported, which is a more compressed format. In both formats, use only hexadecimal digits for
  trace, span, and parent span IDs. Omit the ``0x`` prefix.

  The Zipkin tracer can optionally be configured to support both B3 and W3C trace context formats
  for improved interoperability. This is controlled by the
  :ref:`trace_context_option <envoy_v3_api_field_config.trace.v3.ZipkinConfig.trace_context_option>` configuration option.
  When set to ``USE_B3_WITH_W3C_PROPAGATION``, the tracer will:

  - For downstream requests: Extract trace context from B3 headers first, fallback to W3C trace headers
    (:ref:`traceparent <config_http_conn_man_headers_traceparent>` and
    :ref:`tracestate <config_http_conn_man_headers_tracestate>`) when B3 headers are not present.
  - For upstream requests: Inject both B3 and W3C trace headers to maximize compatibility.

  This option is disabled by default (``USE_B3``) to maintain backward compatibility, where only
  B3 headers are used for both extraction and injection.

* When using the OpenTelemetry tracer, Envoy relies on the service to propagate the W3C trace
  context headers (:ref:`traceparent <config_http_conn_man_headers_traceparent>` and
  :ref:`tracestate <config_http_conn_man_headers_tracestate>`) by default. The tracer can also
  extract and inject B3 headers, using the single :ref:`config_http_conn_man_headers_b3` header or
  the multiple ``x-b3-*`` headers. This is controlled by the
  :ref:`incoming_trace_context <envoy_v3_api_field_config.trace.v3.OpenTelemetryConfig.incoming_trace_context>`
  and :ref:`outgoing_trace_context <envoy_v3_api_field_config.trace.v3.OpenTelemetryConfig.outgoing_trace_context>`
  configuration options:

  - For downstream requests: Extract trace context from the first configured format whose headers
    are present and valid.
  - For upstream requests: Inject trace context in every configured format.

  Configuring the formats separately supports migrations between formats, for example accepting
  both W3C and B3 headers while only injecting W3C headers.

* When using the Datadog tracer, Envoy relies on the service to propagate the
  Datadog-specific HTTP headers (
  :ref:`config_http_conn_man_headers_x-datadog-trace-id`,
  :ref:`config_http_conn_man_headers_x-datadog-parent-id`,
  :ref:`config_http_conn_man_headers_x-datadog-sampling-priority`).

* When using the SkyWalking tracer, Envoy relies on the service to propagate the
  SkyWalking-specific HTTP headers (
  :ref:`config_http_conn_man_headers_sw8`).

* When using the AWS X-Ray tracer, Envoy relies on the service to propagate the
  X-Ray-specific HTTP headers (
  :ref:`config_http_conn_man_headers_x-amzn-trace-id`).

What data each trace contains
-----------------------------
An end-to-end trace is comprised of one or more spans. A
span represents a logical unit of work that has a start time and duration and can contain metadata
associated with it. Each span generated by Envoy contains the following data:

* Originating service cluster set via :option:`--service-cluster`.
* Start time and duration of the request.
* Originating host set via :option:`--service-node`.
* Downstream cluster set via the :ref:`config_http_conn_man_headers_downstream-service-cluster`
  header.
* HTTP request URL, method, protocol and user-agent.
* Additional custom tags set via :ref:`custom_tags
  <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.Tracing.custom_tags>`.
* Upstream cluster name, observability name, and address.
* HTTP response status code.
* GRPC response status and message (if available).
* An error tag when HTTP status is 5xx or GRPC status is not "OK" and represents a server side error.
  See `GRPC's documentation <https://grpc.github.io/grpc/core/md_doc_statuscodes.html>`_ for more information about GRPC status code.
* Tracing system-specific metadata.

The span also includes a name (or operation) which by default is defined as the host of the invoked
service. However this can be customized using a :ref:`envoy_v3_api_msg_config.route.v3.Decorator` on
the route. The name can also be overridden using the
:ref:`config_http_filters_router_x-envoy-decorator-operation` header.

Envoy automatically sends spans to tracing collectors. Depending on the tracing collector,
multiple spans are stitched together using common information such as the globally unique
request ID :ref:`config_http_conn_man_headers_x-request-id` (LightStep) or
the trace ID configuration (Zipkin and Datadog). See
:ref:`v3 API reference <envoy_v3_api_msg_config.trace.v3.Tracing>`
for more information on how to setup tracing in Envoy.

Baggage
-----------------------------
Baggage provides a mechanism for data to be available throughout the entirety of a trace.
While metadata such as tags are usually communicated to collectors out-of-band, baggage data is injected into the actual
request context and available to applications during the duration of the request. This enables metadata to transparently
travel from the beginning of the request throughout your entire mesh without relying on application-specific modifications for
propagation. See `OpenTelemetry's documentation <https://opentelemetry.io/docs/concepts/signals/baggage/>`_ for more information about baggage.

Tracing providers have varying level of support for getting and setting baggage:

* Lightstep (and any OpenTelemetry-compliant tracer) can read/write baggage
* Zipkin support is not yet implemented
* X-Ray and Fluentd don't support baggage

Different types of span
-----------------------

As mentioned in the previous paragraph, a trace is composed of one or more spans, which may have different types.
Tracing systems such as SkyWalking, ZipKin, and OpenTelemetry, among others, offer the same or similar span types.
The most common types are CLIENT and SERVER. A CLIENT type span is generated by a client for a request that is
sent to a server, while a SERVER type span is generated by a server for a request that is received from a client.


A basic trace chain looks like the following snippet. Typically, the parent span of a server span should be a
client span. Every hop in the chain must ensure the correctness of the span type.

.. code-block:: text

   -> [SERVER -> CLIENT] -> [SERVER -> CLIENT] -> ...
             App A                 App B


Different modes of Envoy
------------------------

Because Envoy is widely used in the service mesh as sidecar, it is important to understand the different tracing
modes of Envoy.


In the first mode, Envoy is used as a sidecar. The sidecar and its associated application are treated as a single
hop in the trace chain. If a tracing system with typed spans is used, the ideal trace chain might look like the
following snippet.

.. code-block:: text

   -> [[SERVER (inbound sidecar) -> App -> CLIENT (outbound sidecar)]] -> ...
                                    App


As you can see, in the first mode, the inbound sidecar will always generate a SERVER span, and the outbound sidecar
will always generate a CLIENT span. The application will not generate any spans but will only propagate the trace context.


In the second mode, Envoy is used as a gateway. Or, Envoy can be used as a sidecar, but in this case,
the sidecar and its application are treated as separate hops in the trace chain. If a tracing system with typed spans
is used, the ideal trace chain might look like the following snippet.

.. code-block:: text

   -> [SERVER -> CLIENT] -> [SERVER -> CLIENT] -> [SERVER -> CLIENT] -> [SERVER -> CLIENT] -> ...
           Gateway           Inbound Sidecar            App             Outbound Sidecar



As you can see, in the second mode, Envoy will generate a SERVER span for downstream requests and a CLIENT span for
upstream requests. The application may also generate spans for its own work.


To enable this mode, please set
:ref:`spawn_upstream_span <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.Tracing.spawn_upstream_span>`
to true explicitly. This tells the tracing provider to generate a CLIENT span for upstream requests and treat Envoy
as an independent hop in the trace chain.
