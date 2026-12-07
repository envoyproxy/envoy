When a delta xDS response, or any response over the unified gRPC mux
(``envoy.reloadable_features.unified_mux``), carries resources for several subscriptions of the
same type (for example several RDS route configurations), a subscription that rejects its resource
no longer prevents the other subscriptions from applying theirs. The response is still NACKed with
the errors from every rejecting subscription, and only those subscriptions count the update as
rejected. Subscriptions with no resource in the rejected response are no longer notified of the
rejection, so one that is still waiting for its first resource keeps waiting instead of
completing initialization without it. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.xds_continue_on_watch_update_error`` to ``false``.
