Fixed a use-after-free in the ``envoy.filters.http.custom_response`` filter. With
``preserve_response_code_details`` set, the response code details of a local reply were
read from memory that had already been released, so the ``%RESPONSE_CODE_DETAILS%``
access log field could show corrupted bytes. Setting the response code details or the
connection termination details from a value the stream already holds is now safe.
