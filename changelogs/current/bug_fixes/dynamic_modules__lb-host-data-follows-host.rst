Fixed the dynamic module cluster and load balancing policy keeping the value a module stored with
``set_host_data`` on the host's index instead of on the host. After a membership update moved hosts
to other indices, ``get_host_data`` returned the value stored for a different host. The value now
follows its host, and a membership update that removes the host drops it.
