Built-in matcher inputs whose stage is fixed now declare it with ``availableAt()``: the connection
inputs (addresses, ports, source type, server name, transport and application protocol, network
namespace and TLS peer certificate) declare ``Connection``, and the request header and query
parameter inputs declare ``RequestHeaders``. The route table's
:ref:`matcher <envoy_v3_api_field_config.route.v3.VirtualHost.matcher>` and the
:ref:`matcher cluster specifier <envoy_v3_api_msg_extensions.router.cluster_specifiers.matcher.v3.MatcherClusterSpecifier>`
now accept any input available by the request headers, which adds the connection, TLS and query
parameter inputs. The :ref:`HTTP <config_http_filters_rbac>` and
:ref:`upstream <config_http_filters_upstream_rbac>` RBAC filters now also accept the source type and
query parameter inputs, and the :ref:`network <config_network_filters_rbac>` RBAC filter the source
type input. The query parameter input matches only the first decoded value of a repeated
parameter, so an RBAC policy on it does not see later values.
