Added :ref:`library_memory_limit_bytes <envoy_v3_api_field_extensions.filters.http.golang.v3alpha.Config.library_memory_limit_bytes>`
to the Go HTTP filter. It sets a soft memory limit on the Go runtime of the library, so the Go
garbage collector runs more often before the library's memory grows large. Libraries built with an
older Go SDK still load, without the limit, and increment the new ``memory_limit_unsupported``
counter.
