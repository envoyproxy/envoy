Added :ref:`service_name_override_tag <envoy_v3_api_field_config.trace.v3.DatadogConfig.service_name_override_tag>`
to the Datadog tracer. When set, the value of the span tag with this name (for example ``service.name`` set
via HTTP connection manager or route ``custom_tags``) overrides the span's Datadog service name. The tag is
still recorded on the span. If unset, the service name is not overridden by any tag.
