Added ``get_server_name_override``, ``get_verify_subject_alt_names_override``, ``get_alpn_override``
and ``get_alpn_fallback`` to the dynamic modules Rust SDK's ``EnvoyTransportSocket`` trait as
required methods. This breaks the source of a module with a hand-written implementation of the
trait, which must add them. ``EnvoyTransportSocketImpl`` and ``MockEnvoyTransportSocket`` already
implement them.
