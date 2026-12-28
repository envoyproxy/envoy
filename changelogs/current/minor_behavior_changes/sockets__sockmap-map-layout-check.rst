The sockmap socket interface now checks the type, key and value sizes and capacity of each map
Envoy writes before it loads the eBPF object. It checks ``envoy_sockhash`` when
:ref:`register_user_space_sockets
<envoy_v3_api_field_extensions.network.socket_interface.sockmap.v3.Sockmap.register_user_space_sockets>`
is ``true``, and ``envoy_accel_ports`` and ``envoy_accel_filter`` when :ref:`accelerated_ports
<envoy_v3_api_field_extensions.network.socket_interface.sockmap.v3.Sockmap.accelerated_ports>` is
set. An object whose maps differ, or one without the allowlist maps while ``accelerated_ports`` is
set, is refused with a warning that names the object and every mismatched map, and every socket
uses the standard datapath. Such an object used to load. A sockhash with another key size made every
socket Envoy registered miss the ``sk_msg`` lookup, another value size or a per-CPU map made the
kernel read past or short of the value Envoy wrote, a wrong allowlist layout made the ``sock_ops``
program scope the wrong ports, and missing allowlist maps left every same-host connection in the
cgroup registered.
