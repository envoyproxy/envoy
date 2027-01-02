Fixed scoped RDS to make requests paused on an ``on_demand`` scope follow the scope's new
``route_configuration_name``: when the scope is renamed while a request is paused on it, the
replacing scope helper now subscribes to the new route configuration and the paused requests resume
when it arrives, or right away if it is already served, instead of being left waiting on the old
name.
