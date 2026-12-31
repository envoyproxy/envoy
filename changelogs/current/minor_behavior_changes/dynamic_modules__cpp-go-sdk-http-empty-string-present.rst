Changed the dynamic modules HTTP filter getters for a metadata string and a filter state value in
the C++ SDK, ``getMetadataString`` and ``getFilterState``, and in the Go SDK, ``GetMetadataString``
and ``GetFilterState``, to return an empty value as present and empty. They returned it as absent,
unlike the Rust SDK and the C++ and Go network and listener getters. A C++ or Go module that took an
empty value to mean absent sees it as present once it is rebuilt against the SDK. Envoy's behavior
does not change.
