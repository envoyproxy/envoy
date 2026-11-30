Added a dynamic modules :ref:`local address selector
<envoy_v3_api_msg_extensions.local_address_selectors.dynamic_modules.v3.DynamicModuleLocalAddressSelector>`
that lets a module pick the source address of each upstream connection, defer to the default
selection, or fail the connection. Local address selector factories can now receive their typed
config, the server context, the cluster's stats scope and the cluster's name, also for a selector
from the bootstrap bind config, by overriding ``createLocalAddressSelectorWithConfig``. Overriding
``createLocalAddressSelector`` is deprecated.
