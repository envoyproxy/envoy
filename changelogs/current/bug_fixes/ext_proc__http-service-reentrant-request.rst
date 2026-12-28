Fixed the :ref:`external processing filter <config_http_filters_ext_proc>` configured with
:ref:`http_service <envoy_v3_api_field_extensions.filters.http.ext_proc.v3.ExternalProcessor.http_service>`
losing track of a request to the side service that was sent while the reply to the previous request
was being handled, for example the response headers message of a local reply sent while handling
the request headers reply. The reply to that request was dropped, so the stream waited for
:ref:`message_timeout <envoy_v3_api_field_extensions.filters.http.ext_proc.v3.ExternalProcessor.message_timeout>`,
and the request was not cancelled when the stream was destroyed, so its completion called into the
destroyed HTTP client.
