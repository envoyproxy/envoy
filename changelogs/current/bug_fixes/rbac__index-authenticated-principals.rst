Fixed a performance issue where a list of
:ref:`authenticated <envoy_v3_api_field_config.rbac.v3.Principal.authenticated>` principals was checked
one principal at a time. Principals whose
:ref:`principal_name <envoy_v3_api_field_config.rbac.v3.Principal.Authenticated.principal_name>` is a
case-sensitive exact or prefix match are now found with a hash lookup or a radix tree walk, so the cost
of a check no longer grows with the length of the list. Other principals are evaluated as
before.
