Fixed a crash in :ref:`TCP proxy <config_network_filters_tcp_proxy>` when a network filter asked it
to switch the upstream connection to a secure transport while it had no upstream connection, either
before the upstream connected or after either side closed, including a close during the switch
itself. The switch now fails in these cases.
