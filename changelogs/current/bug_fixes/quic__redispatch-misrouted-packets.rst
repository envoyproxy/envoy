Fixed live HTTP/3 connections breaking while a hot restart parent drained if the new instance ran with a lower
``--concurrency``. The kernel then delivers some of the parent's packets to the wrong one of its workers, and the
parent now hands them to the worker that owns the connection. The fix takes effect when the parent has it. This
behavior can be reverted by setting runtime guard
``envoy.reloadable_features.quic_redispatch_misrouted_packets`` to ``false``.
