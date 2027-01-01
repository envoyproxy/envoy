Fixed crashes in the ``sip_proxy`` network filter (contrib) when a SIP message did not have a
transaction id, i.e. a ``Via`` header with a ``branch`` parameter, or did not have a header that is
used for customized affinity. Messages without a transaction id are now ignored.
