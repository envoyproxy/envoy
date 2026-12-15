Changed the :ref:`security posture <arch_overview_threat_model>` of the :ref:`PROXY protocol listener
filter <config_listener_filters_proxy_protocol>` from ``robust_to_untrusted_downstream`` to
``requires_trusted_downstream_and_upstream``. PROXY protocol is only intended to be used on hops
between trusted peers, so the filter should only be configured on listeners that accept connections
from trusted downstreams. Deployments that accept PROXY protocol headers from untrusted downstreams
are no longer covered by the threat model.
